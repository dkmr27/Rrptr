#include "neighbours/Symmetry.h"

#include <Arduino.h>
#include <string.h>

#include <microReticulum/Transport.h>
#include <microReticulum/Cryptography/Random.h>

#include "settings/Settings.h"
#include "log/Log.h"

using neighbours::Entry;
using neighbours::ID_LEN;

namespace symmetry {

// Starting points, to be tuned from what `watch` shows
#ifndef RRPTR_SYM_MISSES
	#define RRPTR_SYM_MISSES 6                       // our announces in a row it did not repeat
#endif
#ifndef RRPTR_SYM_CHECK_GAP_MS
	#define RRPTR_SYM_CHECK_GAP_MS (10 * 60000UL)    // between checks of one relay
#endif
#ifndef RRPTR_SYM_RECHECK_MS
	#define RRPTR_SYM_RECHECK_MS (6 * 3600000UL)     // between checks of a one-way relay
#endif
#ifndef RRPTR_SYM_PROOF_AGE_MS
	#define RRPTR_SYM_PROOF_AGE_MS (24 * 3600000UL)  // a symmetric relay needs new proof after this
#endif
static const uint8_t  CHECKS_MAX = 3;                // unanswered checks before one-way
static const uint32_t MISS_HEARD_MS = 4 * 3600000UL; // a miss only counts if it was heard this recently
static const uint32_t ANY_CHECK_GAP_MS = 2 * 60000UL; // between any two checks
static const uint32_t CHECK_HEARD_MS = 60000;        // check just after hearing it, so it is running
static const uint32_t CHECK_SETTLE_MS = 5000;        // but not in the middle of its repeats
static const uint32_t SEND_TIMEOUT_MS = 60000;       // the request may first need a stamp found
static const uint32_t ANSWER_MS = 30000;

// ─── Packet layout ──────────────────────────────────────────
// [flags][hops][transport id 16, if bit 6 of flags][destination 16][context][data]
static const uint8_t FLAG_IFAC      = 0x80;
static const uint8_t FLAG_TRANSPORT = 0x40;
static const uint8_t TYPE_MASK      = 0x0f;          // destination type and packet type
static const uint8_t TYPE_ANNOUNCE  = 0x01;          // SINGLE, ANNOUNCE
static const uint8_t TYPE_PLAIN     = 0x08;          // PLAIN, DATA
static const uint8_t CONTEXT_PATH_RESPONSE = 0x0b;
// Announce data: public key 64, name hash 10, random hash 10, ...
static const size_t RANDOM_AT = 74;
static const size_t RANDOM_LEN = 10;
// Path request data: destination 16, requester 16, tag 16, ...
static const size_t TAG_AT = 32;
static const size_t TAG_LEN = 16;

struct View {
	uint8_t type, hops, context;
	const uint8_t* transport;       // null without one
	const uint8_t* destination;
	const uint8_t* data;
	size_t data_len;
};

static bool parse(const uint8_t* p, size_t len, View& v) {
	if (len < 19 || (p[0] & FLAG_IFAC)) return false;
	size_t at = 2;
	v.type = p[0] & TYPE_MASK;
	v.hops = p[1];
	v.transport = nullptr;
	if (p[0] & FLAG_TRANSPORT) {
		if (len < 35) return false;
		v.transport = p + at;
		at += ID_LEN;
	}
	v.destination = p + at;
	v.context = p[at + ID_LEN];
	v.data = p + at + ID_LEN + 1;
	v.data_len = len - (at + ID_LEN + 1);
	return true;
}

// ─── Our own announces ──────────────────────────────────────
// The random hash of the latest ones, which their repeats still carry
static const size_t OWN_MAX = 8;
static uint8_t own_random[OWN_MAX][RANDOM_LEN];
static size_t own_count = 0, own_next = 0;

static bool is_own(const View& v) {
	if (v.data_len < RANDOM_AT + RANDOM_LEN) return false;
	for (size_t i = 0; i < own_count; i++) {
		if (!memcmp(own_random[i], v.data + RANDOM_AT, RANDOM_LEN)) return true;
	}
	return false;
}

// ─── The check in progress ──────────────────────────────────
enum CheckState : uint8_t { IDLE, REQUESTED, WAITING };
static RNS::Interface lora_interface(RNS::Type::NONE);
static CheckState check = IDLE;
static uint8_t  check_id[ID_LEN];
static uint8_t  check_destination[ID_LEN];
static uint8_t  check_tag[TAG_LEN];
static bool     check_own = false;     // the destination is the relay's own
static bool     check_void = false;    // someone passed the request on, so an answer proves nothing
static uint32_t check_at = 0;          // millis, when requested and then when sent
static bool     checked_before = false;

static std::string hex(const uint8_t* id) { return RNS::Bytes(id, ID_LEN).toHex(); }

char letter(const Entry& e) {
	switch (e.symmetry) {
	case neighbours::UNKNOWN:   return 'U';
	case neighbours::SYMMETRIC: return 'S';
	case neighbours::ONE_WAY:   return 'O';
	default:                    return 'D';
	}
}

static void proven(Entry& e, const char* how) {
	if (e.symmetry != neighbours::SYMMETRIC) R_INFO("Symmetry: %s hears us, it %s", hex(e.id).c_str(), how);
	e.symmetry = neighbours::SYMMETRIC;
	e.proven_ms = millis();
	e.misses = 0;
	e.checks = 0;
}

void begin(const RNS::Interface& interface) { lora_interface = interface; }

void received(const uint8_t* packet, size_t len, float rssi, float snr) {
	View v;
	if (!parse(packet, len, v)) return;

	if (v.type == TYPE_PLAIN) {
		// A neighbour without the path asks others in turn, with our tag
		if (check == WAITING && v.data_len >= TAG_AT + TAG_LEN
				&& !memcmp(v.data + TAG_AT, check_tag, TAG_LEN)) check_void = true;
		return;
	}
	if (v.type != TYPE_ANNOUNCE) return;

	bool answer = check == WAITING && !check_void && v.context == CONTEXT_PATH_RESPONSE
		&& !memcmp(v.destination, check_destination, ID_LEN);

	if (!v.transport) {
		// From the node that owns the destination
		if (answer && v.hops == 0) {
			Entry* e = neighbours::find(check_id);
			if (e && check_own) proven(*e, "answered a check");
		}
		return;
	}
	if (!memcmp(v.transport, RNS::Transport::identity().hash().data(), ID_LEN)) return;

	// Sent by a relay
	Entry& e = neighbours::heard(v.transport, rssi, snr);
	if (e.symmetry == neighbours::DIRECT) e.symmetry = neighbours::UNKNOWN;

	bool own = is_own(v);
	// Hops 1 is a repeat of what came straight from us. A path response can come
	// from a path the relay has held for days.
	if (own && v.hops == 1 && v.context != CONTEXT_PATH_RESPONSE) proven(e, "repeated our announce");
	else if (answer) proven(e, "answered a check");

	// Remember the nearest destination it repeats, to ask it about in a check;
	// one of its own (hops 0) is best and is kept
	if (!own && (!e.has_destination || (e.destination_hops > 0 && v.hops <= e.destination_hops))) {
		memcpy(e.destination, v.destination, ID_LEN);
		e.destination_hops = v.hops;
		e.has_destination = true;
	}
}

static uint32_t dropped = 0;

bool filtered(const uint8_t* packet, size_t len) {
	if (settings::symmetry_mode != settings::SYMMETRY_FILTER) return false;
	View v;
	if (!parse(packet, len, v) || v.type != TYPE_ANNOUNCE || !v.transport) return false;
	const Entry* e = neighbours::find(v.transport);
	if (!e || e->symmetry != neighbours::ONE_WAY) return false;
	dropped++;
	R_INFO("Symmetry: dropped an announce for %s from one-way %s", hex(v.destination).c_str(), hex(e->id).c_str());
	return true;
}

uint32_t filtered_count() { return dropped; }

void sent(const uint8_t* packet, size_t len) {
	View v;
	if (!parse(packet, len, v) || v.transport || v.hops != 0) return;

	if (v.type == TYPE_PLAIN) {
		if (check == REQUESTED && v.data_len >= TAG_AT + TAG_LEN
				&& !memcmp(v.data + TAG_AT, check_tag, TAG_LEN)) {
			check = WAITING;
			check_at = millis();
		}
		return;
	}
	// Path responses are not repeated, so they are no chance to be heard
	if (v.type != TYPE_ANNOUNCE || v.context == CONTEXT_PATH_RESPONSE || v.data_len < RANDOM_AT + RANDOM_LEN) return;
	memcpy(own_random[own_next], v.data + RANDOM_AT, RANDOM_LEN);
	own_next = (own_next + 1) % OWN_MAX;
	if (own_count < OWN_MAX) own_count++;

	for (size_t i = 0; i < neighbours::count(); i++) {
		Entry& e = neighbours::at(i);
		if (e.symmetry != neighbours::DIRECT && e.misses < 255 && millis() - e.heard_ms < MISS_HEARD_MS) e.misses++;
	}
}

// ─── Checks ─────────────────────────────────────────────────
static bool due(const Entry& e) {
	uint32_t now = millis();
	uint32_t gap;
	if (e.symmetry == neighbours::UNKNOWN) gap = RRPTR_SYM_CHECK_GAP_MS;
	else if (e.symmetry == neighbours::ONE_WAY) gap = RRPTR_SYM_RECHECK_MS;
	else return false;
	if (e.misses < RRPTR_SYM_MISSES || !e.has_destination) return false;
	if (e.checked && now - e.checked_ms < gap) return false;
	uint32_t age = now - e.heard_ms;
	return age >= CHECK_SETTLE_MS && age < CHECK_HEARD_MS;
}

static void start_check(Entry& e) {
	// A relay does not answer when its own path leads back to us. It cannot if
	// it is at least as near to the destination as we are.
	if (e.destination_hops > 0) {
		uint8_t ours = RNS::Transport::hops_to(RNS::Bytes(e.destination, ID_LEN));
		if (e.destination_hops > ours) {
			e.has_destination = false;  // wait for a better one
			return;
		}
	}
	RNS::Bytes tag = RNS::Cryptography::random(TAG_LEN);
	memcpy(check_tag, tag.data(), TAG_LEN);
	memcpy(check_id, e.id, ID_LEN);
	memcpy(check_destination, e.destination, ID_LEN);
	check_own = e.destination_hops == 0;
	check_void = false;
	check = REQUESTED;
	check_at = millis();
	checked_before = true;
	e.checked = true;
	e.checked_ms = check_at;
	R_INFO("Symmetry: checking %s with a path request for %s", hex(e.id).c_str(), hex(e.destination).c_str());
	try {
		RNS::Transport::request_path(RNS::Bytes(e.destination, ID_LEN), lora_interface, tag);
	} catch (const std::exception& ex) {
		R_ERROR("Symmetry: check failed: %s", ex.what());
		check = IDLE;
	}
}

static void finish_check() {
	check = IDLE;
	Entry* e = neighbours::find(check_id);
	if (!e || e->symmetry == neighbours::SYMMETRIC) return;
	if (check_void) {
		R_INFO("Symmetry: check of %s does not count, the request was passed on", hex(e->id).c_str());
		return;
	}
	// Try another destination next time, unless this one is its own
	if (!check_own && e->destination_hops > 0) e->has_destination = false;
	if (e->checks < CHECKS_MAX) e->checks++;
	R_INFO("Symmetry: no answer from %s, check %u of %u", hex(e->id).c_str(), e->checks, CHECKS_MAX);
	if (e->symmetry == neighbours::UNKNOWN && e->checks >= CHECKS_MAX) {
		e->symmetry = neighbours::ONE_WAY;
		R_INFO("Symmetry: %s is one-way, we hear it but it does not hear us", hex(e->id).c_str());
	}
}

void loop() {
	static uint32_t last = 0;
	uint32_t now = millis();
	if (now - last < 1000) return;
	last = now;

	for (size_t i = 0; i < neighbours::count(); i++) {
		Entry& e = neighbours::at(i);
		if (e.symmetry == neighbours::SYMMETRIC && now - e.proven_ms >= RRPTR_SYM_PROOF_AGE_MS) {
			R_INFO("Symmetry: no new proof from %s, unknown again", hex(e.id).c_str());
			e.symmetry = neighbours::UNKNOWN;
			e.checks = 0;
		}
	}

	if (check == REQUESTED && now - check_at >= SEND_TIMEOUT_MS) check = IDLE;  // never went out, does not count
	if (check == WAITING && now - check_at >= ANSWER_MS) finish_check();

	if (settings::symmetry_mode == settings::SYMMETRY_OFF || check != IDLE || !lora_interface.online()) return;
	if (checked_before && now - check_at < ANY_CHECK_GAP_MS) return;
	for (size_t i = 0; i < neighbours::count(); i++) {
		if (!due(neighbours::at(i))) continue;
		start_check(neighbours::at(i));
		return;
	}
}

}
