#!/usr/bin/env python3
"""Sends a firmware image to a Rrptr over the radio, slowly. EXPERIMENTAL.

  rrptrupdate.py -i <identity file> <transport id> firmware.zip
  rrptrupdate.py -i <identity file> <transport id> firmware.zip --install
  rrptrupdate.py -i <identity file> <transport id> --status
  rrptrupdate.py -i <identity file> <transport id> --cancel
  rrptrupdate.py -i <identity file> <transport id> --confirm
  rrptrupdate.py -i <identity file> <transport id> --revert

The node stores the image and checks its SHA-256. With --install it then
installs it, which needs a node with the boot part (env promicro_sx1262_remote)
and an image from the same kind of build. The node saves its firmware, restarts
and runs the new one on trial. This tool waits for it to come back, checks it is
the new firmware and confirms it. Without that the old firmware returns after 3
starts or 2 hours. --confirm and --revert do either by hand.

The node must be in direct radio range of this machine's rnsd, have `set
remoteupdate on`, and have the identity on its `prov` list. Packets go out one
every --gap seconds, so other traffic gets through. Stop it at any time and run
the same command again: it carries on from the last block the node saved. Needs
rrptrhistory.py beside it. The protocol is in src/update/RemoteUpdate.h.
"""

import argparse
import hashlib
import hmac
import os
import queue
import struct
import sys
import time
import zipfile
import zlib

REQUEST_PATH = "/rrptr/update"
VERSION = 1
START, STATUS, CANCEL, INSTALL, CONFIRM, REVERT = 1, 2, 3, 4, 5, 6
RESULTS = {1: "remote update is off on the node (`set remoteupdate on`)", 2: "the node did not accept the request",
           3: "not enough room on the node's flash", 4: "the node could not use its flash"}
NONE, RECEIVING, CHECKING, VERIFIED, FAILED = range(5)
STATES = ("no image held", "receiving", "checking", "complete and verified", "failed")
DATA, ASK, REPORT = 1, 2, 3
ASKS = 0x80
CHUNK = 216
CHUNKS = 32
BLOCK = CHUNK * CHUNKS
CODE = 8
HEAD = struct.Struct("<BB4sB")
RESPONSE = struct.Struct("<BBBII32s")
INSTALLED = struct.Struct("<B32s")                 # after it, from a node that can say
NOT_AVAILABLE, IDLE, SAVING, TRIAL, CONFIRMED, UNDONE, GAVE_UP = range(7)
INSTALL_STATES = ("cannot install, no boot part", "no install yet", "saving its firmware, or installing", "new firmware on trial",
                  "last install confirmed", "last install not confirmed, old firmware back", "last install given up")
BOOT_SIZE, HEADER_SIZE, HEADER_MAGIC = 0x4000, 256, b"RRPI"   # scripts/boot_part.py
INSTALL_WAIT_S = 20 * 60                           # for the node to come back with the new firmware

ANSWER_S = 6                                       # wait for a report before asking again
RETRY_MAX_S = 60                                   # longest pause between asks, when nothing comes back


def duration(seconds):
    return f"{seconds / 3600:.1f} h" if seconds >= 3600 else f"{seconds / 60:.0f} min"


class TransferError(RuntimeError):
    pass


class Refused(TransferError):
    """The node answered, and said no."""


