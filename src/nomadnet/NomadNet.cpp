#include "nomadnet/NomadNet.h"

#if RRPTR_NOMADNET

#include <Arduino.h>
#include <stdarg.h>
#include <stdio.h>
#include <algorithm>
#include <vector>

#include <microReticulum/Cryptography/Random.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Transport.h>
#include <microReticulum/Provisioning/Provisioning.h>
#include <microReticulum/Provisioning/Ids.h>

#include "board/Board.h"
#include "cli/Cli.h"
#include "discovery/Discovery.h"
#include "log/Log.h"
#include "lora/LoRaInterface.h"
#include "neighbours/Neighbours.h"
#include "neighbours/Symmetry.h"
#include "radio/Radio.h"
#include "reboot/Reboot.h"
#include "settings/Settings.h"
#include "status/Status.h"
#include "stamps/DestinationStamp.h"
#include "update/Install.h"
#include "update/RemoteUpdate.h"

using RNS::Bytes;
using RNS::Identity;

namespace nomadnet {

// As microReticulum's management announce
static const uint32_t ANNOUNCE_INTERVAL_MS = 2UL * 60 * 60 * 1000;
// First announce after boot, in 0..15 s of random extra time, so nodes restarting
// together after a power cut do not all transmit at once
static const uint32_t BOOT_ANNOUNCE_DELAY_MS = 30000;
static const uint32_t BOOT_ANNOUNCE_JITTER_STEP_MS = 60;   // times a random byte
static const size_t HEADER_LEN = 3;     // msgpack bin16 header
// A link is a request, so a reload repeats its action: limit what that can cost
static const uint32_t ANNOUNCE_COOLDOWN_MS = 30000;

static RNS::Destination dest(RNS::Type::NONE);
static Radio* radio = nullptr;
static LoRaInterface* lora = nullptr;
static uint32_t next_announce = 0;     // millis
#if defined(RRPTR_DSTAMP_TEST)
// RNS 1.6 destination stamp, a test: see stamps/DestinationStamp.h
static stamps::DestinationStamp dstamp;
#endif
// The reboot and OTA links' paths have a part chosen at boot. They stop working
// once the node has rebooted, so a reload cannot reboot it again, and another
// node's page cannot carry a working link to them.
static char reboot_path[32];
static char ota_path[32];

// One page is built at a time, as requests are handled in the main loop
static char page[1400];
static size_t page_len = 0;

static void add(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void add(const char* fmt, ...) {
	size_t room = sizeof(page) - HEADER_LEN - page_len;
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(page + HEADER_LEN + page_len, room, fmt, args);
	va_end(args);
	if (n > 0) page_len += std::min((size_t)n, room - 1);
}

// #!c=0 stops the client caching the page, as the numbers change. Micron is
// written with no blank line after the heading, so it stays compact.
static void start_page(const char* title) {
	page_len = 0;
	add("#!c=0\n>%s\n", title);
}

// The library expects a response already in msgpack; clients expect bytes
static Bytes finish_page() {
	page[0] = 0xc5;
	page[1] = page_len >> 8;
	page[2] = page_len & 0xff;
	return Bytes((const uint8_t*)page, HEADER_LEN + page_len);
}

static void add_back_link() { add("\n`[Back`:/page/index.mu]\n"); }

static void add_uptime() {
	uint32_t up = millis() / 1000;
	add("Uptime: %lud %02lu:%02lu:%02lu\n", (unsigned long)(up / 86400), (unsigned long)(up / 3600 % 24),
		(unsigned long)(up / 60 % 60), (unsigned long)(up % 60));
}

static bool is_admin(const Identity& identity) {
	if (!identity) return false;
	std::vector<Bytes> list = RNS::Provisioning::Provisioner::instance()
		.field(RNS::Provisioning::Ns::GeneralConfig::Id,
			RNS::Provisioning::Ns::GeneralConfig::Field::RemoteManagementAllowed).as_bytes_list();
	return std::find(list.begin(), list.end(), identity.hash()) != list.end();
}

// The answer to a request that failed the admin check, instead of no response,
// which a client can only show as a timeout
static Bytes denied_page(const Identity& identity) {
	start_page("Admin only");
	if (identity) {
		add("Your identity %s is not on this node's remote management list.\n", identity.hash().toHex().c_str());
	} else {
		add("This page needs an identified link. Identify to this node in your client, then reload.\n");
	}
	add_back_link();
	return finish_page();
}

// ─── Pages ──────────────────────────────────────────────────
static Bytes index_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity&, double) {
	char name[neighbours::NAME_LEN + 1];
	std::string node = settings::node_name();
	neighbours::clean_text(node.data(), node.size(), name, sizeof(name));
	start_page("Rrptr");
	add("%s\n\n", name);
	add("`[General statistics`:/page/stats.mu]\n");
	add("`[Admin statistics`:/page/admin.mu]\n");
	return finish_page();
}

static Bytes stats_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity&, double) {
	start_page("General statistics");
	add("Firmware: Rrptr %s\n", RRPTR_VERSION);
	add_uptime();
	const RadioConfig& c = settings::radio0;
	if (radio && lora && lora->online()) {
		add("Radio: %.3f MHz, %g kHz, SF%u, CR4/%u, %d dBm\n", c.freq_hz / 1e6, c.bandwidth_hz / 1000.0, c.sf, c.cr,
			radio->applied_power_dbm());
	} else {
		add("Radio: off\n");
	}
	if (lora) {
		const LoRaInterface::Stats& s = lora->stats();
		uint32_t up = millis() / 1000;
		add("Packets: %lu received, %lu sent\n", s.rx_packets, s.tx_packets);
		add("Airtime: %.2f%%\n", up ? s.tx_airtime_ms / 10.0f / up : 0.0f);
	}
	add("Paths: %u\n", (unsigned)RNS::Transport::new_path_table().size());
	add_back_link();
	return finish_page();
}

