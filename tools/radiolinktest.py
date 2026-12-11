#!/usr/bin/env python3
"""Radio link test: measures the radio path both ways to nodes in direct range.

A proof of concept, speaking the same format as Rrptr (src/linktest/LinkTest.h).

EXPERIMENTAL: it may be removed, or changed to a SINGLE destination (encrypted,
addressed to one node's identity) in place of the open PLAIN one it uses now.

  radiolinktest.py [target id] [-c count] [-i interval] [-w window]
      Sends pings and prints each answer: out (how the node heard the ping) and
      back (how the answer was heard here). With no target, any node in range
      with a responder answers.

  radiolinktest.py --respond [--name NAME]
      Answers pings, reporting how they were heard.

Run it on a machine with rnsd running: it connects to rnsd as a shared instance
client, and rnsd supplies the RSSI and SNR of what its RNode hears. A Rrptr's
id is its transport id (`get id`); this tool's id, as a responder, is printed
when it starts.

Known limits of the proof of concept:
- A ping or pong sent through rnsd goes out on all of rnsd's interfaces, not only
  the radio one. The responder ignores pings that arrive without signal figures
  (not from a radio), unless --any-interface is given.
- Nothing is signed: anyone can send a pong.
"""

import argparse
import os
import random
import struct
import sys
import threading
import time

import RNS

APP_NAME = "radiolinktest"
ASPECT = "ping"
VERSION = 1
TYPE_PING = 1
TYPE_PONG = 2
NONCE_LEN = 4
ID_LEN = 16
NAME_MAX = 32
FLAG_SIGNAL = 0x01
PONG_HEAD_LEN = 2 + NONCE_LEN + ID_LEN + 4

ANSWER_GAP_S = 15       # a responder answers at most one ping in this time
SPREAD_S = 2.0          # random wait before answering an untargeted ping


def clamp_byte(value):
    return max(-128, min(127, int(round(value))))


def signal_text(rssi, snr):
    if rssi is None or snr is None:
        return "no signal figures"
    return f"{rssi:.1f} dBm {snr:.2f} dB"


class LinkTest:
    def __init__(self, config_dir):
        self.reticulum = RNS.Reticulum(config_dir)
        self.dest_in = RNS.Destination(None, RNS.Destination.IN, RNS.Destination.PLAIN, APP_NAME, ASPECT)
        self.dest_in.set_packet_callback(self.received)
        self.dest_out = RNS.Destination(None, RNS.Destination.OUT, RNS.Destination.PLAIN, APP_NAME, ASPECT)
        self.lock = threading.Lock()
        # Responder
        self.responding = False
        self.identity = None
        self.name = ""
        self.any_interface = False
        self.last_answer = None
        # Pinger
        self.nonce = None
        self.sent_at = 0
        self.answers = []

    def send(self, data):
        RNS.Packet(self.dest_out, data).send()

    def received(self, data, packet):
        if len(data) < 2 or data[0] != VERSION:
            return
        if data[1] == TYPE_PING:
            self.answer(data, packet)
        elif data[1] == TYPE_PONG:
            self.heard_pong(data, packet)

    # ─── Responder ───────────────────────────────────────────
    def start_responder(self, name, any_interface):
        id_dir = os.path.expanduser("~/.radiolinktest")
        id_path = os.path.join(id_dir, "identity")
        if os.path.isfile(id_path):
            self.identity = RNS.Identity.from_file(id_path)
        else:
            os.makedirs(id_dir, exist_ok=True)
            self.identity = RNS.Identity()
            self.identity.to_file(id_path)
        self.name = (name or "radiolinktest-" + self.identity.hash.hex()[-4:]).encode("utf-8")[:NAME_MAX]
        self.any_interface = any_interface
        self.responding = True
        print(f"Responder {self.identity.hash.hex()} ({self.name.decode('utf-8', 'replace')}), answering pings. Ctrl-C to stop.")

    def answer(self, data, packet):
        if not self.responding:
            return
        if len(data) not in (2 + NONCE_LEN, 2 + NONCE_LEN + ID_LEN):
            return
        targeted = len(data) == 2 + NONCE_LEN + ID_LEN
        if targeted and data[2 + NONCE_LEN:] != self.identity.hash:
            return
        rssi, snr = packet.get_rssi(), packet.get_snr()
        signal = rssi is not None and snr is not None
        if not signal and not self.any_interface:
            print(f"{time.strftime('%H:%M:%S')} ping ignored: no signal figures, not from a radio")
            return
        with self.lock:
            now = time.monotonic()
            if self.last_answer is not None and now - self.last_answer < ANSWER_GAP_S:
                print(f"{time.strftime('%H:%M:%S')} ping ignored: answered one {now - self.last_answer:.0f} s ago")
                return
            self.last_answer = now
        pong = struct.pack("!BB", VERSION, TYPE_PONG) + data[2:2 + NONCE_LEN] + self.identity.hash
        pong += struct.pack("!Bbbb", FLAG_SIGNAL if signal else 0,
                            clamp_byte(rssi) if signal else 0, clamp_byte(snr * 4) if signal else 0, len(self.name))
        pong += self.name
        delay = 0 if targeted else random.uniform(0, SPREAD_S)
        threading.Timer(delay, self.send, args=(pong,)).start()
        print(f"{time.strftime('%H:%M:%S')} ping {'for this node' if targeted else 'for any node'}, "
              f"heard at {signal_text(rssi, snr)}, answering")

    # ─── Pinger ──────────────────────────────────────────────
    def ping(self, target):
        with self.lock:
            self.nonce = os.urandom(NONCE_LEN)
            self.sent_at = time.monotonic()
            self.answers = []
        data = struct.pack("!BB", VERSION, TYPE_PING) + self.nonce + (target or b"")
        self.send(data)

    def heard_pong(self, data, packet):
        if len(data) < PONG_HEAD_LEN or self.nonce is None or data[2:2 + NONCE_LEN] != self.nonce:
            return
        name_len = data[PONG_HEAD_LEN - 1]
        if name_len > NAME_MAX or PONG_HEAD_LEN + name_len > len(data):
            return
        node = data[2 + NONCE_LEN:2 + NONCE_LEN + ID_LEN]
        flags, their_rssi, their_snr = struct.unpack("!Bbb", data[2 + NONCE_LEN + ID_LEN:5 + NONCE_LEN + ID_LEN])
        name = data[PONG_HEAD_LEN:PONG_HEAD_LEN + name_len].decode("utf-8", "replace")
        out = (their_rssi, their_snr / 4) if flags & FLAG_SIGNAL else (None, None)
        back = (packet.get_rssi(), packet.get_snr())
        rtt_ms = (time.monotonic() - self.sent_at) * 1000
        with self.lock:
            self.answers.append((node, name, out, back))
        print(f"  {node.hex()} {name}  out: {signal_text(*out)}  back: {signal_text(*back)}  {rtt_ms:.0f} ms")


