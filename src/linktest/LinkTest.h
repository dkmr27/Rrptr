// Radio link test: measures the radio path both ways between this node and the
// nodes it hears directly.
//
// EXPERIMENTAL: a proof of concept. It may be removed, or changed to a SINGLE
// destination (encrypted, addressed to one node's identity) in place of the
// open PLAIN one below. Don't build on the wire format.
//
// A ping is a PLAIN packet to radiolinktest.ping. PLAIN packets are never sent
// on by transport, so a ping only reaches nodes in direct radio range, and it
// needs no announce or keys. A node with the responder on answers with a pong
// to the same destination, carrying the RSSI and SNR at which it heard the
// ping. The pinger measures the pong as it arrives, which gives both
// directions. tools/radiolinktest.py speaks the same format, as a pinger or as
// a responder behind rnsd.
//
// Wire format, version 1:
//   ping  [1][1][nonce 4]                        any responder answers
//         [1][1][nonce 4][target id 16]          only the target answers
//   pong  [1][2][nonce 4][responder id 16][flags][rssi][snr][name len][name]
// flags bit 0: rssi and snr are valid. rssi is in dBm and snr in quarter dB,
// both signed bytes. The name is UTF-8, up to 32 bytes. A node's id is its
// transport identity hash, as `get id` shows it.
//
// The responder is off by default. It answers at most one ping every 15 s,
// counted from the last one it answered, and waits a random 0 to 2 s before
// answering an untargeted ping, so several responders do not all send at once.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <microReticulum/Interface.h>

namespace linktest {
	static const uint8_t ID_LEN = 16;

	// Pong lines from the CLI's ping go to this
	typedef void (*Print)(const char* fmt, ...);

	// Creates the destination; call once Reticulum has started
	void begin(const RNS::Interface& interface);
	// Sends a waiting pong and ends a finished ping; call from loop()
	void loop();
	// A pong is waiting to go out: the main loop should not sleep long
	bool busy();

	// Sends a ping, to one node or (target null) to any in range. Pongs are
	// printed as they arrive, for `seconds`. False if a ping is still running or
	// the radio is off.
	bool ping(const uint8_t* target, uint32_t seconds, Print print);
}