static Bytes admin_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Admin statistics");
	add_uptime();
	add("Reset: %s\n", board.reset_reason());
	if (board.last_crash()) add("Last crash: %s\n", board.last_crash());
	if (board.crash_stack()) add("Crash %s\n", board.crash_stack());
	float mcu_c = board.mcu_temperature_c();
	if (isnan(mcu_c)) add("Battery: %u mV\n", board.battery_mv());
	else add("Battery: %u mV, MCU %.1f C\n", board.battery_mv(), mcu_c);
	if (status::pool_size()) add("Pool free: %lu bytes, lowest %lu\n", (unsigned long)status::pool_free(), (unsigned long)status::pool_lowest());
	add("Heap free: %lu bytes, lowest %lu\n", (unsigned long)status::heap_free(), (unsigned long)status::heap_lowest());
	if (radio && lora && lora->online()) {
		add("Last RSSI %.1f dBm, SNR %.2f dB\n", radio->packet_rssi(), radio->packet_snr());
		add("Noise floor %.1f dBm\n", radio->current_rssi());
	}
	if (lora) {
		const LoRaInterface::Stats& s = lora->stats();
		add("RX: %lu packets, %lu frames, %lu errors, %lu no CRC, %lu orphans, %lu overflows\n", s.rx_packets, s.rx_frames, s.rx_errors,
			s.rx_no_crc, s.rx_orphans, radio ? (unsigned long)radio->rx_overflows() : 0UL);
		add("TX: %lu packets, %lu dropped, %lu queued, channel busy %lu\n", s.tx_packets, s.tx_dropped, lora->queued(),
			s.tx_busy);
	}
	add("Paths %u, destinations %u, announces %u, links %u\n", (unsigned)RNS::Transport::new_path_table().size(),
		(unsigned)Identity::known_destinations().size(), (unsigned)RNS::Transport::announce_table().size(),
		(unsigned)RNS::Transport::active_links().size());
	add("\n`[Heard neighbours`:/page/neighbours.mu]\n");
	add("`[Controls`:/page/controls.mu]\n");
	add_back_link();
	return finish_page();
}