def parse_target(text):
    try:
        target = bytes.fromhex(text)
    except ValueError:
        target = b""
    if len(target) != ID_LEN:
        sys.exit("The target must be a 32 character hex id")
    return target


def run_pings(test, target, count, interval, window):
    results = {}
    for n in range(1, count + 1):
        print(f"{time.strftime('%H:%M:%S')} ping {n}/{count} to {target.hex() if target else 'any node in range'}")
        test.ping(target)
        time.sleep(window)
        with test.lock:
            answers = list(test.answers)
        if not answers:
            print("  no answers")
        for node, name, out, back in answers:
            entry = results.setdefault(node, {"name": name, "out": [], "back": []})
            if out[0] is not None:
                entry["out"].append(out)
            if back[0] is not None:
                entry["back"].append(back)
        if n < count:
            time.sleep(max(0, interval - window))

    if count > 1 and results:
        print(f"\nAverages over {count} pings:")
        for node, entry in results.items():
            def avg(pairs):
                if not pairs:
                    return "no signal figures"
                return f"{sum(p[0] for p in pairs) / len(pairs):.1f} dBm {sum(p[1] for p in pairs) / len(pairs):.2f} dB"
            print(f"  {node.hex()} {entry['name']}  answered {max(len(entry['out']), len(entry['back']))}/{count}"
                  f"  out: {avg(entry['out'])}  back: {avg(entry['back'])}")


def main():
    parser = argparse.ArgumentParser(description="Radio link test: the radio path both ways to nodes in direct range")
    parser.add_argument("target", nargs="?", help="id of the node to ping (default: any node in range)")
    parser.add_argument("-c", "--count", type=int, default=1, help="number of pings (default 1)")
    parser.add_argument("-i", "--interval", type=float, default=20, help="seconds between pings (default 20; responders answer at most one every 15 s)")
    parser.add_argument("-w", "--window", type=float, default=10, help="seconds to listen for answers (default 10)")
    parser.add_argument("--respond", action="store_true", help="answer pings instead of sending them")
    parser.add_argument("--name", help="responder name sent in answers (default radiolinktest-<last 4 hex of its id>)")
    parser.add_argument("--any-interface", action="store_true", help="responder: also answer pings without signal figures")
    parser.add_argument("--config", help="Reticulum config directory (default: RNS's own)")
    args = parser.parse_args()

    test = LinkTest(args.config)
    if args.respond:
        test.start_responder(args.name, args.any_interface)
        try:
            while True:
                time.sleep(1)
        except KeyboardInterrupt:
            pass
        return

    target = parse_target(args.target) if args.target else None
    try:
        run_pings(test, target, max(1, args.count), max(args.window, args.interval), args.window)
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
