#include "history/History.h"

#include <Arduino.h>
#include <math.h>
#include <string.h>

#include <microReticulum/Reticulum.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Destination.h>
#include <microReticulum/Utilities/OS.h>

#include "board/Board.h"
#include "radio/Radio.h"
#include "lora/LoRaInterface.h"
#include "status/Status.h"
#include "log/Log.h"

namespace history {

static const uint8_t VERSION = 1;
static const size_t RECORD_LEN = 21;
static const size_t MAX_RECORDS = 72;               // hours
static const size_t HEADER_LEN = 7;                 // version, record length, count, clock now
static const uint32_t HOUR_S = 3600;
static const uint32_t NOISE_EVERY_MS = 60000;
static const char* const FILE_NAME = "history";
static const char* const REQUEST_PATH = "/rrptr/history";

static const uint8_t FLAG_STARTED = 0x01;
static const uint8_t FLAG_RADIO_OFF = 0x02;

static Radio* radio = nullptr;
static LoRaInterface* lora = nullptr;
static char path[64];

// Records, oldest first
static uint8_t records[MAX_RECORDS][RECORD_LEN];
static size_t count = 0;

// The hour being sampled
static bool started = false;
static uint32_t hour = 0;                           // node clock / HOUR_S
static bool first_hour = true;
static uint32_t last_noise = 0;                     // millis
static int noise_min = 0;
static float noise_sum = 0;
static uint32_t noise_count = 0;
static uint32_t rx_at_start = 0, tx_at_start = 0, airtime_at_start = 0;

static uint32_t clock_now() {
	return (uint32_t)RNS::Utilities::OS::time();
}

static void put16(uint8_t* p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }

static void load() {
	if (!RNS::Utilities::OS::file_exists(path)) return;
	RNS::Bytes saved;
	size_t size = RNS::Utilities::OS::read_file(path, saved);
	if (size < 3 || saved.data()[0] != VERSION || saved.data()[1] != RECORD_LEN) {
		R_WARNING("History: saved file not readable, starting afresh");
		return;
	}
	size_t n = saved.data()[2];
	if (n > MAX_RECORDS || size != 3 + n * RECORD_LEN) {
		R_WARNING("History: saved file the wrong size, starting afresh");
		return;
	}
	memcpy(records, saved.data() + 3, n * RECORD_LEN);
	count = n;
}

static void save() {
	uint8_t head[3] = { VERSION, (uint8_t)RECORD_LEN, (uint8_t)count };
	RNS::Bytes data(head, sizeof(head));
	data << RNS::Bytes(&records[0][0], count * RECORD_LEN);
	if (RNS::Utilities::OS::write_file(path, data) != data.size()) R_WARNING("History: could not save");
}

static void start_hour(uint32_t now) {
	hour = now / HOUR_S;
	noise_min = 0;
	noise_sum = 0;
	noise_count = 0;
	const LoRaInterface::Stats* s = lora ? &lora->stats() : nullptr;
	rx_at_start = s ? s->rx_packets : 0;
	tx_at_start = s ? s->tx_packets : 0;
	airtime_at_start = s ? s->tx_airtime_ms : 0;
}

static int8_t clamp8(float v) {
	if (v < -127) return -127;
	if (v > 127) return 127;
	return (int8_t)lroundf(v);
}

static void close_hour(uint32_t now) {
	uint8_t r[RECORD_LEN];
	put32(r, now);
	put16(r + 4, board.battery_mv());
	float c = board.mcu_temperature_c();
	put16(r + 6, (uint16_t)(isnan(c) ? -32768 : (int16_t)lroundf(c * 10)));
	r[8] = (uint8_t)(noise_count ? clamp8(noise_min) : -128);
	r[9] = (uint8_t)(noise_count ? clamp8(noise_sum / noise_count) : -128);
	const LoRaInterface::Stats* s = lora ? &lora->stats() : nullptr;
	uint32_t rx = s ? s->rx_packets - rx_at_start : 0;
	uint32_t tx = s ? s->tx_packets - tx_at_start : 0;
	uint32_t airtime = s ? (s->tx_airtime_ms - airtime_at_start) / 100 : 0;
	put16(r + 10, rx > 0xffff ? 0xffff : rx);
	put16(r + 12, tx > 0xffff ? 0xffff : tx);
	put16(r + 14, airtime > 0xffff ? 0xffff : airtime);
	put32(r + 16, (uint32_t)(status::pool_size() ? status::pool_lowest() : status::heap_lowest()));
	r[20] = (first_hour ? FLAG_STARTED : 0) | ((lora && lora->online()) ? 0 : FLAG_RADIO_OFF);

	if (count == MAX_RECORDS) {
		memmove(&records[0][0], &records[1][0], (MAX_RECORDS - 1) * RECORD_LEN);
		count--;
	}
	memcpy(records[count++], r, RECORD_LEN);
	save();
	first_hour = false;
	R_INFO("History: hour recorded, %u held", (unsigned)count);
}

// The request data is one msgpack value: nil, or an unsigned integer
static bool parse_since(const RNS::Bytes& data, uint32_t& since) {
	since = 0;
	if (data.size() == 0) return true;
	const uint8_t* d = data.data();
	uint8_t t = d[0];
	if (t == 0xc0) return true;
	if (t <= 0x7f) { since = t; return true; }
	if (t == 0xcc && data.size() >= 2) { since = d[1]; return true; }
	if (t == 0xcd && data.size() >= 3) { since = (d[1] << 8) | d[2]; return true; }
	if (t == 0xce && data.size() >= 5) { since = ((uint32_t)d[1] << 24) | ((uint32_t)d[2] << 16) | (d[3] << 8) | d[4]; return true; }
	if (t == 0xcf && data.size() >= 9) {
		if (d[1] | d[2] | d[3] | d[4]) { since = 0xffffffff; return true; }
		since = ((uint32_t)d[5] << 24) | ((uint32_t)d[6] << 16) | (d[7] << 8) | d[8];
		return true;
	}
	return false;
}

static RNS::Bytes history_handler(const RNS::Bytes&, const RNS::Bytes& data, const RNS::Bytes&, const RNS::Bytes&,
		const RNS::Identity&, double) {
	uint32_t since;
	if (!parse_since(data, since)) return {RNS::Bytes::NONE};
	size_t first = 0;
	while (first < count && get32(records[first]) <= since) first++;
	size_t n = count - first;

	uint8_t head[HEADER_LEN] = { VERSION, (uint8_t)RECORD_LEN, (uint8_t)n };
	put32(head + 3, clock_now());
	size_t len = HEADER_LEN + n * RECORD_LEN;
	// The response must be msgpack: one bin
	uint8_t bin[3] = { 0xc5, (uint8_t)(len >> 8), (uint8_t)len };
	RNS::Bytes response(bin, sizeof(bin));
	response << RNS::Bytes(head, sizeof(head));
	if (n) response << RNS::Bytes(&records[first][0], n * RECORD_LEN);
	return response;
}

void begin(Radio* r, LoRaInterface* l) {
	radio = r;
	lora = l;
	snprintf(path, sizeof(path), "%s/%s", RNS::Reticulum::storagepath(), FILE_NAME);
	load();

	RNS::Destination mgmt = RNS::Transport::remote_management_destination();
	if (mgmt) {
		mgmt.register_request_handler(REQUEST_PATH, history_handler, RNS::Type::Destination::ALLOW_LIST,
			RNS::Transport::remote_management_allowed());
	}
	R_INFO("History: %u hours held", (unsigned)count);
}

void print(Print out) {
	if (count == 0) { out("no hours recorded yet"); return; }
	uint32_t now = clock_now();
	out("ago     battery  MCU     noise min/avg  rx    tx    airtime  mem low  flags");
	for (size_t i = count; i-- > 0; ) {
		const uint8_t* r = records[i];
		uint32_t t = get32(r);
		long ago_min = now >= t ? (long)((now - t) / 60) : 0;
		int16_t temp = (int16_t)(r[6] | (r[7] << 8));
		char temp_text[12];
		if (temp == -32768) snprintf(temp_text, sizeof(temp_text), "-");
		else snprintf(temp_text, sizeof(temp_text), "%.1f C", temp / 10.0f);
		char noise_text[16];
		if ((int8_t)r[8] == -128) snprintf(noise_text, sizeof(noise_text), "-");
		else snprintf(noise_text, sizeof(noise_text), "%d/%d dBm", (int8_t)r[8], (int8_t)r[9]);
		out("%2ldh%02ldm  %4u mV  %-6s  %-13s  %-4u  %-4u  %5.1f s  %-7lu  %s%s",
			ago_min / 60, ago_min % 60, r[4] | (r[5] << 8), temp_text, noise_text,
			r[10] | (r[11] << 8), r[12] | (r[13] << 8), (r[14] | (r[15] << 8)) / 10.0f, (unsigned long)get32(r + 16),
			(r[20] & FLAG_STARTED) ? "started " : "", (r[20] & FLAG_RADIO_OFF) ? "radio-off" : "");
	}
}

void close_now() {
	uint32_t now = clock_now();
	close_hour(now);
	start_hour(now);
}

void loop() {
	uint32_t now = clock_now();
	if (!started) {
		started = true;
		start_hour(now);
		last_noise = millis() - NOISE_EVERY_MS;
	}

	if (radio && lora && lora->online() && millis() - last_noise >= NOISE_EVERY_MS
			&& !radio->transmitting() && !radio->scanning() && !radio->receiving_packet()) {
		last_noise = millis();
		float rssi = radio->current_rssi();
		if (!isnan(rssi)) {
			int v = (int)lroundf(rssi);
			if (noise_count == 0 || v < noise_min) noise_min = v;
			noise_sum += rssi;
			noise_count++;
		}
	}

	if (now / HOUR_S != hour) {
		try {
			close_hour(now);
		} catch (const std::exception& e) {
			R_ERROR("History: recording failed: %s", e.what());
		}
		start_hour(now);
	}
}

}