static Bytes neighbours_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Heard neighbours");
	if (neighbours::count() == 0) add("None heard since boot.\n");
	else add("D direct only, U relay, S it hears us, O it does not\n\n");
	for (size_t i = 0; i < neighbours::count(); i++) {
		const neighbours::Entry& e = neighbours::get(i);
		char age[8];
		neighbours::format_age(e.heard_ms, age, sizeof(age));
		add("%c %s", symmetry::letter(e), Bytes(e.id, neighbours::ID_LEN).toHex().c_str());
		add(" %.1f dBm %.1f dB %s ago %s\n", e.rssi, e.snr, age, e.name);
	}
	if (settings::symmetry_mode == settings::SYMMETRY_FILTER || symmetry::filtered_count()) {
		add("\nAnnounces dropped from one-way relays: %lu\n", (unsigned long)symmetry::filtered_count());
	}
	add("\n`[Admin statistics`:/page/admin.mu]\n");
	return finish_page();
}

// ─── Controls ───────────────────────────────────────────────
enum AnnounceType { AN_MGMT, AN_PROBE, AN_NOMAD, AN_DISCOVERY, AN_COUNT };
static const char* const ANNOUNCE_LABEL[AN_COUNT] = { "Management", "Probe", "NomadNet", "Discovery" };
static uint32_t last_sent[AN_COUNT];
static bool sent_before[AN_COUNT];

// Sends one announce unless it was sent moments ago; returns what happened
static const char* send_announce(AnnounceType type) {
	if (!lora || !lora->online()) return "radio off";
	if (sent_before[type] && millis() - last_sent[type] < ANNOUNCE_COOLDOWN_MS) return "sent recently, not repeated";
	const char* result = "queued";
	try {
		switch (type) {
		case AN_MGMT: {
			RNS::Destination d = RNS::Transport::remote_management_destination();
			if (!d) return "off";
			d.announce();
			break;
		}
		case AN_PROBE: {
			RNS::Destination d = RNS::Transport::probe_destination();
			if (!d) return "off";
			d.announce();
			break;
		}
		case AN_NOMAD:
			announce();
			break;
		case AN_DISCOVERY:
			switch (discovery::announce()) {
			case discovery::ANNOUNCE_OFF: return "off";
			case discovery::ANNOUNCE_WAITING: result = "goes out once its stamp is found"; break;
			default: break;
			}
			break;
		default:
			return "unknown";
		}
	}
	catch (const std::exception& e) {
		R_WARNING("NomadNet: announce failed: %s", e.what());
		return "failed";
	}
	last_sent[type] = millis();
	sent_before[type] = true;
	return result;
}

static void add_controls_link() { add("\n`[Back to controls`:/page/controls.mu]\n"); }

// The announces from `first` to `last`, and a page saying how each went
static Bytes announce_page(const Identity& identity, AnnounceType first, AnnounceType last) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Announce");
	for (int t = first; t <= last; t++) {
		const char* result = send_announce((AnnounceType)t);
		add("%s: %s\n", ANNOUNCE_LABEL[t], result);
	}
	add_controls_link();
	return finish_page();
}

static Bytes announce_all_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	return announce_page(identity, AN_MGMT, AN_DISCOVERY);
}
static Bytes announce_mgmt_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	return announce_page(identity, AN_MGMT, AN_MGMT);
}
static Bytes announce_probe_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	return announce_page(identity, AN_PROBE, AN_PROBE);
}
static Bytes announce_nomad_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	return announce_page(identity, AN_NOMAD, AN_NOMAD);
}
static Bytes announce_discovery_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	return announce_page(identity, AN_DISCOVERY, AN_DISCOVERY);
}

static Bytes controls_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Controls");
	add("`[Announce: all`:/page/announce_all.mu]\n");
	add("`[Announce: management`:/page/announce_mgmt.mu]\n");
	add("`[Announce: probe`:/page/announce_probe.mu]\n");
	add("`[Announce: NomadNet`:/page/announce_nomad.mu]\n");
	if (settings::discovery_enabled) add("`[Announce: discovery`:/page/announce_discovery.mu]\n");
	add("\n`[Command line`:/page/cmd.mu]\n");
	add("\n`[Reboot`:/page/reboot.mu]\n");
	if (board.has_ota()) add("`[Firmware update (OTA)`:/page/ota.mu]\n");
#if RRPTR_REMOTE_UPDATE
	add("`[Remote update`:/page/update.mu]\n");
#endif
	add("\n`[Back to admin statistics`:/page/admin.mu]\n");
	return finish_page();
}

