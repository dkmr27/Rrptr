#!/usr/bin/env python3
"""Opens a Rrptr's admin pages, or starts its firmware update, over a weak path.

  rrptrpage.py -i <identity file> <transport id> [page]
  rrptrpage.py -i <identity file> <transport id> --ota

The page is a name such as admin (the default), neighbours, stats or controls.
--ota shows the node's update page, asks, and then reboots the node into its
update mode.

NomadNet identifies once, as the link opens, with the page request right behind
it. A node that misses the identify refuses every admin page until the client
disconnects and connects again. This leaves pauses, sends the identify twice,
and identifies again on the same link when the node says it has not heard one.

The identity must be on the node's remote management list (`prov` on the node).
NomadNet's own is ~/.nomadnetwork/storage/identity. It can run while NomadNet or
rnsd is running, and uses their connection. Needs rrptrhistory.py beside it.
"""

import argparse
import os
import re
import sys

import RNS

from rrptrhistory import Node

NOT_IDENTIFIED = "needs an identified link"
NOT_LISTED = "is not on this node's remote management list"
OTA_LINK = re.compile(r":(/page/ota_[0-9a-f]+\.mu)\]")


class PageNode(Node):
    APP = ("nomadnetwork", "node")

    def __init__(self, transport_id, identity, timeout):
        super().__init__(transport_id, identity, timeout)
        self.identified = False                    # the node has shown us an admin page on this link

    def open_link(self):
        self.identified = False
        return super().open_link()

    def page(self, path):
        """Returns the page's text or raises RuntimeError."""
        linked = had_path = refused = False
        while self.left() > 0:
            if not self.link_up():
                if not self.find_path():
                    break
                had_path = True
                if not self.open_link():
                    self.pause(self.gap)
                    continue
            linked = True
            result = self.ask(None, identified=self.identified, path=path)
            if result is None:
                self.close()
                continue
            data = result[0]
            text = data.decode("utf-8", "replace") if isinstance(data, (bytes, bytearray)) else str(data)
            if NOT_LISTED in text:
                raise RuntimeError("the node knows who you are, but this identity is not on its prov list")
            if NOT_IDENTIFIED in text:
                refused = True
                self.identified = False
                self.say("the node missed the identify, sending it again")
                continue
            self.identified = True
            return text
        if refused:
            raise RuntimeError("the node answers, but never heard the identify")
        if linked:
            raise RuntimeError("links open but no request was answered")
        raise RuntimeError("no link: the node did not answer" if had_path else "no path")

    def start_update(self, path):
        """Asks once more, for the link that starts the update. Returns the
        node's answer, or None if it closed the link without one arriving."""
        # The node closes the link as it reboots. Asking again cannot start a
        # second update: the path only works until then.
        result = self.ask(None, identified=True, path=path)
        return result[0].decode("utf-8", "replace") if result else None


def plain(text):
    """The page without Micron's link and header markup."""
    lines = [line for line in text.splitlines() if not line.startswith("#!")]
    text = "\n".join(line.lstrip(">") for line in lines)
    return re.sub(r"`\[([^`\]]*)`[^\]]*\]", r"[\1]", text).strip()


def main():
    parser = argparse.ArgumentParser(description="Open a Rrptr's admin pages, or start its firmware update, over a weak path")
    parser.add_argument("id", metavar="transport_id", help="transport id of the node (`get id` on the node)")
    parser.add_argument("page", nargs="?", default="admin", help="page to show (default admin)")
    parser.add_argument("-i", "--identity", required=True, help="identity file on the node's remote management list")
    parser.add_argument("-w", "--timeout", type=float, default=240, help="seconds to give each page (default 240)")
    parser.add_argument("--ota", action="store_true", help="start the node's firmware update, after asking")
    parser.add_argument("--config", help="Reticulum config directory (default: RNS's own)")
    args = parser.parse_args()

    identity = RNS.Identity.from_file(os.path.expanduser(args.identity))
    if identity is None:
        sys.exit("Could not load the identity from " + args.identity)
    try:
        transport_id = bytes.fromhex(args.id)
    except ValueError:
        transport_id = b""
    if len(transport_id) != 16:
        sys.exit(f"Not a 32 character hex transport id: {args.id}")

    RNS.Reticulum(args.config)
    node = PageNode(transport_id, identity, args.timeout)
    try:
        if not args.ota:
            print("\n" + plain(node.page(f"/page/{args.page}.mu")))
            return
        text = node.page("/page/ota.mu")
        link = OTA_LINK.search(text)
        if not link:
            sys.exit("This node has no firmware update page, or an unknown one:\n" + plain(text))
        print("\n" + plain(text[:link.start()].rsplit("`[", 1)[0]))
        if input("\nStart the update now? Type yes: ").strip().lower() != "yes":
            print("Nothing was changed.")
            return
        node.deadline = max(node.deadline, node.started) + args.timeout   # reading took some of it
        answer = node.start_update(link.group(1))
        if answer and "update mode" in answer:
            print("The node is rebooting into its update mode.")
        elif answer:
            sys.exit("The node answered, but not with an update. It may have rebooted since; run this again:\n" + plain(answer))
        else:
            print("No answer arrived, but the node may still have started: it closes the link as it\n"
                  "reboots. Look for its update mode, and run this again if it is not there.")
    except RuntimeError as e:
        sys.exit(f"failed: {e}")
    finally:
        node.close()


if __name__ == "__main__":
    main()
