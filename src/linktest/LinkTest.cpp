#include "linktest/LinkTest.h"

#include <Arduino.h>
#include <math.h>
#include <string.h>

#include <microReticulum/Transport.h>
#include <microReticulum/Destination.h>
#include <microReticulum/Packet.h>
#include <microReticulum/Cryptography/Random.h>

#include "settings/Settings.h"
#include "log/Log.h"

namespace linktest {

static const char* const APP_NAME = "radiolinktest";
static const char* const ASPECT = "ping";
static const uint8_t VERSION = 1;
static const uint8_t TYPE_PING = 1;
static const uint8_t TYPE_PONG = 2;
static const size_t NONCE_LEN = 4;
static const size_t PING_LEN = 2 + NONCE_LEN;                 // plus ID_LEN when targeted
static const size_t PONG_HEAD_LEN = 2 + NONCE_LEN + ID_LEN + 4;
static const size_t PONG_NAME_MAX = 32;
static const uint8_t FLAG_SIGNAL = 0x01;

static const uint32_t ANSWER_GAP_MS = 15000;   // at most one answer in this time
static const uint32_t SPREAD_MS = 2000;        // random wait before answering an untargeted ping

static RNS::Interface lora_interface(RNS::Type::NONE);
static RNS::Destination in_dest(RNS::Type::NONE);
static RNS::Destination out_dest(RNS::Type::NONE);

// The responder's answer, waiting for its moment
static bool pong_waiting = false;
static uint32_t pong_due = 0;                  // millis
static RNS::Bytes pong;
static bool answered_before = false;
static uint32_t last_answer = 0;               // millis

// The CLI's ping
static bool pinging = false;
static uint8_t ping_nonce[NONCE_LEN];
static uint32_t ping_sent = 0;                 // millis
static uint32_t ping_window_ms = 0;
static unsigned pongs_heard = 0;
static Print ping_print = nullptr;

static int8_t clamp_byte(float value) {
	if (value < -128) return -128;
	if (value > 127) return 127;
	return (int8_t)lroundf(value);
}

static void send(const RNS::Bytes& data) {
	RNS::Packet(out_dest, data).send();
}

static void answer(const uint8_t* data, size_t len, const RNS::Packet& packet) {
	if (!settings::linktest_enabled) return;
	if (len != PING_LEN && len != PING_LEN + ID_LEN) return;
	const RNS::Bytes& own = RNS::Transport::identity().hash();
	bool targeted = len == PING_LEN + ID_LEN;
	if (targeted && memcmp(data + PING_LEN, own.data(), ID_LEN)) return;
	if (pong_waiting) return;
	if (answered_before && millis() - last_answer < ANSWER_GAP_MS) {
		R_INFO("Link test: ping ignored, answered one %lu s ago", (unsigned long)((millis() - last_answer) / 1000));
		return;
	}

	// Set from the interface as the packet came in; NaN only if it had none
	float rssi = isnan(packet.rssi()) ? lora_interface.r_stat_rssi() : packet.rssi();
	float snr = isnan(packet.snr()) ? lora_interface.r_stat_snr() : packet.snr();
	bool signal = !isnan(rssi) && !isnan(snr);

	std::string name = settings::node_name();
	if (name.size() > PONG_NAME_MAX) name.resize(PONG_NAME_MAX);
	uint8_t head[PONG_HEAD_LEN];
	head[0] = VERSION;
	head[1] = TYPE_PONG;
	memcpy(head + 2, data + 2, NONCE_LEN);
	memcpy(head + 2 + NONCE_LEN, own.data(), ID_LEN);
	head[2 + NONCE_LEN + ID_LEN] = signal ? FLAG_SIGNAL : 0;
	head[3 + NONCE_LEN + ID_LEN] = (uint8_t)(signal ? clamp_byte(rssi) : 0);
	head[4 + NONCE_LEN + ID_LEN] = (uint8_t)(signal ? clamp_byte(snr * 4) : 0);
	head[5 + NONCE_LEN + ID_LEN] = (uint8_t)name.size();
	pong = RNS::Bytes(head, sizeof(head));
	pong << RNS::Bytes((const uint8_t*)name.data(), name.size());

	answered_before = true;
	last_answer = millis();
	pong_waiting = true;
	pong_due = millis() + (targeted ? 0 : random(SPREAD_MS));
	R_INFO("Link test: ping %s, RSSI %.1f dBm, SNR %.2f dB, answering", targeted ? "for this node" : "for any node", rssi, snr);
}

static void heard_pong(const uint8_t* data, size_t len, const RNS::Packet& packet) {
	if (!pinging || len < PONG_HEAD_LEN || memcmp(data + 2, ping_nonce, NONCE_LEN)) return;
	size_t name_len = data[PONG_HEAD_LEN - 1];
	if (name_len > PONG_NAME_MAX || PONG_HEAD_LEN + name_len > len) return;

	float rssi = isnan(packet.rssi()) ? lora_interface.r_stat_rssi() : packet.rssi();
	float snr = isnan(packet.snr()) ? lora_interface.r_stat_snr() : packet.snr();
	const uint8_t* id = data + 2 + NONCE_LEN;
	uint8_t flags = data[2 + NONCE_LEN + ID_LEN];
	int8_t their_rssi = (int8_t)data[3 + NONCE_LEN + ID_LEN];
	int8_t their_snr = (int8_t)data[4 + NONCE_LEN + ID_LEN];

	char name[PONG_NAME_MAX + 1];
	size_t n = 0;
	for (size_t i = 0; i < name_len; i++) {
		char c = (char)data[PONG_HEAD_LEN + i];
		name[n++] = (c >= 32 && c < 127) ? c : '?';   // names come from anyone on the air
	}
	name[n] = 0;

	char there[32];
	if (flags & FLAG_SIGNAL) snprintf(there, sizeof(there), "%d dBm %.2f dB", their_rssi, their_snr / 4.0f);
	else snprintf(there, sizeof(there), "no signal figures");
	pongs_heard++;
	if (ping_print) {
		ping_print("%s %s  out: %s  back: %.1f dBm %.2f dB  %lu ms", RNS::Bytes(id, ID_LEN).toHex().c_str(), name,
			there, rssi, snr, (unsigned long)(millis() - ping_sent));
	}
}

static void received(const RNS::Bytes& bytes, const RNS::Packet& packet) {
	const uint8_t* data = bytes.data();
	size_t len = bytes.size();
	if (len < 2 || data[0] != VERSION) return;
	if (data[1] == TYPE_PING) answer(data, len, packet);
	else if (data[1] == TYPE_PONG) heard_pong(data, len, packet);
}

void begin(const RNS::Interface& interface) {
	lora_interface = interface;
	in_dest = RNS::Destination({RNS::Type::NONE}, RNS::Type::Destination::IN, RNS::Type::Destination::PLAIN, APP_NAME, ASPECT);
	in_dest.set_packet_callback(received);
	out_dest = RNS::Destination({RNS::Type::NONE}, RNS::Type::Destination::OUT, RNS::Type::Destination::PLAIN, APP_NAME, ASPECT);
}

void loop() {
	if (pong_waiting && (int32_t)(millis() - pong_due) >= 0) {
		pong_waiting = false;
		try {
			send(pong);
		} catch (const std::exception& e) {
			R_ERROR("Link test: pong not sent: %s", e.what());
		}
	}
	if (pinging && millis() - ping_sent >= ping_window_ms) {
		pinging = false;
		if (ping_print) ping_print("ping done: %u answer%s", pongs_heard, pongs_heard == 1 ? "" : "s");
	}
}

bool busy() {
	return pong_waiting;
}

bool ping(const uint8_t* target, uint32_t seconds, Print print) {
	if (pinging || !out_dest) return false;
	RNS::Bytes nonce = RNS::Cryptography::random(NONCE_LEN);
	memcpy(ping_nonce, nonce.data(), NONCE_LEN);
	uint8_t head[2] = { VERSION, TYPE_PING };
	RNS::Bytes data(head, sizeof(head));
	data << nonce;
	if (target) data << RNS::Bytes(target, ID_LEN);
	send(data);
	pinging = true;
	ping_sent = millis();
	ping_window_ms = seconds * 1000;
	pongs_heard = 0;
	ping_print = print;
	return true;
}

}