static Bytes reboot_confirm_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Reboot");
	add("Reboot this node? Links to it will close.\n\n");
	add("`[Yes, reboot now`:%s]\n", reboot_path);
	add("`[Cancel`:/page/controls.mu]\n");
	return finish_page();
}

static Bytes reboot_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	reboot::request();
	start_page("Rebooting");
	add("The node is rebooting. This link will close.\n");
	return finish_page();
}

static Bytes ota_confirm_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Firmware update");
	for (const char* const* help = board.ota_help(); help && *help; help++) add("%s\n", *help);
	add("Links to it will close.\n\n");
	add("`[Yes, start the update`:%s]\n", ota_path);
	add("`[Cancel`:/page/controls.mu]\n");
	return finish_page();
}

static Bytes ota_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	reboot::request_ota();
	start_page("Firmware update");
	add("The node is rebooting into its update mode. This link will close.\n");
	return finish_page();
}

// ─── Command line ───────────────────────────────────────────
// Runs a console command and shows its reply. A reload sends the same request
// again, so each form carries a token that works once: a reload of the result
// says so instead of running the command again.

// Room left for the output, keeping enough for the end of the page
static const size_t CMD_OUTPUT_END = sizeof(page) - HEADER_LEN - 300;
static char cmd_token[9] = "";
static bool cmd_cut_short = false;

static void add_cmd_form() {
	snprintf(cmd_token, sizeof(cmd_token), "%s", RNS::Cryptography::random(4).toHex().c_str());
	add("\nCommand: `B333`<40|cmd`>`b\n");
	add("`[Run`:/page/cmd_run.mu`cmd|t=%s]\n", cmd_token);
	add("\n`[Back to controls`:/page/controls.mu]\n");
}

static void cmd_output(const char* line) {
	size_t len = strlen(line) + 1;
	if (cmd_cut_short || page_len + len > CMD_OUTPUT_END) {
		cmd_cut_short = true;
		return;
	}
	add("%s\n", line);
}

// Reads a msgpack string (or bytes) at p. Returns the byte after it, or null.
static const uint8_t* read_text(const uint8_t* p, const uint8_t* end, const uint8_t** text, size_t* len) {
	if (p >= end) return nullptr;
	uint8_t type = *p++;
	size_t n;
	if ((type & 0xe0) == 0xa0) n = type & 0x1f;                         // fixstr
	else if ((type == 0xd9 || type == 0xc4) && p < end) n = *p++;        // str8, bin8
	else if ((type == 0xda || type == 0xc5) && p + 1 < end) { n = p[0] << 8 | p[1]; p += 2; }  // str16, bin16
	else return nullptr;
	if ((size_t)(end - p) < n) return nullptr;
	*text = p;
	*len = n;
	return p + n;
}

// Copies the value of one of the request's fields ("field_cmd", "var_t"), as
// NomadNet sends them: a map of text to text. False if it is not there.
static bool request_field(const Bytes& data, const char* key, char* out, size_t out_size) {
	const uint8_t* p = data.data();
	const uint8_t* end = p + data.size();
	if (p >= end) return false;
	size_t count;
	if ((*p & 0xf0) == 0x80) count = *p++ & 0x0f;                        // fixmap
	else if (*p == 0xde && p + 2 < end) { count = p[1] << 8 | p[2]; p += 3; }  // map16
	else return false;
	size_t key_len = strlen(key);
	for (size_t i = 0; i < count; i++) {
		const uint8_t *k, *v;
		size_t kn, vn;
		if (!(p = read_text(p, end, &k, &kn))) return false;
		if (!(p = read_text(p, end, &v, &vn))) return false;
		if (kn == key_len && !memcmp(k, key, kn)) {
			size_t n = 0;
			for (size_t j = 0; j < vn && n + 1 < out_size; j++) {
				if (v[j] >= 32 && v[j] < 127) out[n++] = (char)v[j];  // printable only
			}
			out[n] = 0;
			return true;
		}
	}
	return false;
}

static Bytes cmd_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Command line");
	add("Runs a command as on the serial console. Type help for the list (it is cut short here).\n");
	add_cmd_form();
	return finish_page();
}

