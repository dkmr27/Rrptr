// Symmetry: which of the relays this node hears can also hear it. An announce
// from a relay that cannot hear us leads to a path that does not work. The result
// is shown as one letter a neighbour, and `set symmetry filter` also drops the
// announces that one-way relays pass on.
//
//   D  direct only: heard only announcing for itself, so probably a client
//   U  unknown: a relay, as it has repeated announces, but nothing shows yet
//      that it hears us
//   S  symmetric: it repeated an announce of ours as heard from us, or answered
//      a check
//   O  one-way: we hear it, but it has done neither
//
// Repeats of our own announces arrive anyway and cost nothing. They only prove
// that a relay hears us: a relay stays quiet after hearing two others repeat
// an announce. So a relay that is silent for MISSES_MAX of our announces is
// also checked, with a path request for a destination it should know. That
// needs `set symmetry watch` or `filter`; without it no relay is ever called one-way.
//
// Works on the raw packets passing through the LoRa interface. Transport ids
// are not signed, so this is evidence, not proof against a node that lies.

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <microReticulum/Interface.h>

#include "neighbours/Neighbours.h"

namespace symmetry {
	void begin(const RNS::Interface& interface);
	// Starts and ends checks; call from loop()
	void loop();

	// Every packet received and sent, from the LoRa interface
	void received(const uint8_t* packet, size_t len, float rssi, float snr);
	void sent(const uint8_t* packet, size_t len);

	// Whether to drop a packet: with the filter on, an announce passed on by a
	// one-way relay. Call after received(), as the packet may itself be the proof
	// that the relay hears us.
	bool filtered(const uint8_t* packet, size_t len);
	uint32_t filtered_count();           // since boot

	char letter(const neighbours::Entry& e);
}
