#include "cli/Cli.h"

#include <Arduino.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <array>
#include <new>
#include <vector>

#if defined(RRPTR_MCU_ESP32)
#include <soc/rtc_cntl_reg.h>
#endif

#include <microReticulum/Transport.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Cryptography/Random.h>
#include <microReticulum/Provisioning/Provisioning.h>
#include <microReticulum/Provisioning/Ids.h>

#include "board/Board.h"
#if defined(RRPTR_MCU_NRF52)
#include "board/nrf52/NRF52Board.h"
#endif
#include "radio/Radio.h"
#include "lora/LoRaInterface.h"
#include "settings/Settings.h"
#include "status/Status.h"
#include "storage/Storage.h"
#include "log/Log.h"
#include "console/Console.h"
#include "discovery/Discovery.h"
#include "neighbours/Neighbours.h"
#include "neighbours/Symmetry.h"
#include "update/Install.h"
#include "update/RemoteUpdate.h"
#include "linktest/LinkTest.h"
#include "history/History.h"
#include "nomadnet/NomadNet.h"
#include "reboot/Reboot.h"
#include "bench/CryptoBench.h"
#include "board/Ed25519Verify.h"

using RNS::Provisioning::Provisioner;
using RNS::Provisioning::Value;
namespace GeneralConfig = RNS::Provisioning::Ns::GeneralConfig;