static Bytes cmd_run_page(const Bytes&, const Bytes& data, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Command line");
	char token[sizeof(cmd_token) + 8];
	char text[129];
	if (!cmd_token[0] || !request_field(data, "var_t", token, sizeof(token)) || strcmp(token, cmd_token)) {
		add("Nothing was run: this command was run already, or the page is out of date.\n");
	} else if (!request_field(data, "field_cmd", text, sizeof(text)) || !text[0]) {
		add("Type a command, then Run.\n");
	} else {
		cmd_token[0] = 0;  // used
		R_INFO("NomadNet: command from %s: %s", identity.hash().toHex().c_str(), text);
		add("`=\n> %s\n", text);
		cmd_cut_short = false;
		try {
			cli::run_line(text, cmd_output);
		}
		catch (...) {
			cmd_output("Error while running the command");
		}
		if (cmd_cut_short) add("... (cut short: the page is full)\n");
		add("`=\n");
	}
	add_cmd_form();
	return finish_page();
}

// ─── Remote update ──────────────────────────────────────────
#if RRPTR_REMOTE_UPDATE
// As on the command line, each link that does something works once. All but
// confirming ask first, on a page whose link then carries the token.
static char update_token[9] = "";

static void add_line(const char* fmt, ...) {
	char line[160];
	va_list args;
	va_start(args, fmt);
	vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	add("%s\n", line);
}

static void new_update_token() {
	snprintf(update_token, sizeof(update_token), "%s", RNS::Cryptography::random(4).toHex().c_str());
}

static Bytes update_page(const Bytes&, const Bytes&, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Remote update");
	add("Receiving images: %s\n\n", settings::update_enabled ? "on" : "off");
	update::print(add_line);
	add("\n");
	install::print(add_line);
	add("\n");
	if (install::state() == install::TRIAL) {
		new_update_token();
		add("`[Confirm: keep this firmware`:/page/update_do.mu`a=confirm|t=%s]\n", update_token);
		add("`[Go back to the old firmware`:/page/update_do.mu`a=revert]\n");
	} else if (install::state() != install::SAVING) {
		if (update::verified() && install::state() != install::NOT_AVAILABLE) add("`[Install the image`:/page/update_do.mu`a=install]\n");
		if (update::holding()) add("`[Delete the image`:/page/update_do.mu`a=delete]\n");
	}
	add("`[Reload`:/page/update.mu]\n");
	add_controls_link();
	return finish_page();
}

static Bytes update_do_page(const Bytes&, const Bytes& data, const Bytes&, const Bytes&, const Identity& identity, double) {
	if (!is_admin(identity)) return denied_page(identity);
	start_page("Remote update");
	char action[12] = "", token[sizeof(update_token) + 8];
	request_field(data, "var_a", action, sizeof(action));
	const bool inst = !strcmp(action, "install"), revert = !strcmp(action, "revert"), del = !strcmp(action, "delete");
	if (!request_field(data, "var_t", token, sizeof(token))) {
		if (inst) {
			add("Install the image? The node saves its firmware, restarts and is off the air for about a minute.\n");
			add("The new firmware is then on trial: confirm it here, or the old one comes back.\n\n");
		} else if (revert) add("Go back to the old firmware? The node restarts and is off the air for about a minute.\n\n");
		else if (del) add("Delete the image? It would have to be sent again from the start.\n\n");
		if (inst || revert || del) {
			new_update_token();
			add("`[Yes, %s`:/page/update_do.mu`a=%s|t=%s]\n", inst ? "install it" : revert ? "go back" : "delete it", action, update_token);
		} else add("Nothing was done.\n");
	} else if (!update_token[0] || strcmp(token, update_token)) {
		add("Nothing was done: this was done already, or the page is out of date.\n");
	} else {
		update_token[0] = 0;  // used
		R_INFO("NomadNet: update %s from %s", action, identity.hash().toHex().c_str());
		const char* why = nullptr;
		if (inst) why = install::start();
		else if (revert) why = install::revert();
		else if (!strcmp(action, "confirm")) why = install::confirm();
		else if (!del) why = "unknown action";
		else if (install::busy() || install::state() == install::TRIAL) why = "an install is under way";
		else update::cancel();
		if (why) add("Not done: %s.\n", why);
		else if (inst) add("Saving the firmware, then the node restarts. Come back in about 2 minutes to confirm.\n");
		else if (revert) add("The node is restarting to put the old firmware back.\n");
		else add(del ? "Image deleted.\n" : "Confirmed: this firmware stays.\n");
	}
	add("\n`[Back to remote update`:/page/update.mu]\n");
	return finish_page();
}
#endif

