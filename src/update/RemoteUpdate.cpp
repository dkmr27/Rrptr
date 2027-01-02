#include "update/RemoteUpdate.h"

#if RRPTR_REMOTE_UPDATE

#include <Arduino.h>
#include <string.h>
#include <memory>
#include <new>

#include <SHA256.h>
#include <microReticulum/Destination.h>
#include <microReticulum/Packet.h>
#include <microReticulum/Reticulum.h>
#include <microReticulum/Transport.h>

#include "log/Log.h"
#include "settings/Settings.h"
#include "storage/Storage.h"
#include "update/Install.h"
#if defined(RRPTR_DEBUG_LOG)
#include "board/Board.h"
#include "console/Console.h"
#endif

namespace update {

static const char* const REQUEST_PATH = "/rrptr/update";
static const uint8_t VERSION = 1;

enum Command : uint8_t { START = 1, STATUS = 2, CANCEL = 3, INSTALL = 4, CONFIRM = 5, REVERT = 6 };
enum Result  : uint8_t { OK = 0, OFF = 1, BAD_REQUEST = 2, NO_ROOM = 3, STORAGE_ERROR = 4, NOT_POSSIBLE = 5 };
enum State   : uint8_t { NONE = 0, RECEIVING = 1, CHECKING = 2, VERIFIED = 3, FAILED = 4 };
enum Type    : uint8_t { DATA = 1, ASK = 2, REPORT = 3 };
static const uint8_t TYPE_ASKS = 0x80;

static const size_t SHA_LEN = 32, SESSION_LEN = 4, KEY_LEN = 16, CODE_LEN = 8;
static const size_t HEAD_LEN = 2 + SESSION_LEN + 1;
static const size_t DATA_HEAD_LEN = HEAD_LEN + 3;
static const size_t CHUNK_LEN = 216;               // fills one LoRa frame
static const size_t BLOCK_CHUNKS = 32;
static const size_t BLOCK_LEN = CHUNK_LEN * BLOCK_CHUNKS;
static const size_t START_LEN = 2 + 4 + SHA_LEN + SESSION_LEN + KEY_LEN;
static const uint32_t IMAGE_MAX = 1024 * 1024;     // the nRF52840's whole flash
static const uint32_t ROOM_SPARE = 128 * 1024;     // left free for the node's own files
static const size_t CHECK_LEN = 1024;              // hashed at a time

// What is saved beside the image
struct Meta {
	uint8_t  version, state;
	uint8_t  spare[2];
	uint32_t size;
	uint8_t  sha[SHA_LEN];
	uint8_t  session[SESSION_LEN];
	uint8_t  key[KEY_LEN];
};
static Meta meta = {};
static uint32_t saved = 0;                         // bytes in the image file
static std::unique_ptr<uint8_t[]> block;           // only while receiving
static uint32_t held = 0;                          // bitmap of the chunks in it
static uint32_t chunks_received = 0, chunks_repeated = 0;
static uint32_t last_heard = 0;                    // millis

static char image_file[48], meta_path[48];
static RNS::Destination in_dest(RNS::Type::NONE);
static RNS::Destination out_dest(RNS::Type::NONE);

static bool report_due = false;
static uint8_t report_number = 0;

static SHA256 check_hash;
static microStore::File check_file;
static uint32_t checked = 0;

static uint32_t get32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static void put32(uint8_t* p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = v >> (8 * i); }

// ─── The image and its state ────────────────────────────────
static uint16_t block_number() { return saved / BLOCK_LEN; }
static size_t block_len() { return std::min((size_t)(meta.size - saved), BLOCK_LEN); }
static size_t block_chunks() { return (block_len() + CHUNK_LEN - 1) / CHUNK_LEN; }

static bool save_meta() {
	return storage_filesystem().writeFile(meta_path, (const uint8_t*)&meta, sizeof(meta)) == sizeof(meta);
}

static void set_state(State state) {
	meta.state = state;
	if (!save_meta()) R_ERROR("Update: state could not be saved");
}

static void remove_files() {
	microStore::FileSystem& fs = storage_filesystem();
	if (check_file) check_file.close();
	if (fs.exists(image_file)) fs.remove(image_file);
	if (fs.exists(meta_path)) fs.remove(meta_path);
}

static void clear() {
	remove_files();
	meta = {};
	saved = 0;
	held = 0;
	block.reset();
	report_due = false;
}

void cancel() {
	if (meta.state != NONE) R_INFO("Update: image deleted");
	clear();
}

static bool start_check() {
	block.reset();
	check_hash.reset();
	checked = 0;
	check_file = storage_filesystem().open(image_file, microStore::File::ModeRead);
	if (!check_file) return false;
	meta.state = CHECKING;   // not saved: after a restart the check starts again
	return true;
}

// Ready to take chunks, or to check if they are all here
static bool resume() {
	held = 0;
	if (saved >= meta.size) return start_check();
	meta.state = RECEIVING;
	if (!block) block.reset(new (std::nothrow) uint8_t[BLOCK_LEN]);
	return (bool)block;
}

static Result start(const uint8_t* p) {
	uint32_t size = get32(p);
	const uint8_t* sha = p + 4;
	if (size == 0 || size > IMAGE_MAX) return BAD_REQUEST;

	bool same = meta.state != NONE && meta.state != FAILED && meta.size == size && !memcmp(meta.sha, sha, SHA_LEN);
	if (!same) {
		clear();
		if (storage_filesystem().storageAvailable() < size + ROOM_SPARE) return NO_ROOM;
		meta.version = VERSION;
		meta.size = size;
		memcpy(meta.sha, sha, SHA_LEN);
		meta.state = RECEIVING;
	}
	memcpy(meta.session, sha + SHA_LEN, SESSION_LEN);
	memcpy(meta.key, sha + SHA_LEN + SESSION_LEN, KEY_LEN);
	if (!save_meta()) { clear(); return STORAGE_ERROR; }
	chunks_received = chunks_repeated = 0;
	last_heard = millis();
	if (!same && !resume()) { clear(); return STORAGE_ERROR; }
	R_INFO("Update: %s an image of %lu bytes, %lu saved", same ? "carrying on with" : "receiving",
		(unsigned long)meta.size, (unsigned long)saved);
	return OK;
}

static void save_block() {
	size_t len = block_len();
	size_t wrote = 0;
	uint32_t began = millis();
	{
		microStore::File file = storage_filesystem().open(image_file, microStore::File::ModeAppend, true);
		if (file) {
			wrote = file.write(block.get(), len);
			file.close();
		}
	}
	// A short write cannot be taken back, so the image is no use after one
	if (wrote != len || storage_filesystem().size(image_file) != saved + len) {
		R_ERROR("Update: block %u could not be saved", block_number());
		block.reset();
		set_state(FAILED);
		return;
	}
	saved += len;
	held = 0;
	R_INFO("Update: %lu of %lu bytes saved, block written in %lu ms", (unsigned long)saved, (unsigned long)meta.size,
		(unsigned long)(millis() - began));
	if (saved >= meta.size && !start_check()) set_state(FAILED);
}

static void check_some() {
	uint8_t buf[CHECK_LEN];
	size_t want = std::min((size_t)(meta.size - checked), sizeof(buf));
	size_t got = want ? check_file.read(buf, want) : 0;
	if (want && got != want) {
		check_file.close();
		R_ERROR("Update: image could not be read back");
		set_state(FAILED);
		return;
	}
	check_hash.update(buf, got);
	checked += got;
	if (checked < meta.size) return;

	check_file.close();
	uint8_t sha[SHA_LEN];
	check_hash.finalize(sha, sizeof(sha));
	bool good = !memcmp(sha, meta.sha, SHA_LEN);
	set_state(good ? VERIFIED : FAILED);
	if (good) R_INFO("Update: image complete and verified, %lu bytes", (unsigned long)meta.size);
	else R_ERROR("Update: image complete but its SHA-256 is wrong");
}

// ─── Packets ────────────────────────────────────────────────
static void make_code(const uint8_t* data, size_t len, uint8_t* code) {
	SHA256 hash;
	uint8_t full[SHA_LEN];
	hash.resetHMAC(meta.key, KEY_LEN);
	hash.update(data, len);
	hash.finalizeHMAC(meta.key, KEY_LEN, full, sizeof(full));
	memcpy(code, full, CODE_LEN);
}

static void take_chunk(const uint8_t* p, size_t len) {
	uint16_t number = p[0] | (p[1] << 8);
	uint8_t chunk = p[2];
	if (meta.state != RECEIVING || !block || number != block_number() || chunk >= block_chunks()) return;
	size_t at = chunk * CHUNK_LEN;
	if (len - 3 != std::min(block_len() - at, CHUNK_LEN)) return;
	if (held & (1UL << chunk)) { chunks_repeated++; return; }
	memcpy(block.get() + at, p + 3, len - 3);
	held |= 1UL << chunk;
	chunks_received++;
	uint32_t all = block_chunks() == 32 ? 0xffffffffUL : (1UL << block_chunks()) - 1;
	if (held == all) save_block();
}

static void received(const RNS::Bytes& bytes, const RNS::Packet& packet) {
	(void)packet;
	const uint8_t* p = bytes.data();
	size_t len = bytes.size();
	if (!settings::update_enabled || meta.state == NONE) return;
	if (len < HEAD_LEN + CODE_LEN || p[0] != VERSION || memcmp(p + 2, meta.session, SESSION_LEN)) return;
	uint8_t type = p[1] & ~TYPE_ASKS;
	if (type != DATA && type != ASK) return;
	len -= CODE_LEN;
	uint8_t code[CODE_LEN];
	make_code(p, len, code);
	if (memcmp(code, p + len, CODE_LEN)) {
		R_INFO("Update: packet with a wrong code ignored");
		return;
	}
	last_heard = millis();
	if (type == DATA && len > DATA_HEAD_LEN) take_chunk(p + HEAD_LEN, len - HEAD_LEN);
	if (type == ASK || (p[1] & TYPE_ASKS)) {
		report_due = true;       // sent from loop(), once this packet is dealt with
		report_number = p[HEAD_LEN - 1];
	}
}

static void send_report() {
	uint8_t p[HEAD_LEN + 7 + CODE_LEN];
	p[0] = VERSION;
	p[1] = REPORT;
	memcpy(p + 2, meta.session, SESSION_LEN);
	p[HEAD_LEN - 1] = report_number;
	p[HEAD_LEN] = meta.state;
	p[HEAD_LEN + 1] = block_number() & 0xff;
	p[HEAD_LEN + 2] = block_number() >> 8;
	put32(p + HEAD_LEN + 3, held);
	make_code(p, HEAD_LEN + 7, p + HEAD_LEN + 7);
	RNS::Packet(out_dest, RNS::Bytes(p, sizeof(p))).send();
}

// ─── Control ────────────────────────────────────────────────
static RNS::Bytes respond(Result result, const char* why = "") {
	static const size_t FIXED = 2 + 3 + 8 + SHA_LEN + 1 + SHA_LEN, WHY_MAX = 100;
	uint8_t r[FIXED + WHY_MAX];
	size_t why_len = std::min(strlen(why), WHY_MAX);
	r[0] = 0xc4;                 // msgpack bin
	r[1] = FIXED + why_len - 2;
	r[2] = VERSION;
	r[3] = result;
	r[4] = meta.state;
	put32(r + 5, meta.size);
	put32(r + 9, saved);
	memcpy(r + 13, meta.sha, SHA_LEN);
	r[13 + SHA_LEN] = install::state();
	const uint8_t* running = install::running_sha();
	if (running) memcpy(r + 14 + SHA_LEN, running, SHA_LEN);
	else memset(r + 14 + SHA_LEN, 0, SHA_LEN);
	memcpy(r + FIXED, why, why_len);
	return RNS::Bytes(r, FIXED + why_len);
}

static RNS::Bytes respond_install(const char* why) { return why ? respond(NOT_POSSIBLE, why) : respond(OK); }

static RNS::Bytes request_handler(const RNS::Bytes&, const RNS::Bytes& data, const RNS::Bytes&, const RNS::Bytes&,
		const RNS::Identity&, double) {
	if (!settings::update_enabled) return respond(OFF);
	const uint8_t* p = data.data();
	if (data.size() < 4 || p[0] != 0xc4 || p[1] != data.size() - 2 || p[2] != VERSION) return respond(BAD_REQUEST);
	size_t len = p[1];
	// The image is needed until the new firmware is confirmed
	if ((p[3] == START || p[3] == CANCEL) && (install::busy() || install::state() == install::TRIAL)) {
		return respond(NOT_POSSIBLE, "an install is under way, or waits to be confirmed");
	}
	switch (p[3]) {
	case START:  return respond(len == START_LEN ? start(p + 4) : BAD_REQUEST);
	case STATUS: return respond(OK);
	case CANCEL: cancel(); return respond(OK);
	case INSTALL: return respond_install(install::start());
	case CONFIRM: return respond_install(install::confirm());
	case REVERT:  return respond_install(install::revert());
	default:     return respond(BAD_REQUEST);
	}
}

// Carries on after a restart. A block that was not finished is sent again.
static void load() {
	microStore::FileSystem& fs = storage_filesystem();
	if (!fs.exists(meta_path)) return;
	if (fs.readFile(meta_path, (uint8_t*)&meta, sizeof(meta)) != sizeof(meta) || meta.version != VERSION
			|| meta.size == 0 || meta.size > IMAGE_MAX) {
		clear();
		return;
	}
	saved = fs.exists(image_file) ? fs.size(image_file) : 0;
	if (saved > meta.size || (saved < meta.size && (saved % BLOCK_LEN || meta.state == VERIFIED))) {
		R_ERROR("Update: the unfinished image is damaged, deleted");
		clear();
		return;
	}
	if (meta.state == RECEIVING && !resume()) set_state(FAILED);
	R_INFO("Update: holding %lu of %lu bytes", (unsigned long)saved, (unsigned long)meta.size);
}

void begin(const RNS::Interface& interface) {
	(void)interface;
	snprintf(image_file, sizeof(image_file), "%s/update.bin", RNS::Reticulum::storagepath());
	snprintf(meta_path, sizeof(meta_path), "%s/update.dat", RNS::Reticulum::storagepath());
	load();
	in_dest = RNS::Destination({RNS::Type::NONE}, RNS::Type::Destination::IN, RNS::Type::Destination::PLAIN, "rrptrupdate", "data");
	in_dest.set_packet_callback(received);
	out_dest = RNS::Destination({RNS::Type::NONE}, RNS::Type::Destination::OUT, RNS::Type::Destination::PLAIN, "rrptrupdate", "data");
	RNS::Destination mgmt = RNS::Transport::remote_management_destination();
	if (mgmt) {
		mgmt.register_request_handler(REQUEST_PATH, request_handler, RNS::Type::Destination::ALLOW_LIST,
			RNS::Transport::remote_management_allowed());
	}
}

void loop() {
	if (report_due) {
		report_due = false;
		try {
			send_report();
		} catch (const std::exception& e) {
			R_ERROR("Update: report not sent: %s", e.what());
		}
	}
	if (meta.state == CHECKING) check_some();
	install::loop();
}

bool busy() { return report_due || meta.state == CHECKING || install::busy(); }

#if defined(RRPTR_DEBUG_LOG)
static bool take_usb(uint8_t* to, size_t len) {
	uint32_t last = millis();
	while (len) {
		if (console.available()) { *to++ = console.read(); len--; last = millis(); }
		else if (millis() - last > 5000) return false;
		else delay(1);
	}
	return true;
}

void load_usb(uint32_t size, Print out) {
	if (!size || size > IMAGE_MAX || install::busy() || install::state() == install::TRIAL) { out("Error: not now"); return; }
	clear();
	block.reset(new (std::nothrow) uint8_t[BLOCK_LEN]);
	out("ready");
	if (!block || !take_usb(meta.sha, SHA_LEN)) { clear(); out("Error: nothing came"); return; }
	meta.version = VERSION;
	meta.size = size;
	meta.state = RECEIVING;
	save_meta();
	while (meta.state == RECEIVING) {
		if (!take_usb(block.get(), block_len())) { clear(); out("Error: it stopped coming"); return; }
		save_block();
		board.watchdog_feed();
		console.print(".");
	}
	out("all there");
}
#endif

bool holding() { return meta.state != NONE; }
bool verified() { return meta.state == VERIFIED; }
const char* image_path() { return image_file; }

void print(Print out) {
	static const char* const NAMES[] = { "none", "receiving", "checking", "complete and verified", "failed" };
	if (meta.state == NONE) { out("no image held"); return; }
	out("%s, %lu of %lu bytes saved (%lu%%)", NAMES[meta.state], (unsigned long)saved, (unsigned long)meta.size,
		(unsigned long)(saved * 100ULL / meta.size));
	out("SHA-256 %s", RNS::Bytes(meta.sha, SHA_LEN).toHex().c_str());
	if (meta.state == RECEIVING) {
		out("since the last start: %lu packets, %lu repeated, last heard %lu s ago", (unsigned long)chunks_received,
			(unsigned long)chunks_repeated, (unsigned long)((millis() - last_heard) / 1000));
	}
}

}

#else

namespace update {
	void begin(const RNS::Interface&) {}
	void loop() {}
	bool busy() { return false; }
	void print(Print) {}
	void cancel() {}
	bool holding() { return false; }
	bool verified() { return false; }
	const char* image_path() { return ""; }
}

#endif
