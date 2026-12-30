#!/usr/bin/env python3
"""Fetches the hourly history a Rrptr keeps (src/history/History.h) and prints it.

  rrptrhistory.py -i <identity file> <transport id> [<transport id> ...]
  rrptrhistory.py -i <identity file> --hours 12 <transport id>

The identity must be on each node's remote management list (`prov` on the
node), as for `rnstatus -R`. Run it on a machine whose rnsd can reach the
nodes. Times are worked out from the node's own clock at the moment it
answers, and shown in local time.

Made for weak paths. A node answers only if it hears three packets: the link
timing packet RNS sends when the link opens, the identify and the request. RNS
does not resend any of them, and a node that misses one says nothing. Sent
straight after each other they leave the radio as one burst, in which the
identify, the longest, is easily lost. So this leaves a pause between them,
sends the identify twice, and repeats both on the same link and then on a new
one until the node answers or its time is up.
"""

import argparse
import os
import struct
import sys
import threading
import time

import RNS

REQUEST_PATH = "/rrptr/history"
VERSION = 1
HEADER = struct.Struct("<BBBI")                    # version, record length, count, node clock now
RECORD = struct.Struct("<IHhbbHHHIB")
FLAG_STARTED = 0x01
FLAG_RADIO_OFF = 0x02


# Pause between packets: one round trip of the link, within these limits
GAP_MIN_S = 2
GAP_MAX_S = 10
OPEN_BASE_S = 30                                   # longest wait for a link to open: this,
OPEN_PER_HOP_S = 15                                # and this for each hop
IDENTIFIES = 2                                     # sent before each request
ROUNDS_PER_LINK = 3                                # identify and request, before trying a new link
REPLY_MIN_S = 8                                    # wait for an answer before asking again
STALL_S = 60                                       # give up on an answer that stops arriving
CLOCK_ONLY = 0xffffffff                            # "records since" that matches none: the header alone


class Node:
    """One node's management destination, and the link to it while there is one.
    tools/rrptrpage.py uses this for the NomadNet destination."""

    APP = ("rnstransport", "remote", "management")

    def __init__(self, transport_id, identity, timeout):
        self.dest_hash = RNS.Destination.hash_from_name_and_identity(".".join(self.APP), transport_id)
        self.identity = identity
        self.deadline = time.time() + timeout
        self.started = time.time()
        self.link = None
        self.gap = GAP_MIN_S
        self.wake = threading.Event()              # set by the callbacks when there is something to look at

    def say(self, text):
        print(f"  {time.time() - self.started:5.1f} s  {text}", flush=True)

    def left(self):
        return self.deadline - time.time()

    def pause(self, seconds, until=None):
        """Waits, or until `until()` is true. Returns False if it never was."""
        end = min(time.time() + seconds, self.deadline)
        while True:
            self.wake.clear()
            if until and until():
                return True
            wait = end - time.time()
            if wait <= 0:
                return False
            self.wake.wait(min(wait, 0.5))

    def link_up(self):
        return self.link is not None and self.link.status == RNS.Link.ACTIVE

    def find_path(self):
        """Returns False if there is no path before the node's time is up."""
        if RNS.Transport.has_path(self.dest_hash):
            return True
        while self.left() > 0:
            self.say("asking for a path")
            RNS.Transport.request_path(self.dest_hash)
            if self.pause(20, lambda: RNS.Transport.has_path(self.dest_hash)):
                return True
        return False

    def open_link(self):
        """Returns False if the node did not answer the link request."""
        self.close()
        hops = RNS.Transport.hops_to(self.dest_hash)
        if hops >= RNS.Transport.PATHFINDER_M:     # the path went away: find it again first
            return False
        remote = RNS.Identity.recall(self.dest_hash)
        if remote is None:
            raise RuntimeError("identity not known")
        destination = RNS.Destination(remote, RNS.Destination.OUT, RNS.Destination.SINGLE, *self.APP)
        self.say(f"opening a link, {hops} hop(s)")
        link = self.link = RNS.Link(destination, established_callback=lambda l: self.wake.set(), closed_callback=lambda l: self.wake.set())
        self.pause(OPEN_BASE_S + OPEN_PER_HOP_S * hops, lambda: link.status in (RNS.Link.ACTIVE, RNS.Link.CLOSED))
        if not self.link_up():
            self.say("no answer to the link request")
            return False
        self.gap = min(max(GAP_MIN_S, link.rtt), GAP_MAX_S)
        self.say(f"link open, round trip {link.rtt:.1f} s")
        return True

    def close(self):
        if self.link is not None:
            self.link.teardown()
            self.link = None

    def answer(self, receipts):
        """Returns the first receipt with an answer, or None."""
        return next((r for r in receipts if r.status == RNS.RequestReceipt.READY), None)

    def receiving(self, receipts):
        return next((r for r in receipts if r.status == RNS.RequestReceipt.RECEIVING), None)

    def wait_answer(self, receipts):
        """Waits for an answer to any of these requests, longer while one is arriving."""
        reply_s = max(REPLY_MIN_S, 4 * self.gap)
        self.pause(reply_s, lambda: self.answer(receipts) or self.receiving(receipts) or not self.link_up())
        progress, moved = -1, time.time()
        while self.link_up() and self.left() > 0:
            arriving = self.receiving(receipts)
            if self.answer(receipts) or not arriving:
                break
            if arriving.progress != progress:
                progress, moved = arriving.progress, time.time()
                self.say(f"receiving, {progress * 100:.0f}%")
            elif time.time() - moved > STALL_S:
                self.say("the answer stopped arriving")
                break
            self.pause(1, lambda: self.answer(receipts))
        return self.answer(receipts)

    def ask(self, data, identified=False, path=REQUEST_PATH):
        """Asks on the open link. Returns (response, local time it arrived), or
        None if the link gave no answer and a new one should be tried."""
        receipts = []
        for attempt in range(ROUNDS_PER_LINK):
            # A node that has answered on this link knows who is asking, so the
            # first request there needs no identify
            if not identified or attempt:
                for _ in range(IDENTIFIES):
                    if self.pause(self.gap, lambda: self.answer(receipts) or not self.link_up()):
                        break
                    self.link.identify(self.identity)
                # The answer to an earlier request may still come in
                self.pause(self.gap, lambda: self.answer(receipts) or not self.link_up())
            if not self.answer(receipts):
                if self.left() <= 0:
                    break
                if not self.link_up():
                    self.say("the link closed")
                    break
                self.say(f"request {attempt + 1} of {ROUNDS_PER_LINK} on this link")
                # RNS drops the answer to a request it has given up on, so let
                # each one stand for as long as this link is used
                receipt = self.link.request(path, data=data, timeout=max(1, self.left()),
                                            response_callback=lambda r: self.wake.set(), progress_callback=lambda r: self.wake.set())
                if receipt:
                    receipts.append(receipt)
            done = self.wait_answer(receipts)
            if done:
                return done.response, done.response_concluded_at
            if not self.link_up():
                self.say("the link closed")
                break
        return None


