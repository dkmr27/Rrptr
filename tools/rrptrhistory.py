#!/usr/bin/env python3
"""Fetches the hourly history a Rrptr keeps (src/history/History.h) and prints it.

  rrptrhistory.py -i <identity file> <transport id> [<transport id> ...]

The identity must be on each node's remote management list (`prov` on the
node), as for `rnstatus -R`. Each node gets one try: a link to its remote
management destination, one request, then the link is closed. A node that
does not answer in time is skipped, so a bad path costs little airtime.

Run it on a machine whose rnsd can reach the nodes. Times are worked out from
the node's own clock at the moment it answers, and shown in local time.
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


def fetch(transport_id, identity, timeout):
    """Returns (response bytes, local time it arrived) or raises RuntimeError."""
    dest_hash = RNS.Destination.hash_from_name_and_identity("rnstransport.remote.management", transport_id)
    deadline = time.time() + timeout
    if not RNS.Transport.has_path(dest_hash):
        RNS.Transport.request_path(dest_hash)
        while not RNS.Transport.has_path(dest_hash):
            if time.time() > deadline:
                raise RuntimeError("no path")
            time.sleep(0.1)
    remote = RNS.Identity.recall(dest_hash)
    if remote is None:
        raise RuntimeError("identity not known")

    done = threading.Event()
    result = {}

    def got_response(receipt):
        result["data"] = receipt.response
        result["at"] = time.time()
        done.set()

    def failed(receipt):
        result["error"] = "request failed (not on the node's prov list?)"
        done.set()

    def established(link):
        link.identify(identity)
        link.request(REQUEST_PATH, data=None, response_callback=got_response, failed_callback=failed,
                     timeout=max(5, deadline - time.time()))

    def closed(link):
        if not done.is_set():
            result["error"] = "link closed"
            done.set()

    destination = RNS.Destination(remote, RNS.Destination.OUT, RNS.Destination.SINGLE, "rnstransport", "remote", "management")
    link = RNS.Link(destination, established_callback=established, closed_callback=closed)
    done.wait(max(0, deadline - time.time()))
    link.teardown()
    if "data" in result:
        return result["data"], result["at"]
    raise RuntimeError(result.get("error", "timed out"))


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
    parser.add_argument("-w", "--timeout", type=float, default=60, help="seconds to give each node (default 60)")
    parser.add_argument("--config", help="Reticulum config directory (default: RNS's own)")
    args = parser.parse_args()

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
            data, received_at = fetch(transport_id, identity, args.timeout)
            node_now, records = parse(data)
        except RuntimeError as e:
            print(f"  failed: {e}")
            failures += 1
            continue
        if not records:
            print("  no hours recorded yet")
        else:
            print_table(node_now, received_at, records)
    sys.exit(1 if failures else 0)


if __name__ == "__main__":
    main()