namespace cli {

static const size_t CLI_LINE_MAX = 128;
static const size_t ADMIN_MAX = 32;     // the library's limit for the allowed list

#ifndef BOARD_LOOP_IDLE_MS
	#define BOARD_LOOP_IDLE_MS 50
#endif
uint32_t loop_idle_ms = BOARD_LOOP_IDLE_MS;

static Radio* radio = nullptr;
static LoRaInterface* lora = nullptr;
static char line[CLI_LINE_MAX + 1];
static size_t line_len = 0;
static bool erase_armed = false;
static bool ota_armed = false;
static bool purge_armed = false;
// Where replies go while run_line() runs a command for something other than the console
static Output capture = nullptr;

void begin(Radio* r, LoRaInterface* l) {
	radio = r;
	lora = l;
}

// ─── Output helpers ─────────────────────────────────────────
static void reply(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void reply(const char* fmt, ...) {
	char buf[192];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	if (capture) { capture(buf); return; }
	console.print(buf);
	console.print("\r\n");
}

static void prompt() { console.print("> "); }

static bool commit(uint16_t ns) {
	if (Provisioner::instance().commit(ns)) return true;
	reply("Error: could not save the setting");
	return false;
}

static bool set_int(uint16_t ns, uint16_t field, long long value) {
	if (!Provisioner::instance().field(ns, field, Value(value))) {
		reply("Error: value out of range");
		return false;
	}
	return true;
}

static bool parse_on_off(const char* arg, bool& out) {
	if (!arg) return false;
	if (!strcmp(arg, "on"))  { out = true;  return true; }
	if (!strcmp(arg, "off")) { out = false; return true; }
	return false;
}

// 32 hex characters -> 16-byte hash
static bool parse_hash(const char* hex, RNS::Bytes& out) {
	if (!hex || strlen(hex) != 32) return false;
	uint8_t raw[16];
	for (int i = 0; i < 16; i++) {
		char byte[3] = { hex[i * 2], hex[i * 2 + 1], 0 };
		char* end;
		raw[i] = strtoul(byte, &end, 16);
		if (*end) return false;
	}
	out = RNS::Bytes(raw, sizeof(raw));
	return true;
}

static void print_radio() {
	const RadioConfig& c = settings::radio0;
	if (c.freq_hz == 0) {
		reply("radio not configured (set radio <MHz>,<kHz>,<SF>,<CR>[,<dBm>])");
		return;
	}
	char bw[16];
	snprintf(bw, sizeof(bw), "%g", c.bandwidth_hz / 1000.0);
	reply("%.3f,%s,%u,%u,%d", c.freq_hz / 1e6, bw, c.sf, c.cr, c.power_dbm);
}

// ─── Commands ───────────────────────────────────────────────
static void cmd_ver() {
	reply("Rrptr %s (%s, built %s)", RRPTR_VERSION, RRPTR_GIT_HASH, RRPTR_BUILD_DATE);
	reply("microReticulum %s", RRPTR_URTN_REV);
}

static void cmd_hw() {
	reply("board %s", board.name());
#if defined(RRPTR_MCU_NRF52)
	reply("mcu nRF52840");
#elif defined(RRPTR_MCU_ESP32)
	reply("mcu ESP32");
#endif
	if (radio) {
		const RadioConfig& c = radio->config();
		reply("radio0 %s, max %d dBm", radio->chip_name(), radio->max_output_power(c.freq_hz));
	} else {
		reply("radio0 not available");
	}
	reply("storage %s", storage_description());
	const char* bootloader = board.bootloader_version();
	if (bootloader) reply("bootloader %s", bootloader);
}

static void cmd_bat() {
	reply("%u mV", board.battery_mv());
}

static void cmd_stats() {
	if (status::start_error()) reply("ERROR: start-up failed, only partly running: %s", status::start_error());
	uint32_t up = millis() / 1000;
	reply("uptime %lud %02lu:%02lu:%02lu, reset: %s", (unsigned long)(up / 86400),
		(unsigned long)(up / 3600 % 24), (unsigned long)(up / 60 % 60), (unsigned long)(up % 60),
		board.reset_reason());
	if (board.last_crash()) reply("last crash: %s", board.last_crash());
	if (board.crash_stack()) reply("crash %s", board.crash_stack());
	float mcu_c = board.mcu_temperature_c();
	if (isnan(mcu_c)) reply("battery %u mV", board.battery_mv());
	else reply("battery %u mV, MCU %.1f C", board.battery_mv(), mcu_c);
	if (status::pool_size()) {
		reply("pool free %lu of %lu bytes, lowest %lu", (unsigned long)status::pool_free(), (unsigned long)status::pool_size(),
			(unsigned long)status::pool_lowest());
	}
	reply("heap free %lu bytes, lowest %lu", (unsigned long)status::heap_free(), (unsigned long)status::heap_lowest());
	if (radio && lora) {
		const LoRaInterface::Stats& s = lora->stats();
		if (lora->online()) {
			reply("radio online, last RSSI %.1f dBm, SNR %.2f dB, noise floor %.1f dBm",
				radio->packet_rssi(), radio->packet_snr(), radio->current_rssi());
		} else {
			reply("radio off");
		}
		float airtime_pct = up ? s.tx_airtime_ms / 10.0f / up : 0;
		reply("rx %lu packets (%lu frames), errors %lu, no-crc %lu, orphans %lu, overflows %lu",
			s.rx_packets, s.rx_frames, s.rx_errors, s.rx_no_crc, s.rx_orphans, (unsigned long)radio->rx_overflows());
		reply("tx %lu packets, dropped %lu, queued %lu, channel busy %lu, airtime %lu ms (%.2f%%)",
			s.tx_packets, s.tx_dropped, lora->queued(), s.tx_busy, s.tx_airtime_ms, airtime_pct);
	}
	reply("paths %u, destinations %u, announces %u, links %u",
		(unsigned)RNS::Transport::new_path_table().size(),
		(unsigned)RNS::Identity::known_destinations().size(),
		(unsigned)RNS::Transport::announce_table().size(),
		(unsigned)RNS::Transport::active_links().size());
#if (defined(RRPTR_MCU_NRF52) || defined(RRPTR_MCU_ESP32)) && defined(RRPTR_DEBUG_LOG)
	reply("ed25519 checks: %lu found valid by %s, %lu checked in software", (unsigned long)ed25519_verify::verified,
		ed25519_verify::backend, (unsigned long)ed25519_verify::fallbacks);
#endif
}

// Transport identity plus the destinations the node announces
static void cmd_get_id() {
	if (!RNS::Transport::identity()) { reply("Error: no identity yet"); return; }
	const RNS::Destination& mgmt = RNS::Transport::remote_management_destination();
	const RNS::Destination& probe = RNS::Transport::probe_destination();
	reply("Transport ID %s", RNS::Transport::identity().hash().toHex().c_str());
	reply("\r\nDestinations:");
	reply("Mgmt         %s", mgmt ? mgmt.hash().toHex().c_str() : "off");
	reply("Probe        %s", probe ? probe.hash().toHex().c_str() : "off");
	const RNS::Destination& disc = discovery::destination();
	reply("Discovery    %s", disc ? disc.hash().toHex().c_str() : "off");
#if RRPTR_NOMADNET
	const RNS::Destination& page = nomadnet::destination();
	reply("NomadNet     %s", page ? page.hash().toHex().c_str() : "off");
#endif
}

// announce [mgmt|probe|nomad|discovery]: announce now instead of waiting. microReticulum
// announces mgmt and probe every 2 hours: on an established node the first is
// straight after boot, on a new one after 2 hours of total uptime, as its clock
// carries over reboots. NomadNet announces about 30 s after boot, then every 2 hours;
// discovery, when turned on, about 30 s after boot, then every 6 hours.
static void cmd_announce(char* arg) {
	bool mgmt = !arg || !strcmp(arg, "mgmt");
	bool probe = !arg || !strcmp(arg, "probe");
	bool nomad = !arg || !strcmp(arg, "nomad");
	bool disc = !arg || !strcmp(arg, "discovery");
	if (!mgmt && !probe && !nomad && !disc) { reply("Error: announce [mgmt|probe|nomad|discovery]"); return; }
	if (!lora || !lora->online()) { reply("Error: radio off"); return; }

	int sent = 0;
	try {
		if (mgmt && RNS::Transport::remote_management_destination()) {
			RNS::Destination d = RNS::Transport::remote_management_destination();
			d.announce();
			sent++;
		}
		if (probe && RNS::Transport::probe_destination()) {
			RNS::Destination d = RNS::Transport::probe_destination();
			d.announce();
			sent++;
		}
		if (nomad && nomadnet::announce()) sent++;
		if (disc) {
			discovery::AnnounceResult result = discovery::announce();
			if (result == discovery::ANNOUNCE_SENT) sent++;
			else if (result == discovery::ANNOUNCE_WAITING) reply("discovery announce will go out once its stamp is found");
			else if (arg) { reply("Error: discovery is off"); return; }
		}
	}
	catch (const std::exception& e) {
		reply("Error: %s", e.what());
		return;
	}
	if (sent) reply("OK, %d announce%s queued", sent, sent > 1 ? "s" : "");
	else reply("Error: nothing to announce");
}

// Nodes heard directly, newest first
static void cmd_neighbours() {
	if (neighbours::count() == 0) { reply("none heard since boot"); return; }
	for (size_t i = 0; i < neighbours::count(); i++) {
		const neighbours::Entry& e = neighbours::get(i);
		char age[8];
		neighbours::format_age(e.heard_ms, age, sizeof(age));
		reply("%c %s %.1f dBm %.1f dB %s ago %s", symmetry::letter(e), RNS::Bytes(e.id, neighbours::ID_LEN).toHex().c_str(),
			e.rssi, e.snr, age, e.name);
	}
	if (settings::symmetry_mode == settings::SYMMETRY_FILTER || symmetry::filtered_count()) {
		reply("announces dropped from one-way relays: %lu", (unsigned long)symmetry::filtered_count());
	}
}

// Pong lines arrive after the command has finished, so they go straight to the console
static void print_async(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void print_async(const char* fmt, ...) {
	char buf[192];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	console.print(buf);
	console.print("\r\n");
}

// ping [<id>]: radio link test to one node, or to any in range. Experimental, see
// linktest/LinkTest.h: it may be removed or changed to a SINGLE destination.
static const uint32_t PING_WINDOW_S = 10;

static void cmd_ping(char* arg) {
	if (!lora || !lora->online()) { reply("Error: radio off"); return; }
	RNS::Bytes target;
	if (arg && !parse_hash(arg, target)) { reply("Error: ping [<32 character transport id>]"); return; }
	if (capture) { reply("Error: ping only runs from the serial console"); return; }
	try {
		if (!linktest::ping(arg ? target.data() : nullptr, PING_WINDOW_S, print_async)) {
			reply("Error: a ping is still running");
			return;
		}
	} catch (const std::exception& e) {
		reply("Error: %s", e.what());
		return;
	}
	reply("ping sent to %s, listening for %lu s", arg ? arg : "any node in range", (unsigned long)PING_WINDOW_S);
}

// prov | prov <hash> | prov del <hash>
static void cmd_prov(char* arg1, char* arg2) {
	Provisioner& p = Provisioner::instance();
	std::vector<RNS::Bytes> list =
		p.field(GeneralConfig::Id, GeneralConfig::Field::RemoteManagementAllowed).as_bytes_list();

	if (!arg1) {
		if (list.empty()) reply("no remote admin identities");
		for (const RNS::Bytes& h : list) reply("%s", h.toHex().c_str());
		return;
	}

	bool remove = !strcmp(arg1, "del");
	if (!remove && arg2) { reply("Error: one hash at a time"); return; }
	RNS::Bytes hash;
	if (!parse_hash(remove ? arg2 : arg1, hash)) {
		reply("Error: expected a 32 character identity hash");
		return;
	}
	auto found = std::find(list.begin(), list.end(), hash);
	if (remove) {
		if (found == list.end()) { reply("Error: not in the list"); return; }
		list.erase(found);
	} else {
		if (found != list.end()) { reply("already in the list"); return; }
		if (list.size() >= ADMIN_MAX) { reply("Error: list is full (%u)", (unsigned)ADMIN_MAX); return; }
		list.push_back(hash);
	}
	if (!p.field(GeneralConfig::Id, GeneralConfig::Field::RemoteManagementAllowed, Value(list))) {
		reply("Error: could not update the list");
		return;
	}
	if (commit(GeneralConfig::Id)) reply("OK, reboot to apply");
}

// set radio <MHz>,<kHz>,<SF>,<CR>[,<dBm>]
static void cmd_set_radio(char* arg) {
	if (!arg) { reply("Error: set radio <MHz>,<kHz>,<SF>,<CR>[,<dBm>]"); return; }
	double values[5];
	int count = 0;
	for (char* tok = strtok(arg, ","); tok && count < 5; tok = strtok(nullptr, ",")) {
		char* end;
		values[count] = strtod(tok, &end);
		if (end == tok || *end) { reply("Error: '%s' is not a number", tok); return; }
		count++;
	}
	if (count < 4) { reply("Error: set radio <MHz>,<kHz>,<SF>,<CR>[,<dBm>]"); return; }

	RadioConfig c = settings::radio0;
	c.freq_hz = (uint32_t)(values[0] * 1e6 + 0.5);
	c.bandwidth_hz = (uint32_t)(values[1] * 1e3 + 0.5);
	c.sf = (uint8_t)values[2];
	c.cr = (uint8_t)values[3];
	if (count == 5) c.power_dbm = (int8_t)values[4];
	// Check here for a clear message; the settings commit hook checks again
	if (radio && !radio->config_supported(c)) {
		reply("Error: not supported by this radio, nothing changed");
		return;
	}

	using namespace settings::radio;
	if (!set_int(Id0, Frequency, c.freq_hz) || !set_int(Id0, Bandwidth, c.bandwidth_hz)
			|| !set_int(Id0, SpreadingFactor, c.sf) || !set_int(Id0, CodingRate, c.cr)
			|| !set_int(Id0, TxPower, c.power_dbm)) {
		Provisioner::instance().discard(Id0);
		return;
	}
	if (!commit(Id0)) return;
	// The commit stores power above the board's ceiling as the ceiling
	if (settings::radio0.power_dbm < c.power_dbm) {
		reply("OK, TX power limited to %d dBm on this board", settings::radio0.power_dbm);
	} else {
		reply("OK");
	}
}

static void cmd_set(char* what, char* arg) {
	using namespace settings;
	if (!what) { reply("Error: set what? (type help)"); return; }

	if (!strcmp(what, "radio")) { cmd_set_radio(arg); return; }

	if (!strcmp(what, "tx")) {
		if (!arg) { reply("Error: set tx <dBm>"); return; }
		int dbm = atoi(arg);
		if (!set_int(radio::Id0, radio::TxPower, dbm) || !commit(radio::Id0)) return;
		// The commit stores power above the board's ceiling as the ceiling
		if (radio0.power_dbm < dbm) reply("OK, limited to %d dBm on this board", radio0.power_dbm);
		else reply("OK");
		return;
	}

	if (!strcmp(what, "name")) {
		if (!arg) { reply("Error: set name <name>"); return; }
		if (!Provisioner::instance().field(node::Id, node::Name, Value(arg))) { reply("Error: name too long (max 32)"); return; }
		if (commit(node::Id)) reply("OK");
		return;
	}

	if (!strcmp(what, "agcreset")) {
		long minutes = (arg && !strcmp(arg, "off")) ? 0 : (arg ? atol(arg) : -1);
		if (minutes < 0) { reply("Error: set agcreset <minutes>|0|off"); return; }
		if (set_int(radio::Id0, radio::AgcResetMinutes, minutes) && commit(radio::Id0)) reply("OK");
		return;
	}

	if (!strcmp(what, "rxgain")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set rxgain on|off"); return; }
		if (Provisioner::instance().field(radio::Id0, radio::RxBoostedGain, Value(on)) && commit(radio::Id0)) reply("OK");
		return;
	}

#if RADIO0_CHIP == RADIO_CHIP_SX1262
	if (!strcmp(what, "agcfix")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set agcfix on|off"); return; }
		if (Provisioner::instance().field(radio::Id0, radio::AgcFix, Value(on)) && commit(radio::Id0)) reply("OK, reboot to apply");
		return;
	}
#endif

#if RADIO0_TXEN_LNA_BYPASS
	if (!strcmp(what, "lna")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set lna on|off"); return; }
		if (Provisioner::instance().field(radio::Id0, radio::FemLna, Value(on)) && commit(radio::Id0)) reply("OK");
		return;
	}
#endif

#if RRPTR_NOMADNET
	if (!strcmp(what, "nomadnet")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set nomadnet on|off"); return; }
		if (Provisioner::instance().field(nomad::Id, nomad::Enabled, Value(on)) && commit(nomad::Id)) reply("OK, reboot to apply");
		return;
	}
#endif

	if (!strcmp(what, "discovery")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set discovery on|off"); return; }
		if (Provisioner::instance().field(discovery_ns::Id, discovery_ns::Enabled, Value(on)) && commit(discovery_ns::Id)) reply("OK");
		return;
	}

	if (!strcmp(what, "linktest")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set linktest on|off"); return; }
		if (Provisioner::instance().field(linktest_ns::Id, linktest_ns::Enabled, Value(on)) && commit(linktest_ns::Id)) reply("OK");
		return;
	}

	if (!strcmp(what, "location")) {
		Provisioner& p = Provisioner::instance();
		if (arg && !strcmp(arg, "off")) {
			if (p.field(discovery_ns::Id, discovery_ns::PublishLocation, Value(false)) && commit(discovery_ns::Id)) reply("OK");
			return;
		}
		char* rest = arg;
		double lat = rest ? strtod(rest, &rest) : 0;
		bool good = arg && rest != arg && *rest == ',';
		char* start = good ? rest + 1 : nullptr;
		double lon = good ? strtod(start, &rest) : 0;
		good = good && rest != start && *rest == ',';
		start = good ? rest + 1 : nullptr;
		double hgt = good ? strtod(start, &rest) : 0;
		good = good && rest != start && *rest == 0;
		if (!good || lat < -90 || lat > 90 || lon < -180 || lon > 180 || hgt < -4000 || hgt > 1e6) {
			reply("Error: set location <lat>,<lon>,<height m> | off");
			return;
		}
		p.field(discovery_ns::Id, discovery_ns::Latitude, Value((RNS::Provisioning::ffloat_t)lat));
		p.field(discovery_ns::Id, discovery_ns::Longitude, Value((RNS::Provisioning::ffloat_t)lon));
		p.field(discovery_ns::Id, discovery_ns::Height, Value((RNS::Provisioning::ffloat_t)hgt));
		p.field(discovery_ns::Id, discovery_ns::PublishLocation, Value(true));
		if (commit(discovery_ns::Id)) reply("OK");
		return;
	}

#if RRPTR_REMOTE_UPDATE
	if (!strcmp(what, "remoteupdate")) {
		bool on;
		if (!parse_on_off(arg, on)) { reply("Error: set remoteupdate on|off"); return; }
		if (Provisioner::instance().field(update_ns::Id, update_ns::Enabled, Value(on)) && commit(update_ns::Id)) reply("OK");
		return;
	}
	if (!strcmp(what, "updatebattery")) {
		long mv = !arg ? -1 : !strcmp(arg, "off") ? 0 : atol(arg);
		if (mv && (mv < 3000 || mv > 4200)) { reply("Error: set updatebattery <mV, 3000 to 4200>|off"); return; }
		if (!mv && strcmp(arg, "off")) { reply("Error: set updatebattery <mV, 3000 to 4200>|off"); return; }
		if (set_int(update_ns::Id, update_ns::BatteryLimit, mv) && commit(update_ns::Id)) reply("OK");
		return;
	}
#endif

	if (!strcmp(what, "symmetry")) {
		int mode = !arg ? -1 : !strcmp(arg, "off") ? SYMMETRY_OFF : !strcmp(arg, "watch") ? SYMMETRY_WATCH
			: !strcmp(arg, "filter") ? SYMMETRY_FILTER : -1;
		if (mode < 0) { reply("Error: set symmetry off|watch|filter"); return; }
		if (Provisioner::instance().field(node::Id, node::Symmetry, Value::make_enum(mode)) && commit(node::Id)) reply("OK");
		return;
	}

	if (!strcmp(what, "cad")) {
		int mode = (arg && !strcmp(arg, "on")) ? CHANNEL_CAD : (arg && !strcmp(arg, "off")) ? CHANNEL_LBT : -1;
		if (mode < 0) { reply("Error: set cad on|off"); return; }
		if (Provisioner::instance().field(radio::Id0, radio::ChannelAccess, Value::make_enum(mode)) && commit(radio::Id0)) reply("OK");
		return;
	}

	if (!strcmp(what, "led")) {
		int mode = (arg && !strcmp(arg, "tx")) ? LED_TX : (arg && !strcmp(arg, "off")) ? LED_OFF : -1;
		if (mode < 0) { reply("Error: set led off|tx"); return; }
		if (Provisioner::instance().field(node::Id, node::LedMode, Value::make_enum(mode)) && commit(node::Id)) reply("OK");
		return;
	}

	reply("Error: unknown setting '%s' (type help)", what);
}

static void cmd_get(char* what) {
	using namespace settings;
	if (!what) { reply("Error: get what? (type help)"); return; }
	if (!strcmp(what, "radio"))    { print_radio(); return; }
	if (!strcmp(what, "tx"))       { reply("%d dBm", radio0.power_dbm); return; }
	if (!strcmp(what, "id"))       { cmd_get_id(); return; }
	if (!strcmp(what, "name"))     { reply("%s", node_name().c_str()); return; }
	if (!strcmp(what, "agcreset")) { if (agc_reset_minutes) reply("%u min", agc_reset_minutes); else reply("off"); return; }
	if (!strcmp(what, "led"))      { reply("%s", led_mode == LED_TX ? "tx" : "off"); return; }
	if (!strcmp(what, "cad"))      { reply("%s", channel_access == CHANNEL_CAD ? "on" : "off"); return; }
	if (!strcmp(what, "rxgain"))   { reply("%s", radio0.rx_boosted_gain ? "on" : "off"); return; }
#if RADIO0_CHIP == RADIO_CHIP_SX1262
	if (!strcmp(what, "agcfix"))   {
		// The chip's own value too, as the setting only takes effect at boot
		int16_t reg = radio ? radio->agc_fix_register() : -1;
		if (reg < 0) reply("%s", radio0.agc_fix ? "on" : "off");
		else reply("%s, register 0x8A3 is 0x%02x", radio0.agc_fix ? "on" : "off", reg);
		return;
	}
#endif
#if RADIO0_TXEN_LNA_BYPASS
	if (!strcmp(what, "lna"))      { reply("%s", radio0.fem_lna ? "on" : "off"); return; }
#endif
	if (!strcmp(what, "discovery")) {
		reply("%s%s", discovery_enabled ? "on" : "off", discovery::busy() ? ", finding a stamp" : "");
		return;
	}
#if RRPTR_REMOTE_UPDATE
	if (!strcmp(what, "remoteupdate")) { reply("%s", update_enabled ? "on" : "off"); return; }
	if (!strcmp(what, "updatebattery")) { if (update_battery_mv) reply("%u mV", update_battery_mv); else reply("off"); return; }
#endif
	if (!strcmp(what, "symmetry")) {
		reply("%s", symmetry_mode == SYMMETRY_FILTER ? "filter" : symmetry_mode == SYMMETRY_WATCH ? "watch" : "off");
		return;
	}
	if (!strcmp(what, "linktest"))  { reply("%s", linktest_enabled ? "on" : "off"); return; }
	if (!strcmp(what, "location")) {
		if (location_enabled) reply("%.6f,%.6f,%.1f", latitude, longitude, height);
		else reply("off");
		return;
	}
#if RRPTR_NOMADNET
	if (!strcmp(what, "nomadnet")) { reply("%s", Provisioner::instance().field(nomad::Id, nomad::Enabled).as_bool() ? "on" : "off"); return; }
#endif
	reply("Error: unknown setting '%s' (type help)", what);
}

static void cmd_log(char* arg) {
	if (!arg) { reply("%s", rlog::mode_name(rlog::mode())); return; }
	if (!strcmp(arg, "off"))       rlog::set_mode(rlog::OFF);
	else if (!strcmp(arg, "on"))   rlog::set_mode(rlog::ON);
	else if (!strcmp(arg, "both")) rlog::set_mode(rlog::BOTH);
	else { reply("Error: log on|both|off"); return; }
	reply("OK");
}

// Leaves the node off the air until it is updated or reset, so it asks first
static void cmd_ota(char* arg) {
	if (!board.has_ota()) { reply("Not available: this board has no OTA updater flashed"); return; }
	if (!arg || strcmp(arg, "yes")) {
		for (const char* const* help = board.ota_help(); help && *help; help++) reply("%s", *help);
		reply("Type 'ota yes' to confirm.");
		ota_armed = true;
		return;
	}
	if (!ota_armed) { reply("Type 'ota' first"); return; }
	reply("Rebooting into OTA update mode...");
	reboot::request_ota();
}

// `purge via`: the paths still to remove. Each removal is a flash write of about
// 0.2 s on an nRF52, so they are done one at a time, with the main loop (and so
// the radio) getting a turn in between.
using PathKey = std::array<uint8_t, 16>;
static std::vector<PathKey> purge_list;
static RNS::Bytes purge_relay;
static unsigned purge_removed = 0;
static uint32_t purge_last_ms = 0;
static const uint32_t PURGE_GAP_MS = 300;

static RNS::Persistence::NewPathTable& path_table() {
	return const_cast<RNS::Persistence::NewPathTable&>(RNS::Transport::new_path_table());
}

static void purge_step() {
	if (purge_list.empty() || millis() - purge_last_ms < PURGE_GAP_MS) return;
	RNS::Bytes destination(purge_list.back().data(), purge_list.back().size());
	purge_list.pop_back();
	try {
		// An announce may have moved the path to another relay since it was listed
		RNS::Persistence::DestinationEntry entry;
		if (path_table().get(destination, entry) && entry._received_from == purge_relay
				&& RNS::Transport::expire_path(destination)) purge_removed++;
	}
	catch (const std::exception& e) {
		R_ERROR("Purge: %s", e.what());
	}
	purge_last_ms = millis();
	if (!purge_list.empty()) return;
	std::vector<PathKey>().swap(purge_list);  // gives the memory back
	print_async("purge: %u paths removed, %u left", purge_removed, (unsigned)path_table().size());
}

// Forgets learned paths: all of them, or those through one relay
static void cmd_purge(char* what, char* arg) {
	if (what && !strcmp(what, "via")) {
		purge_armed = false;
		RNS::Bytes relay;
		if (!parse_hash(arg, relay)) { reply("Error: purge via <32 character relay id>"); return; }
		if (!purge_list.empty()) { reply("Error: still removing, %u to go", (unsigned)purge_list.size()); return; }
		for (const auto& path : path_table()) {
			// A path to a node heard directly is not through a relay
			if (path.value._received_from != relay || path.key == relay || path.key.size() != sizeof(PathKey)) continue;
			PathKey key;
			memcpy(key.data(), path.key.data(), key.size());
			purge_list.push_back(key);
		}
		purge_relay = relay;
		purge_removed = 0;
		if (purge_list.empty()) reply("no paths through that relay");
		else reply("OK, removing %u of %u paths, about %u s", (unsigned)purge_list.size(), (unsigned)path_table().size(), (unsigned)(purge_list.size() / 2 + 1));
		return;
	}
	if (!what || strcmp(what, "paths")) { purge_armed = false; reply("Error: purge paths, or purge via <relay id>"); return; }
	if (!arg || strcmp(arg, "yes")) {
		reply("This forgets all learned paths and reboots. Settings and identity are kept.");
		reply("Nodes may be out of reach until they announce again or are asked for.");
		reply("Type 'purge paths yes' to confirm.");
		purge_armed = true;
		return;
	}
	if (!purge_armed) { reply("Type 'purge paths' first"); return; }
	purge_armed = false;
	if (!storage_request_path_purge()) { reply("Error: could not write to storage, nothing changed"); return; }
	reply("Rebooting to delete the paths...");
	reboot::request();
}

static void cmd_erase(char* arg) {
	if (!arg || strcmp(arg, "yes")) {
		reply("This wipes all settings, the transport identity and all tables.");
		reply("Type 'erase yes' to confirm.");
		erase_armed = true;
		return;
	}
	if (!erase_armed) { reply("Type 'erase' first"); return; }
	reply("Erasing storage and rebooting...");
	console.flush();
	storage_filesystem().format();
	delay(100);
	board.reboot();
}

#if defined(RRPTR_DEBUG_LOG)
// Test commands for power measurements; not saved, a reboot undoes them.
//   test radio rx|standby|sleep   put the radio in that state (LoRa offline
//                                 unless rx)
//   test idle <ms>                longest main loop idle per pass
//   test uart off                 switch the console UART off (USB stays)
//   test crash                    a deliberate fault (crash record check)
//   test oom                      take all the memory pool (out-of-memory record check)
//   test tx nocrc                 send one frame without a payload CRC
//                                 (only with -DRRPTR_TEST_NOCRC)
static void cmd_test(char* what, char* arg) {
	if (what && !strcmp(what, "radio") && arg) {
		if (!radio || !lora) { reply("Error: no radio"); return; }
		int16_t state;
		if (!strcmp(arg, "rx")) {
			state = radio->standby();
			if (state == RADIOLIB_ERR_NONE) state = radio->start_receive();
			if (state == RADIOLIB_ERR_NONE) lora->set_online(settings::radio0.freq_hz != 0);
		} else if (!strcmp(arg, "standby") || !strcmp(arg, "sleep")) {
			lora->set_online(false);
			state = !strcmp(arg, "sleep") ? radio->sleep() : radio->standby();
		} else {
			reply("Error: test radio rx|standby|sleep");
			return;
		}
		if (state == RADIOLIB_ERR_NONE) reply("OK");
		else reply("Error: radio %d", state);
		return;
	}
	if (what && !strcmp(what, "idle") && arg) {
		long ms = atol(arg);
		if (ms < 0 || ms > 1000) { reply("Error: test idle 0..1000"); return; }
		loop_idle_ms = ms;
		reply("OK");
		return;
	}
	// A deliberate fault, to check the crash record survives the reset
	if (what && !strcmp(what, "crash")) {
#if defined(RRPTR_MCU_NRF52)
		reply("Crashing... (SHCSR 0x%08lx)", (unsigned long)SCB->SHCSR);
#else
		reply("Crashing...");
#endif
		console.flush();
		__builtin_trap();
	}
#if defined(RRPTR_MCU_ESP32) && CONFIG_IDF_TARGET_ESP32C3
	// The ROM's serial bootloader, on a board without reset and boot lines
	if (what && !strcmp(what, "bootloader")) {
		reply("Restarting in the ROM bootloader, power cycle to leave it");
		console.flush();
		REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
		esp_restart();
	}
#endif
#if defined(RRPTR_MCU_NRF52)
	// What the bootloader has stored about this firmware. It skips its own check
	// of the firmware when the stored CRC is 0. Layout: bootloader_settings_t in
	// the Adafruit nRF52 bootloader.
	if (what && !strcmp(what, "boot")) {
		const uint32_t SETTINGS = 0xFF000, FREE_FROM = 0xED000, FREE_TO = 0xF3000, PAGE = 0x1000;
		const uint16_t* half = (const uint16_t*)SETTINGS;
		const uint32_t* word = (const uint32_t*)SETTINGS;
		reply("settings: bank 0 0x%04x, crc 0x%04x, bank 1 0x%04x, size %lu", half[0], half[1], half[2], (unsigned long)word[2]);
		reply("raw: %08lx %08lx %08lx %08lx %08lx %08lx %08lx", (unsigned long)word[0], (unsigned long)word[1], (unsigned long)word[2],
			(unsigned long)word[3], (unsigned long)word[4], (unsigned long)word[5], (unsigned long)word[6]);
		reply("bootloader at 0x%lx, hardware watchdog %s", (unsigned long)NRF_UICR->NRFFW[0], NRF_WDT->RUNSTATUS ? "running" : "off");
		for (uint32_t page = FREE_FROM; page < FREE_TO; page += PAGE) {
			bool blank = true;
			for (uint32_t at = page; at < page + PAGE; at += 4) if (*(const uint32_t*)at != 0xFFFFFFFF) blank = false;
			if (blank) reply("page 0x%lx blank", (unsigned long)page);
			else reply("page 0x%lx %s", (unsigned long)page, RNS::Bytes((const uint8_t*)page, 44).toHex().c_str());
		}
		// Left by a boot part built with BOOT_TEST_CUTS or _LOG: pages written so far, at each start
		for (const uint32_t* w = (const uint32_t*)0xF2800; w < (const uint32_t*)0xF3000 && *w != 0xFFFFFFFF; w++) {
			reply("installer start: %lu pages touched so far", (unsigned long)*w);
		}
		return;
	}
	// A firmware image over USB, as if received over the radio; see update::load_usb()
	if (what && !strcmp(what, "image") && arg) { update::load_usb(atol(arg), reply); return; }
	// The bootloader's USB drive, for a .uf2 file
	if (what && !strcmp(what, "bootloader")) {
		reply("Restarting in the bootloader, reset to leave it");
		console.flush();
		delay(100);
		NRF52Board::enter_bootloader(0x57);
	}
#endif
	// Stops the main loop the way a deadlock does, waiting without end, to
	// check the watchdog resets the board and records where
	if (what && !strcmp(what, "hang")) {
		reply("Hanging, the watchdog should reset in %u s...", BOARD_WATCHDOG_S);
		console.flush();
		while (true) delay(100);
	}
	// Takes all of the memory pool and keeps it, so microReticulum's next
	// allocation fails as it would when the pool runs out
	if (what && !strcmp(what, "oom")) {
		size_t taken = 0;
		for (size_t size = 4096; size >= 8; ) {
			try {
				new char[size];  // deliberately never freed
				taken += size;
			}
			catch (const std::bad_alloc&) {
				size /= 2;
			}
		}
		reply("Took %u bytes of the pool, waiting for the next allocation...", (unsigned)taken);
		return;
	}
#if defined(RRPTR_TEST_NOCRC)
	// One RNode-format frame sent without a payload CRC; a receiving Rrptr
	// should drop it and count it under no-crc in stats. Verified 2026-11-03;
	// kept for future checks, build with -DRRPTR_TEST_NOCRC to enable.
	if (what && !strcmp(what, "tx") && arg && !strcmp(arg, "nocrc")) {
		if (!radio || !lora || !lora->online()) { reply("Error: radio off"); return; }
		uint8_t frame[24];
		frame[0] = random(16) << 4;  // RNode header: random sequence, not split
		const char* text = "Rrptr no-CRC test";
		size_t n = strlen(text);
		memcpy(frame + 1, text, n);
		int16_t state = radio->test_transmit_no_crc(frame, n + 1);
		if (state == RADIOLIB_ERR_NONE) reply("OK, sent %u bytes without CRC", (unsigned)(n + 1));
		else reply("Error: radio %d", state);
		return;
	}
#endif
	// Fills the path table with fake entries, to measure RAM at a full table. The
	// entries are junk that stays on flash: erase the node afterwards.
	if (what && !strcmp(what, "paths") && arg) {
		long count = atol(arg);
		if (count < 1 || count > 2000) { reply("Error: test paths 1..2000"); return; }
		if (RNS::Transport::get_interfaces().empty()) { reply("Error: no interface"); return; }
		RNS::Interface interface = *RNS::Transport::get_interfaces().begin();
		auto& table = const_cast<RNS::Persistence::NewPathTable&>(RNS::Transport::new_path_table());
		reply("before: %u paths, pool free %lu, heap free %lu", (unsigned)table.size(), (unsigned long)status::pool_free(), (unsigned long)status::heap_free());
		try {
			for (long i = 1; i <= count; i++) {
				double now = RNS::Utilities::OS::time();
				// A real announce is about this long; its contents are only read from flash
				RNS::Packet packet(RNS::Cryptography::random(170));
				RNS::Persistence::DestinationEntry entry(now, RNS::Cryptography::random(16), 1, now + 604800,
					std::vector<RNS::Bytes>(), interface, packet);
				table.put(RNS::Cryptography::random(16), entry, 0);
				if (i % 50 == 0) reply("added %ld: %u paths, pool free %lu, heap free %lu", i, (unsigned)table.size(), (unsigned long)status::pool_free(), (unsigned long)status::heap_free());
				board.watchdog_feed();  // a large count runs far longer than the watchdog allows
				delay(1);
			}
		}
		catch (const std::exception& e) {
			reply("Error: %s", e.what());
		}
		reply("after: %u paths, pool free %lu, heap free %lu. Reboot to prove it loads, erase when done.", (unsigned)table.size(), (unsigned long)status::pool_free(), (unsigned long)status::heap_free());
		return;
	}
#if defined(RRPTR_CRYPTO_TEST)
	if (what && !strcmp(what, "crypto")) {
		int value = arg ? atoi(arg) : 16;
		if (value < 8 || value > 24) { reply("Error: test crypto [8..24]"); return; }
		bench::run(value, reply);
		return;
	}
#endif
	if (what && !strcmp(what, "hour")) {
		history::close_now();
		reply("OK, hour closed");
		return;
	}
	if (what && !strcmp(what, "uart") && arg && !strcmp(arg, "off")) {
		if (!console.has_uart()) { reply("UART already off"); return; }
		reply("UART off until reboot");
		console.end_uart();
		return;
	}
	reply("Error: test radio rx|standby|sleep | idle <ms> | uart off | paths <n>");
}
#endif

static void reply_indented(const char* text) { reply("  %s", text); }

static void cmd_crash(const char* arg) {
	if (arg && !strcmp(arg, "clear")) {
		if (board.clear_crash()) reply("Crash record cleared");
		else reply("Not available: this board keeps no crash record");
		return;
	}
	if (arg) { reply("Error: crash [clear]"); return; }
	const char* crash = board.last_crash();
	reply("last crash: %s", crash ? crash : "none recorded");
	if (board.crash_stack()) reply("crash %s", board.crash_stack());
	if (const status::MemSnapshot* mem = board.crash_snapshot()) {
		reply("tables at the crash:");
		status::describe(*mem, reply_indented);
	}
}

// Free memory and the size of microReticulum's tables: now, at the lowest
// point since boot, and at the last crash
static void cmd_mem() {
	status::MemSnapshot now;
	status::take_snapshot(now);
	reply("now:");
	status::describe(now, reply_indented);
	if (const status::MemSnapshot* low = status::low_snapshot()) {
		reply("lowest since boot:");
		status::describe(*low, reply_indented);
	}
	if (const status::MemSnapshot* mem = board.crash_snapshot()) {
		reply("at the last crash:");
		status::describe(*mem, reply_indented);
	}
}

static void cmd_help() {
	reply("ver                         firmware and microReticulum version");
	reply("hw                          board, radio and storage");
	reply("stats                       uptime, battery, radio and traffic counters");
	reply("bat                         battery voltage");
	reply("crash [clear]               the last recorded crash, or forget it");
	reply("mem                         free memory and table sizes: now, lowest, at the crash");
	reply("get id                     transport identity and destination hashes");
	reply("an|announce [mgmt|probe|nomad|discovery]  announce now (default all)");
	reply("neighbours                  nodes heard directly: D direct only, U relay, S it hears us, O it does not");
	reply("history                     hourly samples held for collection, newest first");
	reply("ping [<id>]                 radio link test, both ways, to one node or any in range");
	reply("prov [<hash> | del <hash>]  list, add or remove remote admin identities");
	reply("set radio <MHz>,<kHz>,<SF>,<CR>[,<dBm>]");
	reply("set|get tx <dBm>            chip output power");
	reply("set|get name <name>         node name");
	reply("set|get agcreset <min>|off  AGC reset interval");
	reply("set|get led off|tx          LED on transmit");
	reply("set|get cad on|off          scan the channel before transmit (off: listen only)");
	reply("set|get rxgain on|off       RX boosted gain (better sensitivity, more current)");
#if RADIO0_CHIP == RADIO_CHIP_SX1262
	reply("set|get agcfix on|off       SX1262 AGC lockup fix, experimental (after a reboot)");
#endif
#if RADIO0_TXEN_LNA_BYPASS
	reply("set|get lna on|off          front-end module's receive LNA (off: bypassed)");
#endif
	reply("set|get discovery on|off    interface discovery announces");
	reply("set|get location <lat>,<lon>,<height m> | off  location in discovery announces");
	reply("set|get linktest on|off     answer radio link test pings");
#if RRPTR_REMOTE_UPDATE
	reply("update [cancel]             firmware image received over the radio, or delete it");
	if (install::state() != install::NOT_AVAILABLE) {
		reply("update install              install it, on trial: the old firmware comes back unless confirmed");
		reply("update confirm|revert       keep the firmware on trial, or go back");
	}
	reply("set|get remoteupdate on|off receive firmware images, experimental");
	if (install::state() != install::NOT_AVAILABLE) reply("set|get updatebattery <mV>|off  do not install with the battery below this");
#endif
	reply("set|get symmetry off|watch|filter  check whether silent relays hear us; filter also drops");
	reply("                            announces from those that do not, experimental");
#if RRPTR_NOMADNET
	reply("set|get nomadnet on|off     NomadNet pages (after a reboot)");
#endif
	reply("get radio                   radio settings");
	if (rlog::debug_build()) reply("log [on|both|off]           log output (debug build: both at boot)");
	else reply("log [on|both|off]           log output (off after every boot)");
	reply("reboot                      restart");
	reply("purge paths                 forget all learned paths and reboot (asks to confirm)");
	reply("purge via <relay id>        forget the paths through one relay");
	reply("erase                       factory reset (asks to confirm)");
	if (board.has_ota()) reply("ota                         firmware update (asks to confirm)");
#if defined(RRPTR_DEBUG_LOG)
	reply("test radio rx|standby|sleep power test: radio state (until reboot)");
	reply("test idle <ms>              power test: longest main loop idle (default %u)", BOARD_LOOP_IDLE_MS);
	reply("test uart off               power test: console UART off (until reboot)");
	reply("test paths <n>              add n fake path entries (erase afterwards)");
	reply("test crash                  crash on purpose, to check the crash record");
	reply("test hang                   stop the main loop, to check the watchdog");
#if defined(RRPTR_MCU_ESP32) && CONFIG_IDF_TARGET_ESP32C3
	reply("test bootloader             restart in the ROM's serial bootloader");
#endif
#if defined(RRPTR_MCU_NRF52)
	reply("test boot                   what the bootloader has stored about this firmware");
	reply("test bootloader             restart in the bootloader's USB drive");
	reply("test image <bytes>          take a remote update image over USB (from a script)");
#endif
	reply("test hour                   close the history hour now");
	reply("test oom                    take all the memory pool, to check the out-of-memory record");
#if defined(RRPTR_TEST_NOCRC)
	reply("test tx nocrc               send one frame without CRC (receivers drop it)");
#endif
#if defined(RRPTR_CRYPTO_TEST)
	reply("test crypto [value]         hardware against software crypto speed (stamp value 16)");
#endif
#endif
}

// ─── Dispatch ───────────────────────────────────────────────
static void run(char* text) {
	char* cmd = strtok(text, " ");
	if (!cmd) return;
	char* arg1 = strtok(nullptr, " ");
	char* arg2 = strtok(nullptr, "");   // the rest of the line (names may contain spaces)
	if (strcmp(cmd, "erase")) erase_armed = false;
	if (strcmp(cmd, "ota")) ota_armed = false;
	if (strcmp(cmd, "purge")) purge_armed = false;

	if (!strcmp(cmd, "ver") || !strcmp(cmd, "version")) cmd_ver();
	else if (!strcmp(cmd, "hw") || !strcmp(cmd, "board")) cmd_hw();
	else if (!strcmp(cmd, "stats")) cmd_stats();
	else if (!strcmp(cmd, "bat")) cmd_bat();
	else if (!strcmp(cmd, "crash")) cmd_crash(arg1);
	else if (!strcmp(cmd, "mem")) cmd_mem();
	else if (!strcmp(cmd, "prov")) cmd_prov(arg1, arg2);
	else if (!strcmp(cmd, "neighbours")) cmd_neighbours();
	else if (!strcmp(cmd, "ping")) cmd_ping(arg1);
	else if (!strcmp(cmd, "history")) history::print(reply);
#if RRPTR_REMOTE_UPDATE
	else if (!strcmp(cmd, "update")) {
		const char* why = nullptr;
		if (!arg1) {
			update::print(reply);
			install::print(reply);
			if (install::state() == install::TRIAL) reply("'update confirm' keeps this firmware, 'update revert' goes back");
			return;
		}
		else if (!strcmp(arg1, "cancel")) {
			if (install::busy() || install::state() == install::TRIAL) why = "an install is under way";
			else update::cancel();
		}
		else if (!strcmp(arg1, "install")) {
			why = install::start();
			if (!why) { reply("OK, saving the running firmware first, then it restarts. 'update' shows how far it is."); return; }
		}
		else if (!strcmp(arg1, "confirm")) why = install::confirm();
		else if (!strcmp(arg1, "revert")) why = install::revert();
		else why = "update [cancel|install|confirm|revert]";
		if (why) reply("Error: %s", why);
		else reply("OK");
	}
#endif
	else if (!strcmp(cmd, "an") || !strcmp(cmd, "announce")) cmd_announce(arg1);
	else if (!strcmp(cmd, "set")) cmd_set(arg1, arg2);
	else if (!strcmp(cmd, "get")) cmd_get(arg1);
	else if (!strcmp(cmd, "log")) cmd_log(arg1);
	else if (!strcmp(cmd, "reboot")) { reply("Rebooting..."); reboot::request(); }
	else if (!strcmp(cmd, "purge")) cmd_purge(arg1, arg2);
	else if (!strcmp(cmd, "erase")) cmd_erase(arg1);
	else if (!strcmp(cmd, "ota")) cmd_ota(arg1);
#if defined(RRPTR_DEBUG_LOG)
	else if (!strcmp(cmd, "test")) cmd_test(arg1, arg2);
#endif
	else if (!strcmp(cmd, "help") || !strcmp(cmd, "?")) cmd_help();
	else reply("Error: unknown command '%s' (type help)", cmd);
}

void run_line(const char* text, Output out) {
	char copy[CLI_LINE_MAX + 1];
	strncpy(copy, text, CLI_LINE_MAX);
	copy[CLI_LINE_MAX] = 0;
	capture = out;
	try {
		run(copy);
	}
	catch (...) {
		capture = nullptr;
		throw;
	}
	capture = nullptr;
}

void poll() {
	purge_step();
	while (console.available()) {
		int c = console.read();
		board.stay_awake();
		if (c == '\r' || c == '\n') {
			if (line_len == 0) { if (c == '\r') { console.print("\r\n"); prompt(); } continue; }
			console.print("\r\n");
			line[line_len] = 0;
			run(line);
			line_len = 0;
			prompt();
		} else if (c == 8 || c == 127) {
			if (line_len > 0) { line_len--; console.print("\b \b"); }
		} else if (c >= 32 && c < 127 && line_len < CLI_LINE_MAX) {
			line[line_len++] = (char)c;
			console.write((char)c);
		}
	}
}

}