class Transfer:
    """The packet exchange, apart from how packets are carried: `send` takes one
    packet's data, and heard() is given each one received."""

    def __init__(self, image, session, key, saved, send, gap, patience, say, clock=time):
        self.image, self.session, self.key = image, session, key
        self.send, self.gap, self.patience, self.say, self.clock = send, gap, patience, say, clock
        self.block = saved // BLOCK
        self.held = 0
        self.number = 0
        self.reports = queue.Queue()
        self.sent = self.resent = 0
        self.last_sent = None

    def code(self, data):
        return hmac.new(self.key, data, hashlib.sha256).digest()[:CODE]

    def heard(self, data):
        if len(data) != HEAD.size + 7 + CODE or not hmac.compare_digest(self.code(data[:-CODE]), bytes(data[-CODE:])):
            return
        version, kind, session, number = HEAD.unpack_from(data)
        if version == VERSION and kind == REPORT and session == self.session:
            self.reports.put((number,) + struct.unpack_from("<BHI", data, HEAD.size))

    def transmit(self, kind, body=b""):
        """Sends one packet, no sooner than the gap after the last."""
        if self.last_sent is not None:
            self.clock.sleep(max(0, self.last_sent + self.gap - self.clock.time()))
        self.number = (self.number + 1) & 0xff
        data = HEAD.pack(VERSION, kind, self.session, self.number) + body
        self.send(data + self.code(data))
        self.last_sent = self.clock.time()

    def report(self, asked):
        """Waits for the report on the packet just sent, asking again if none comes."""
        started = self.clock.time()
        pause = ANSWER_S
        while True:
            if not asked:
                self.transmit(ASK)
            asked = False
            end = self.clock.time() + pause
            while self.clock.time() < end:
                try:
                    number, state, block, held = self.reports.get_nowait()
                except queue.Empty:
                    self.clock.sleep(0.1)
                    continue
                if number == self.number:
                    return state, block, held
            if self.clock.time() - started > self.patience:
                raise TransferError("the node stopped answering; run this again to carry on")
            pause = min(pause * 1.5, RETRY_MAX_S)

    def send_missing(self):
        start = self.block * BLOCK
        length = min(BLOCK, len(self.image) - start)
        missing = [i for i in range((length + CHUNK - 1) // CHUNK) if not self.held & (1 << i)]
        for i in missing:
            at = start + i * CHUNK
            kind = DATA | (ASKS if i == missing[-1] else 0)
            self.transmit(kind, struct.pack("<HB", self.block, i) + self.image[at:min(at + CHUNK, start + length)])
            self.sent += 1
        return bool(missing)

    def run(self):
        blocks = (len(self.image) + BLOCK - 1) // BLOCK
        started, first, again = self.clock.time(), self.block, False
        state = RECEIVING
        asked = False
        while True:
            state, block, held = self.report(asked)
            if state in (CHECKING, VERIFIED):
                break
            if state != RECEIVING:
                raise TransferError("the node could not store the image" if state == FAILED else "the node has dropped the image")
            if block != self.block:
                self.block, again = block, False
                done = self.block - first
                if done > 0:
                    left = (self.clock.time() - started) / done * (blocks - self.block)
                    self.say(f"block {self.block} of {blocks} saved, {self.block * 100 // blocks}%, about {duration(left)} left")
            self.held = held
            before = self.sent
            asked = self.send_missing()
            if again:
                self.resent += self.sent - before
            again = True
        self.say("all sent, the node is checking it")
        while state == CHECKING:
            self.clock.sleep(2)
            state, _, _ = self.report(False)
        if state != VERIFIED:
            raise TransferError("the node has the whole image, but its SHA-256 is wrong; it will start again next time")


def load_image(path):
    """The firmware from a .zip (as for a Bluetooth update) or a .bin, compressed."""
    if zipfile.is_zipfile(path):
        with zipfile.ZipFile(path) as z:
            names = [n for n in z.namelist() if n.endswith(".bin")]
            if len(names) != 1:
                sys.exit("Expected one .bin in " + path)
            firmware = z.read(names[0])
    else:
        with open(path, "rb") as f:
            firmware = f.read()
    # From a build with a boot part: all but that part, which is never sent
    if firmware[BOOT_SIZE:BOOT_SIZE + 4] == HEADER_MAGIC:
        firmware = firmware[BOOT_SIZE:]
    return firmware, zlib.compress(firmware, 9)


def install(control, firmware, clock=time):
    """Has the node install the image it holds, waits for it to come back with it, and confirms."""
    wanted = firmware[HEADER_SIZE - 32:HEADER_SIZE]
    command = lambda c, *timeout: control(bytes([VERSION, c]), *timeout)
    try:
        command(INSTALL)
    except Refused:
        raise
    except TransferError:
        print("  no answer, it may have started all the same")
    print("The node saves its firmware first, then restarts and is off the air for a minute or two.")
    end = clock.time() + INSTALL_WAIT_S
    clock.sleep(60)
    while clock.time() < end:
        try:
            _, _, _, _, installed, running = command(STATUS, 90)
            if installed == TRIAL and running == wanted:
                print("The new firmware is running. Confirming it.")
                command(CONFIRM)
                installed = CONFIRMED
            if installed == CONFIRMED and running == wanted:
                print("Confirmed. The update is done.")
                return
        except Refused:
            continue                               # an answer was lost: the status will tell
        except TransferError:
            clock.sleep(10)
            continue
        if installed != SAVING:
            raise TransferError("the node did not take the new firmware: " + INSTALL_STATES[installed]
                                + ". `update` on its command line may say why")
        clock.sleep(20)
    raise TransferError("the node has not come back with the new firmware. Without a confirmation it returns to the old one "
                        "within 2 hours or 3 starts; --confirm keeps the new one, --status shows where it is")


def main():
    import RNS
    from rrptrhistory import Node

    parser = argparse.ArgumentParser(description="Send a firmware image to a Rrptr over the radio, to be stored and checked (experimental)")
    parser.add_argument("id", metavar="transport_id", help="transport id of the node (`get id` on the node)")
    parser.add_argument("image", nargs="?", help="firmware .zip or .bin for the node's board")
    parser.add_argument("-i", "--identity", required=True, help="identity file on the node's remote management list")
    parser.add_argument("-g", "--gap", type=float, default=10, help="seconds between packets (default 10, at least 1)")
    parser.add_argument("-w", "--timeout", type=float, default=240, help="seconds to give the control link (default 240)")
    parser.add_argument("--patience", type=float, default=60, help="minutes to keep trying when the node stops answering (default 60)")
    parser.add_argument("--install", action="store_true", help="install the image once it is there, and confirm it")
    parser.add_argument("--confirm", action="store_true", help="keep the firmware that is on trial")
    parser.add_argument("--revert", action="store_true", help="go back from the firmware that is on trial")
    parser.add_argument("--status", action="store_true", help="show what the node holds")
    parser.add_argument("--cancel", action="store_true", help="delete the image on the node")
    parser.add_argument("--config", help="Reticulum config directory (default: RNS's own)")
    args = parser.parse_args()
    if bool(args.image) + args.status + args.cancel + args.confirm + args.revert != 1:
        parser.error("give one of: an image, --status, --cancel, --confirm, --revert")
    if args.install and not args.image:
        parser.error("--install goes with an image")
    if args.gap < 1:
        parser.error("--gap must be at least 1")
    try:
        transport_id = bytes.fromhex(args.id)
    except ValueError:
        transport_id = b""
    if len(transport_id) != 16:
        sys.exit(f"Not a 32 character hex transport id: {args.id}")
    identity = RNS.Identity.from_file(os.path.expanduser(args.identity))
    if identity is None:
        sys.exit("Could not load the identity from " + args.identity)

    if args.image:
        firmware, image = load_image(args.image)
        if args.install and firmware[:4] != HEADER_MAGIC:
            sys.exit("This image cannot be installed: it is not from a build with the boot part")
        print(f"{len(firmware)} bytes, {len(image)} compressed, {(len(image) + CHUNK - 1) // CHUNK} packets, "
              f"at least {duration(len(image) / CHUNK * args.gap)} at one every {args.gap:g} s")
        session, key = os.urandom(4), os.urandom(16)
        request = struct.pack("<BBI", VERSION, START, len(image)) + hashlib.sha256(image).digest() + session + key
    else:
        request = bytes([VERSION, STATUS if args.status else CANCEL if args.cancel else CONFIRM if args.confirm else REVERT])

    RNS.Reticulum(args.config)

    def control(data, timeout=args.timeout):
        node = Node(transport_id, identity, timeout)
        try:
            while node.left() > 0:
                if not node.find_path():
                    raise TransferError("no path to the node")
                if not node.open_link():
                    node.pause(node.gap)
                    continue
                result = node.ask(data, path=REQUEST_PATH)
                if result:
                    response = result[0]
                    if not isinstance(response, (bytes, bytearray)) or len(response) < RESPONSE.size or response[0] != VERSION:
                        raise TransferError("unexpected response")
                    _, code, state, size, saved, sha = RESPONSE.unpack_from(response)
                    rest, installed = bytes(response[RESPONSE.size:]), (NOT_AVAILABLE, bytes(32))
                    if len(rest) >= INSTALLED.size:
                        installed = INSTALLED.unpack_from(rest)
                    if code:
                        raise Refused(rest[INSTALLED.size:].decode("utf-8", "replace") or RESULTS.get(code, f"error {code}"))
                    return (state, size, saved, sha) + installed
        finally:
            node.close()
        raise TransferError("the node did not answer: out of range, not on its prov list, or its firmware has no remote update")

    try:
        if args.install:
            _, _, _, _, installed, running = control(bytes([VERSION, STATUS]))
            if installed == NOT_AVAILABLE:
                raise TransferError("the node cannot install: its firmware has no boot part")
            if running == firmware[HEADER_SIZE - 32:HEADER_SIZE]:
                if installed == TRIAL:
                    control(bytes([VERSION, CONFIRM]))
                    print("This firmware was already on trial. Confirmed.")
                else:
                    print("The node already runs this firmware.")
                return
        state, size, saved, sha, installed, running = control(request)
        print(f"  node: {STATES[state] if state < len(STATES) else state}" + (f", {saved} of {size} bytes saved, SHA-256 {sha.hex()}" if size else ""))
        if installed:
            print(f"  {INSTALL_STATES[installed] if installed < len(INSTALL_STATES) else installed}, running image {running.hex()[:16]}")
        if args.install and state == VERIFIED:
            install(control, firmware)
            return
        if not args.image or state == VERIFIED:
            return
        out = RNS.Destination(None, RNS.Destination.OUT, RNS.Destination.PLAIN, "rrptrupdate", "data")
        begun = time.time()
        transfer = Transfer(image, session, key, saved, lambda data: RNS.Packet(out, data, create_receipt=False).send(),
                            args.gap, args.patience * 60, lambda text: print(f"  {(time.time() - begun) / 60:6.1f} min  {text}", flush=True))
        inward = RNS.Destination(None, RNS.Destination.IN, RNS.Destination.PLAIN, "rrptrupdate", "data")
        inward.set_packet_callback(lambda data, packet: transfer.heard(data))
        transfer.run()
        print(f"The node has the whole image and verified it: {transfer.sent} packets, {transfer.resent} of them sent again."
              + ("" if args.install else " It is not installed."))
        if args.install:
            install(control, firmware)
    except TransferError as e:
        sys.exit(f"failed: {e}")
    except KeyboardInterrupt:
        sys.exit("\nStopped. Run the same command again to carry on.")


if __name__ == "__main__":
    main()