def fetch(transport_id, identity, timeout, hours=None):
    """Returns (response bytes, local time it arrived) or raises RuntimeError."""
    node = Node(transport_id, identity, timeout)
    answered = False
    linked = False
    had_path = False
    since = CLOCK_ONLY if hours else None
    try:
        while node.left() > 0:
            # Every time: RNS drops the path when a link request gets no answer
            if not node.find_path():
                break
            had_path = True
            if not node.open_link():
                node.pause(node.gap)
                continue
            linked = True
            result = node.ask(since)
            if result and since == CLOCK_ONLY:
                # Records are picked by the node's clock, so that comes first
                answered = True
                node_now, _ = parse(result[0])
                since = max(0, node_now - int(hours * 3600))
                node.say("node answered, asking for its records")
                result = node.ask(since, identified=True)
            if result:
                node.say("done")
                return result
    finally:
        node.close()
    if answered:
        raise RuntimeError("the node answers, but its records did not get through in time")
    if linked:
        raise RuntimeError("links open but no request was answered: packets lost, or the identity is not on the node's prov list")
    if had_path:
        raise RuntimeError("no link: the node did not answer")
    raise RuntimeError("no path")


def parse(data):
    if not isinstance(data, (bytes, bytearray)) or len(data) < HEADER.size:
        raise RuntimeError("unexpected response")
    version, record_len, count, node_now = HEADER.unpack_from(data)
    if version != VERSION or record_len < RECORD.size or len(data) < HEADER.size + count * record_len:
        raise RuntimeError(f"unknown format (version {version}, record {record_len} bytes)")
    records = [RECORD.unpack_from(data, HEADER.size + i * record_len) for i in range(count)]
    return node_now, records


def print_table(node_now, received_at, records):
    print(f"  {'time':16}  {'battery':>8}  {'MCU':>7}  {'noise min/avg':>13}  {'rx':>5}  {'tx':>5}  {'airtime':>8}  {'mem low':>8}  flags")
    for t, battery, temp, noise_min, noise_avg, rx, tx, airtime, mem_low, flags in records:
        when = time.strftime("%Y-%m-%d %H:%M", time.localtime(received_at - (node_now - t)))
        temp_text = "-" if temp == -32768 else f"{temp / 10:.1f} C"
        noise_text = "-" if noise_min == -128 else f"{noise_min}/{noise_avg} dBm"
        flag_text = " ".join(name for bit, name in ((FLAG_STARTED, "started"), (FLAG_RADIO_OFF, "radio-off")) if flags & bit)
        print(f"  {when:16}  {battery:>5} mV  {temp_text:>7}  {noise_text:>13}  {rx:>5}  {tx:>5}  {airtime / 10:>6.1f} s  {mem_low:>8}  {flag_text}")


def main():
    parser = argparse.ArgumentParser(description="Fetch and print the hourly history kept by Rrptr nodes")
    parser.add_argument("ids", nargs="+", metavar="transport_id", help="transport id of a node (`get id` on the node)")
    parser.add_argument("-i", "--identity", required=True, help="identity file on the nodes' remote management list")
    parser.add_argument("-w", "--timeout", type=float, default=240, help="seconds to give each node (default 240)")
    parser.add_argument("--hours", type=float, help="only the last this many hours, for a shorter answer (default: all, up to 72)")
    parser.add_argument("--config", help="Reticulum config directory (default: RNS's own)")
    args = parser.parse_args()
    if args.hours is not None and args.hours <= 0:
        parser.error("--hours must be more than 0")

    identity = RNS.Identity.from_file(os.path.expanduser(args.identity))
    if identity is None:
        sys.exit("Could not load the identity from " + args.identity)
    ids = []
    for text in args.ids:
        try:
            value = bytes.fromhex(text)
        except ValueError:
            value = b""
        if len(value) != 16:
            sys.exit(f"Not a 32 character hex transport id: {text}")
        ids.append(value)

    RNS.Reticulum(args.config)
    failures = 0
    for transport_id in ids:
        print(f"{transport_id.hex()}:")
        try:
            data, received_at = fetch(transport_id, identity, args.timeout, args.hours)
            node_now, records = parse(data)
        except RuntimeError as e:
            print(f"  failed: {e}")
            failures += 1
            continue
        if not records:
            print("  no hours recorded in that time" if args.hours else "  no hours recorded yet")
        else:
            print_table(node_now, received_at, records)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
