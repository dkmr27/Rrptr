#include "update/Install.h"

#if defined(RRPTR_IMAGE_AT)

#include <Arduino.h>
#include <string.h>
#include <stddef.h>

#include <SHA256.h>

#include "../../boot/image.h"
extern "C" int inflate_zlib(int (*read)(uint8_t* to, size_t max), int (*write)(const uint8_t* data, size_t len));

#include "board/Board.h"
#include "log/Log.h"
#include "reboot/Reboot.h"
#include "storage/Storage.h"
#include "update/RemoteUpdate.h"

namespace install {

static const uint32_t STATE_PAGE = 0xF2000;
static const uint32_t BOOTLOADER_SETTINGS = 0xFF000;
#ifndef RRPTR_TRIAL_MINUTES
	#define RRPTR_TRIAL_MINUTES 120
#endif
static const uint32_t TRIAL_MS = RRPTR_TRIAL_MINUTES * 60000UL;
#ifndef RRPTR_INSTALL_MIN_MV
	#define RRPTR_INSTALL_MIN_MV 3700      // battery, when not on USB power
#endif
static const uint32_t ROOM_SPARE = 128 * 1024;
static const size_t PIECE = 1024;
static const char* const OLD_PATH = "./old.bin";   // the boot part looks for this name

static const ImageHeader& running = *(const ImageHeader*)RRPTR_IMAGE_AT;
static const UpdateState& saved_state = *(const UpdateState*)STATE_PAGE;

static enum { NOTHING, COPYING, CHECKING } step = NOTHING;
static microStore::File file;
static uint32_t at = 0;
static SHA256 hash;
static uint8_t new_sha[32];
static const char* failed = nullptr;           // why the last attempt stopped

// ─── The state page ─────────────────────────────────────────
// Direct NVMC access, as the SoftDevice is not running
static void nvmc(uint32_t mode) {
	while (!NRF_NVMC->READY) {}
	NRF_NVMC->CONFIG = mode;
	while (!NRF_NVMC->READY) {}
}

static void write_word(size_t offset, uint32_t word) {
	nvmc(NVMC_CONFIG_WEN_Wen);
	*(volatile uint32_t*)(STATE_PAGE + offset) = word;
	nvmc(NVMC_CONFIG_WEN_Ren);
}

static void mark(unsigned m) { write_word(offsetof(UpdateState, mark) + 4 * m, 0); }

static bool arm() {
	// Spoil the old contents first: a page cut short while it is erased could
	// otherwise still read as armed, but with its marks gone
	write_word(offsetof(UpdateState, armed), 0);
	write_word(offsetof(UpdateState, magic), 0);
	nvmc(NVMC_CONFIG_WEN_Een);
	NRF_NVMC->ERASEPAGE = STATE_PAGE;
	nvmc(NVMC_CONFIG_WEN_Ren);
	for (uint32_t i = 0; i < 4096; i += 4) if (*(const uint32_t*)(STATE_PAGE + i) != 0xFFFFFFFF) return false;

	struct { uint32_t magic; uint8_t new_sha[32], old_sha[32]; uint32_t check; } s;
	static_assert(sizeof(s) == offsetof(UpdateState, armed), "the same layout as UpdateState");
	s.magic = UPDATE_MAGIC;
	memcpy(s.new_sha, new_sha, 32);
	memcpy(s.old_sha, running.sha, 32);
	s.check = update_check((const UpdateState*)&s);
	for (size_t i = 0; i < sizeof(s); i += 4) write_word(i, ((const uint32_t*)&s)[i / 4]);
	if (memcmp((const void*)STATE_PAGE, &s, sizeof(s))) return false;
	write_word(offsetof(UpdateState, armed), UPDATE_ARMED);
	return update_open(&saved_state);
}

// ─── The stored image ───────────────────────────────────────
static microStore::File header_file;
static ImageHeader stored;

static int header_read(uint8_t* to, size_t max) { return header_file.read(to, max); }
static int header_write(const uint8_t* data, size_t len) {
	if (len == sizeof(stored)) memcpy(&stored, data, len);
	return 0;  // that is all that is wanted
}

static const char* check_stored() {
	memset(&stored, 0, sizeof(stored));
	header_file = storage_filesystem().open(update::image_path(), microStore::File::ModeRead);
	if (!header_file) return "the stored image cannot be opened";
	inflate_zlib(header_read, header_write);
	header_file.close();
	if (stored.magic != IMAGE_MAGIC) return "the stored image is not one for remote update";
	if (strncmp(stored.board, BOARD_NAME, sizeof(stored.board))) return "the stored image is for another board";
	if (stored.layout != IMAGE_LAYOUT) return "the stored image needs another boot part: update over Bluetooth or USB";
	if (!memcmp(stored.sha, running.sha, 32)) return "the stored image is the firmware that is running";
	return nullptr;
}

// ─── Steps ──────────────────────────────────────────────────
static bool on_trial() {
	return update_open(&saved_state) && update_marked(&saved_state, MARK_WRITTEN) && !update_marked(&saved_state, MARK_UNDO);
}

const char* start() {
	if (step != NOTHING) return nullptr;
	if (update_open(&saved_state)) return "an update is on trial: confirm it or revert first";
	if (!update::verified()) return "no complete and verified image is stored";
	if (const char* why = check_stored()) return why;
	if (running.magic != IMAGE_MAGIC || running.size > 0xEA000 - RRPTR_IMAGE_AT) return "the running firmware has no header";
	// The bootloader checks a CRC of the firmware if it has one stored. Its own
	// updates never store one.
	if (*(const uint32_t*)BOOTLOADER_SETTINGS != 1) return "the bootloader has an unexpected setting";
	if (!(NRF_POWER->USBREGSTATUS & POWER_USBREGSTATUS_VBUSDETECT_Msk)) {
		uint16_t mv = board.battery_mv();
		if (mv && mv < RRPTR_INSTALL_MIN_MV) return "the battery is too low";
	}
	microStore::FileSystem& fs = storage_filesystem();
	if (fs.exists(OLD_PATH)) fs.remove(OLD_PATH);
	if (fs.storageAvailable() < running.size + ROOM_SPARE) return "no room to save the running firmware";
	file = fs.open(OLD_PATH, microStore::File::ModeWrite, true);
	if (!file) return "the running firmware cannot be saved";
	memcpy(new_sha, stored.sha, 32);
	hash.reset();
	at = 0;
	failed = nullptr;
	step = COPYING;
	R_INFO("Install: saving the running firmware, %lu bytes", (unsigned long)running.size);
	return nullptr;
}

static void stop(const char* why) {
	if (file) file.close();
	step = NOTHING;
	failed = why;
	R_ERROR("Install: %s", why);
}

void loop() {
	if (step == NOTHING) return;
	// Through RAM, as the flash chip's DMA cannot read internal flash
	uint8_t data[PIECE];
	const uint8_t* source = (const uint8_t*)RRPTR_IMAGE_AT + at;
	size_t len = std::min((size_t)(running.size - at), sizeof(data));
	if (step == COPYING) {
		memcpy(data, source, len);
		// The header's own SHA-256 is left out of the sum
		for (size_t i = 0; i < len; ) {
			size_t n = len - i;
			if (at + i < IMAGE_SHA_AT) n = std::min(n, (size_t)(IMAGE_SHA_AT - at - i));
			else if (at + i < sizeof(ImageHeader)) { i = sizeof(ImageHeader) - at; continue; }
			hash.update(data + i, n);
			i += n;
		}
		if (file.write(data, len) != len) { stop("the running firmware could not be saved"); return; }
		at += len;
		if (at < running.size) return;
		file.close();
		uint8_t sha[32];
		hash.finalize(sha, sizeof(sha));
		if (memcmp(sha, running.sha, 32)) { stop("the running firmware does not match its header"); return; }
		file = storage_filesystem().open(OLD_PATH, microStore::File::ModeRead);
		if (!file || file.size() != running.size) { stop("the saved firmware cannot be opened"); return; }
		at = 0;
		step = CHECKING;
		return;
	}
	if ((size_t)file.read(data, len) != len || memcmp(data, source, len)) { stop("the saved firmware is not right"); return; }
	at += len;
	if (at < running.size) return;
	file.close();
	step = NOTHING;
	if (!arm()) { stop("the update's state could not be written"); return; }
	R_INFO("Install: firmware saved and checked, restarting to install");
	reboot::request();
}

bool busy() { return step != NOTHING; }

const char* confirm() {
	if (!on_trial()) return "no firmware is on trial";
	mark(MARK_CONFIRMED);
	if (update_open(&saved_state)) return "it could not be written down";
	R_INFO("Install: new firmware confirmed");
	update::cancel();
	storage_filesystem().remove(OLD_PATH);
	return nullptr;
}

const char* revert() {
	if (!on_trial()) return "no firmware is on trial";
	mark(MARK_UNDO);
	R_INFO("Install: going back to the old firmware");
	reboot::request();
	return nullptr;
}

void check_trial() {
	if (!on_trial() || millis() < TRIAL_MS) return;
	// At once, as what the usual way of restarting waits for may not be working
	mark(MARK_UNDO);
	board.reboot();
}

void ask_bootloader(uint8_t mode) {
	for (size_t i = 0; i < sizeof(saved_state.bootloader) / 4; i++) {
		if (saved_state.bootloader[i] != 0xFFFFFFFF) continue;
		write_word(offsetof(UpdateState, bootloader) + 4 * i, 0xFFFFFF00 | mode);
		return;
	}
}

void begin() {
	switch (state()) {
	case TRIAL:     R_INFO("Install: this firmware is on trial, waiting to be confirmed"); return;
	case CONFIRMED: break;
	case UNDONE:    R_INFO("Install: the last update was not confirmed, this is the old firmware"); break;
	case GAVE_UP:   R_INFO("Install: the last update was given up"); break;
	default:        break;
	}
	if (!update_open(&saved_state) && storage_filesystem().exists(OLD_PATH)) storage_filesystem().remove(OLD_PATH);
}

State state() {
	if (step != NOTHING) return SAVING;
	if (!update_armed(&saved_state)) return IDLE;
	if (update_marked(&saved_state, MARK_CONFIRMED)) return CONFIRMED;
	if (update_marked(&saved_state, MARK_UNDONE)) return UNDONE;
	if (update_marked(&saved_state, MARK_GAVE_UP)) return GAVE_UP;
	return on_trial() ? TRIAL : SAVING;
}

const uint8_t* running_sha() { return running.magic == IMAGE_MAGIC ? running.sha : nullptr; }

void print(Print out) {
	if (running.magic == IMAGE_MAGIC) {
		out("running %.31s, image %02x%02x%02x%02x", running.version, running.sha[0], running.sha[1], running.sha[2], running.sha[3]);
	} else out("running firmware without a header");
	switch (state()) {
	case SAVING:
		if (step == NOTHING) out("install: restarting");
		else out("install: %s the running firmware, %lu%%", step == COPYING ? "saving" : "checking the copy of", (unsigned long)(at * 100ULL / running.size));
		return;
	case TRIAL: {
		unsigned starts = 0;
		while (starts < TRIAL_STARTS && update_marked(&saved_state, MARK_START + starts)) starts++;
		out("install: on trial, start %u of %u, %lu min left", starts, (unsigned)TRIAL_STARTS,
			(unsigned long)((TRIAL_MS - std::min((uint32_t)millis(), TRIAL_MS)) / 60000));
		out("'update confirm' keeps this firmware, 'update revert' goes back");
		return;
	}
	case CONFIRMED: out("last install: confirmed"); break;
	case UNDONE:    out("last install: not confirmed, went back to the old firmware"); break;
	case GAVE_UP:   out("last install: given up, the firmware was left as it was"); break;
	default:        break;
	}
	if (failed) out("install stopped: %s", failed);
}

}

#else

namespace install {
	static const char* const NO = "this build cannot install, it has no boot part";
	void begin() {}
	void check_trial() {}
	void loop() {}
	bool busy() { return false; }
	const char* start() { return NO; }
	const char* confirm() { return NO; }
	const char* revert() { return NO; }
	void ask_bootloader(uint8_t) {}
	State state() { return NOT_AVAILABLE; }
	const uint8_t* running_sha() { return nullptr; }
	void print(Print) {}
}

#endif