// ─── Set-up and announcing ──────────────────────────────────
void begin(Radio* r, LoRaInterface* l) {
	if (!settings::nomadnet_enabled) return;
	radio = r;
	lora = l;
	dest = RNS::Destination(RNS::Transport::identity(), RNS::Type::Destination::IN, RNS::Type::Destination::SINGLE,
		"nomadnetwork", "node");
	const auto allow = RNS::Type::Destination::ALLOW_ALL;   // the admin pages check for themselves
	dest.register_request_handler("/page/index.mu", index_page, allow);
	dest.register_request_handler("/page/stats.mu", stats_page, allow);
	dest.register_request_handler("/page/admin.mu", admin_page, allow);
	dest.register_request_handler("/page/neighbours.mu", neighbours_page, allow);
	dest.register_request_handler("/page/controls.mu", controls_page, allow);
	dest.register_request_handler("/page/announce_all.mu", announce_all_page, allow);
	dest.register_request_handler("/page/announce_mgmt.mu", announce_mgmt_page, allow);
	dest.register_request_handler("/page/announce_probe.mu", announce_probe_page, allow);
	dest.register_request_handler("/page/announce_nomad.mu", announce_nomad_page, allow);
	dest.register_request_handler("/page/announce_discovery.mu", announce_discovery_page, allow);
	dest.register_request_handler("/page/cmd.mu", cmd_page, allow);
	dest.register_request_handler("/page/cmd_run.mu", cmd_run_page, allow);
#if RRPTR_REMOTE_UPDATE
	dest.register_request_handler("/page/update.mu", update_page, allow);
	dest.register_request_handler("/page/update_do.mu", update_do_page, allow);
#endif
	dest.register_request_handler("/page/reboot.mu", reboot_confirm_page, allow);
	snprintf(reboot_path, sizeof(reboot_path), "/page/reboot_%s.mu", RNS::Cryptography::random(3).toHex().c_str());
	dest.register_request_handler(reboot_path, reboot_page, allow);
	if (board.has_ota()) {
		dest.register_request_handler("/page/ota.mu", ota_confirm_page, allow);
		snprintf(ota_path, sizeof(ota_path), "/page/ota_%s.mu", RNS::Cryptography::random(3).toHex().c_str());
		dest.register_request_handler(ota_path, ota_page, allow);
	}
	// microReticulum answers a path request with an announce of its own, without
	// app_data unless the destination has a default: without one, a client that
	// found the node that way shows it as "Peer <hash>" instead of by name
	dest.set_default_app_data(Bytes(settings::node_name()));
#if defined(RRPTR_DSTAMP_TEST)
	dstamp.begin(dest, "nomadnetwork.node", "nomadnet_dstamp");
#endif
	next_announce = millis() + BOOT_ANNOUNCE_DELAY_MS
		+ RNS::Cryptography::random(1).data()[0] * BOOT_ANNOUNCE_JITTER_STEP_MS;
	R_INFO("NomadNet page on %s", dest.hash().toHex().c_str());
}

bool announce() {
	if (!dest) return false;
#if defined(RRPTR_DSTAMP_TEST)
	if (!dstamp.ready()) {
		next_announce = millis();   // the loop sends it once the stamp is found
		return true;
	}
#endif
	next_announce = millis() + ANNOUNCE_INTERVAL_MS;
	// Kept up to date for path request answers, in case the name has changed
	Bytes name(settings::node_name());
#if defined(RRPTR_DSTAMP_TEST)
	dstamp.append(name);
#endif
	dest.set_default_app_data(name);
	dest.announce(name);
	return true;
}

void loop() {
	if (!dest || !lora || !lora->online() || (int32_t)(millis() - next_announce) < 0) return;
#if defined(RRPTR_DSTAMP_TEST)
	if (!dstamp.ready()) return;
#endif
	announce();
}

const RNS::Destination& destination() { return dest; }

}

#endif
