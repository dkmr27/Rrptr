#include "neighbours/Neighbours.h"

#include <Arduino.h>
#include <stdio.h>
#include <string.h>
#include <memory>

#include <microReticulum/Identity.h>
#include <microReticulum/Transport.h>

namespace neighbours {

static Entry entries[MAX];
static size_t used = 0;
static RNS::Interface lora_interface(RNS::Type::NONE);

size_t count() { return used; }
const Entry& get(size_t index) { return entries[index]; }
Entry& at(size_t index) { return entries[index]; }

Entry* find(const uint8_t* id) {
	for (size_t i = 0; i < used; i++) {
		if (!memcmp(entries[i].id, id, ID_LEN)) return &entries[i];
	}
	return nullptr;
}

Entry& heard(const uint8_t* id, float rssi, float snr) {
	// Take out the existing entry, or the oldest if there is no room, and put
	// the updated one at the front
	size_t slot = 0;
	while (slot < used && memcmp(entries[slot].id, id, ID_LEN)) slot++;
	Entry e = {};
	if (slot < used) {
		e = entries[slot];
	} else {
		if (used < MAX) used++;
		slot = used - 1;
		memcpy(e.id, id, ID_LEN);
	}
	memmove(&entries[1], &entries[0], slot * sizeof(Entry));
	e.rssi = rssi;
	e.snr = snr;
	e.heard_ms = millis();
	entries[0] = e;
	return entries[0];
}

void clean_text(const char* in, size_t in_len, char* out, size_t out_size) {
	size_t n = 0;
	for (size_t i = 0; i < in_len && n + 1 < out_size; i++) {
		char c = in[i];
		if (c == '`' || c == '\\' || c < 0x20 || c > 0x7e) c = '?';
		out[n++] = c;
	}
	out[n] = 0;
}

void format_age(uint32_t heard_ms, char* out, size_t out_size) {
	uint32_t s = (millis() - heard_ms) / 1000;
	if (s < 60) snprintf(out, out_size, "%lus", (unsigned long)s);
	else if (s < 3600) snprintf(out, out_size, "%lum", (unsigned long)(s / 60));
	else if (s < 86400) snprintf(out, out_size, "%luh", (unsigned long)(s / 3600));
	else snprintf(out, out_size, "%lud", (unsigned long)(s / 86400));
}

static const size_t STAMP_EXT_LEN = 18;

// Where the value after the given key starts, or 0 if the key is not there
static size_t after_key(const uint8_t* d, size_t len, const uint8_t* key, size_t key_len) {
	for (size_t i = 0; i + key_len < len; i++) {
		if (!memcmp(d + i, key, key_len)) return i + key_len;
	}
	return 0;
}

// The string at d[at], msgpack (fixstr, str8) or CBOR (short text, text8)
static void read_string(const uint8_t* d, size_t len, size_t at, bool cbor, char* out, size_t out_size) {
	if (at == 0 || at >= len) return;
	uint8_t b = d[at];
	size_t start, value_len;
	if (!cbor && (b & 0xe0) == 0xa0) { start = at + 1; value_len = b & 0x1f; }
	else if (!cbor && b == 0xd9 && at + 1 < len) { start = at + 2; value_len = d[at + 1]; }
	else if (cbor && b >= 0x60 && b <= 0x77) { start = at + 1; value_len = b & 0x1f; }
	else if (cbor && b == 0x78 && at + 1 < len) { start = at + 2; value_len = d[at + 1]; }
	else return;
	if (start + value_len > len) return;
	clean_text((const char*)d + start, value_len, out, out_size);
}

// The name in an announce's app data, if it has one: NomadNet nodes send the
// text itself, LXMF peers a msgpack array with the name first, interface
// discovery a flags byte and a msgpack map with the name under key 0xFF, and
// RRC hubs a CBOR map with the name under "hub". Anything else that is not
// plain text gives no name, so the last good one stays.
static void read_name(const RNS::Bytes& app_data, char* out, size_t out_size) {
	out[0] = 0;
	const uint8_t* d = app_data.data();
	size_t len = app_data.size();
	if (len == 0) return;

	// From RNS 1.6, announces end with a stamp extension: the 0xC1 marker, a
	// flags byte, a 14-byte stamp, then the link request cost, fraction byte
	// first and the integer part (100 at most, top bit clear) last. 0xC1 is
	// never valid in msgpack or UTF-8, so a name cannot end like that.
	if (len >= STAMP_EXT_LEN && d[len - STAMP_EXT_LEN] == 0xc1 && d[len - 1] <= 100) {
		len -= STAMP_EXT_LEN;
		if (len == 0) return;
	}

	// Interface discovery: flags of signed (0x01) at most, as encrypted (0x02)
	// hides the name
	if (len > 2 && d[0] <= 0x01 && (d[1] & 0xf0) == 0x80) {
		static const uint8_t key[] = {0xcc, 0xff};
		read_string(d, len, after_key(d, len, key, sizeof(key)), false, out, out_size);
		return;
	}

	// RRC hub
	if (d[0] >= 0xa0 && d[0] <= 0xb7) {
		static const uint8_t key[] = {0x63, 'h', 'u', 'b'};
		read_string(d, len, after_key(d, len, key, sizeof(key)), true, out, out_size);
		return;
	}

	if ((d[0] & 0xf0) == 0x90) {
		if (len < 2) return;
		const uint8_t* value;
		size_t value_len;
		if ((d[1] & 0xe0) == 0xa0) {                            // fixstr
			value = d + 2;
			value_len = d[1] & 0x1f;
		} else if ((d[1] == 0xc4 || d[1] == 0xd9) && len >= 3) { // bin8, str8
			value = d + 3;
			value_len = d[2];
		} else {
			return;
		}
		if (value + value_len > d + len) return;
		clean_text((const char*)value, value_len, out, out_size);
		return;
	}

	// Plain text, as long as it has no control bytes
	for (size_t i = 0; i < len; i++) {
		if (d[i] < 0x20 || d[i] == 0x7f) return;
	}
	clean_text((const char*)d, len, out, out_size);
}

class Listener : public RNS::AnnounceHandler {
public:
	// Not called: microReticulum calls the one with the packet, below
	void received_announce(const RNS::Bytes&, const RNS::Identity&, const RNS::Bytes&) override {}

	// The packet carries the hop count and signal of this announce as it
	// arrived, where the path table and the interface may already hold a later
	// packet's. Hops count the receiving one, so 1 is heard directly.
	void received_announce(const RNS::Bytes& destination_hash, const RNS::Identity& announced_identity,
			const RNS::Bytes& app_data, const RNS::Packet& packet) override {
		if (packet.hops() != 1 || !announced_identity) return;
		RNS::Bytes id = announced_identity.hash();
		if (id.size() != ID_LEN) return;

		// Set from the interface as the packet came in; NaN only if it had none
		Entry& e = heard(id.data(),
			isnan(packet.rssi()) ? lora_interface.r_stat_rssi() : packet.rssi(),
			isnan(packet.snr()) ? lora_interface.r_stat_snr() : packet.snr());

		char name[NAME_LEN + 1];
		read_name(app_data, name, sizeof(name));
		if (name[0]) strcpy(e.name, name);
		if (destination_hash.size() == ID_LEN) {
			memcpy(e.destination, destination_hash.data(), ID_LEN);
			e.destination_hops = 0;
			e.has_destination = true;
		}
	}
};

void begin(const RNS::Interface& interface) {
	lora_interface = interface;
	RNS::Transport::register_announce_handler(std::make_shared<Listener>());
}

}
