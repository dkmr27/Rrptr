// The installer: puts a new firmware in place, and the old one back if the new
// one is not confirmed.
//
// It is written to be cut short anywhere. What has been done is never assumed,
// it is looked up at every start: the marks in the state page say how far it
// got, and the SHA-256 in an image's header says whether that image is whole.
//
// Two rules:
// - Nothing is erased before the file to be written has been read right through
//   and found good.
// - Rrptr is only started when the image in place is whole.
//
// A whole image that is neither the new nor the old one came over USB or
// Bluetooth, so it is left alone and the update is dropped.

#include "install.h"

#include <string.h>

#include "hardware.h"
#include "image.h"

#ifndef RRPTR_START
	#error "RRPTR_START comes from scripts/boot_part.py"
#endif
#define RRPTR_END  0xEA000u
#define IMAGE_MAX  (RRPTR_END - RRPTR_START)
#define TRIES      3
typedef char pages_fit[IMAGE_MAX <= PAGES_MAX * PAGE_SIZE ? 1 : -1];

static struct {
	// The image being looked at, from the file or from flash
	ImageHeader header;
	Sha256      sha;
	uint32_t    at;
	// The page being put together from the file
	uint8_t  page[PAGE_SIZE];
	unsigned page_number;
	int      writing;               // 0 = only checking the file
	unsigned set;                   // of the touched pages: 0 new, 1 old
	int      last_touched;          // page number, -1 = none
} g;

static const UpdateState* state(void) { return (const UpdateState*)flash_at(STATE_PAGE); }

static void mark(unsigned m) {
	flash_write(STATE_PAGE + (uint32_t)offsetof(UpdateState, mark) + 4 * m, 0);
}

static int marked(unsigned m) {
	uint32_t word = state()->mark[m];
	if (word == 0xFFFFFFFFu) return 0;
	if (word != 0) mark(m);         // cut short while it was written: finish it
	return 1;
}

// ─── Looking at an image ────────────────────────────────────
static void image_begin(void) {
	g.at = 0;
	sha256_begin(&g.sha);
}

static int header_good(void) {
	return g.header.magic == IMAGE_MAGIC && g.header.layout == IMAGE_LAYOUT
		&& g.header.size > sizeof(ImageHeader) && g.header.size <= IMAGE_MAX
		&& !strncmp(g.header.board, BOOT_BOARD, sizeof(g.header.board));
}

// Takes the image a piece at a time; returns 0 once it cannot be a good one
static int image_add(const uint8_t* data, size_t len) {
	while (len) {
		size_t take = len;
		if (g.at < sizeof(ImageHeader)) {
			size_t end = g.at < IMAGE_SHA_AT ? IMAGE_SHA_AT : sizeof(ImageHeader);
			if (take > end - g.at) take = end - g.at;
			memcpy((uint8_t*)&g.header + g.at, data, take);
			if (g.at < IMAGE_SHA_AT) sha256_add(&g.sha, data, take);
			g.at += (uint32_t)take;
			if (g.at == sizeof(ImageHeader) && !header_good()) return 0;
		} else {
			if (take > g.header.size - g.at) return 0;
			sha256_add(&g.sha, data, take);
			g.at += (uint32_t)take;
		}
		data += take;
		len -= take;
	}
	return 1;
}

static int image_whole(void) {
	uint8_t sha[32];
	if (g.at < sizeof(ImageHeader) || g.at != g.header.size) return 0;
	sha256_end(&g.sha, sha);
	return !memcmp(sha, g.header.sha, sizeof(sha));
}

enum InPlace { NOT_WHOLE, NEW_ONE, OLD_ONE, ANOTHER };

static enum InPlace in_place(void) {
	image_begin();
	if (!image_add(flash_at(RRPTR_START), sizeof(ImageHeader))) return NOT_WHOLE;
	while (g.at < g.header.size) {
		uint32_t take = g.header.size - g.at;
		if (take > PAGE_SIZE) take = PAGE_SIZE;
		if (!image_add(flash_at(RRPTR_START + g.at), take)) return NOT_WHOLE;
		watchdog_feed();
	}
	if (!image_whole()) return NOT_WHOLE;
	if (!memcmp(g.header.sha, state()->new_sha, 32)) return NEW_ONE;
	if (!memcmp(g.header.sha, state()->old_sha, 32)) return OLD_ONE;
	return ANOTHER;
}

// ─── Writing one ────────────────────────────────────────────
static int blank(uint32_t address) {
	const uint32_t* word = (const uint32_t*)flash_at(address);
	for (uint32_t i = 0; i < PAGE_SIZE / 4; i++) if (word[i] != 0xFFFFFFFFu) return 0;
	return 1;
}

static int write_page(void) {
	const uint32_t* touched = &state()->touched[g.set][g.page_number];
	uint32_t address = RRPTR_START + g.page_number * PAGE_SIZE;
	if (*touched == 0xFFFFFFFFu) flash_write(STATE_PAGE + (uint32_t)((const uint8_t*)touched - (const uint8_t*)state()), 0);
	for (int i = 0; i < TRIES; i++) {
		flash_erase(address);
		if (!blank(address)) continue;
		for (uint32_t at = 0; at < PAGE_SIZE; at += 4) {
			uint32_t word;
			memcpy(&word, g.page + at, 4);
			if (word != 0xFFFFFFFFu) flash_write(address + at, word);
		}
		if (!memcmp(flash_at(address), g.page, PAGE_SIZE)) return 1;
	}
	return 0;
}

// A page that is right already is skipped. That is how it carries on after a
// power cut. The last page touched is the exception: it may read right but have
// been cut short, and a weakly written page can change later, so it is always
// written again.
static int finish_page(void) {
	uint32_t address = RRPTR_START + g.page_number * PAGE_SIZE;
	if (((int)g.page_number == g.last_touched || memcmp(flash_at(address), g.page, PAGE_SIZE)) && !write_page()) return 0;
	g.page_number++;
	return 1;
}

static void find_last_touched(void) {
	g.last_touched = -1;
	for (int i = 0; i < PAGES_MAX; i++) if (state()->touched[g.set][i] != 0xFFFFFFFFu) g.last_touched = i;
}

static int take_output(const uint8_t* data, size_t len) {
	watchdog_feed();
	uint32_t at = g.at;
	if (!image_add(data, len)) return 0;
	if (!g.writing) return 1;
	while (len) {
		uint32_t in_page = at % PAGE_SIZE;
		size_t take = PAGE_SIZE - in_page < len ? PAGE_SIZE - in_page : len;
		memcpy(g.page + in_page, data, take);
		at += (uint32_t)take;
		data += take;
		len -= take;
		if (at % PAGE_SIZE == 0 && !finish_page()) return 0;
	}
	return 1;
}

static int copy_file(void) {
	uint8_t data[256];
	int got;
	while ((got = file_read(data, sizeof(data))) > 0) if (!take_output(data, (size_t)got)) return 0;
	return got == 0;
}

// Reads a file right through. Returns 1 if it holds the image it should.
static int read_file(enum File file, int writing) {
	g.writing = writing;
	g.page_number = 0;
	image_begin();
	if (!file_open(file)) return 0;
	int good = file == FILE_NEW ? inflate_zlib(file_read, take_output) : copy_file();
	file_close();
	if (!good || !image_whole()) return 0;
	return !memcmp(g.header.sha, file == FILE_NEW ? state()->new_sha : state()->old_sha, 32);
}

static int check_file(enum File file) {
	for (int i = 0; i < TRIES; i++) if (read_file(file, 0)) return 1;
	return 0;
}

static int write_file(enum File file) {
	g.set = file == FILE_NEW ? 0 : 1;
	for (int i = 0; i < TRIES; i++) {
		find_last_touched();
		if (!read_file(file, 1)) continue;
		uint32_t used = g.at % PAGE_SIZE;
		if (used) {
			memset(g.page + used, 0xFF, PAGE_SIZE - used);
			if (!finish_page()) continue;
		}
		if (in_place() == (file == FILE_NEW ? NEW_ONE : OLD_ONE)) return 1;
	}
	return 0;
}

// ─── What to do ─────────────────────────────────────────────
static enum Next give_up(void) {
	mark(MARK_GAVE_UP);
	return START_RRPTR;
}

static enum Next undo(enum InPlace now) {
	if (now == ANOTHER) return give_up();
	if (check_file(FILE_OLD) && write_file(FILE_OLD)) {
		mark(MARK_UNDONE);
		return START_RRPTR;
	}
	// The saved copy is no use. It may have been written back already, though.
	now = in_place();
	if (now == OLD_ONE) {
		mark(MARK_UNDONE);
		return START_RRPTR;
	}
	// Or keep the new firmware: it may be poor, but it is all there is
	if (now == NEW_ONE || (check_file(FILE_NEW) && write_file(FILE_NEW))) return give_up();
	return BLUETOOTH_UPDATE;        // not marked, so the next start tries again
}

enum Next install_run(void) {
	if (!update_armed(state()) || marked(MARK_CONFIRMED) || marked(MARK_UNDONE) || marked(MARK_GAVE_UP)) return START_RRPTR;

	watchdog_start();
	enum InPlace now = in_place();
	if (marked(MARK_UNDO)) return undo(now);

	if (!marked(MARK_WRITTEN)) {
		if (now == ANOTHER) return give_up();
		if (!marked(MARK_BEGUN) && now != NOT_WHOLE) {
			// The rehearsal. Nothing has been touched yet, so any doubt ends it.
			if (now != OLD_ONE || !check_file(FILE_NEW) || !check_file(FILE_OLD)) return give_up();
			mark(MARK_BEGUN);
		}
		if (!check_file(FILE_NEW) || !write_file(FILE_NEW)) {
			mark(MARK_UNDO);
			return undo(in_place());
		}
		mark(MARK_WRITTEN);
	} else if (now == NOT_WHOLE) {
		mark(MARK_UNDO);
		return undo(now);
	} else if (now != NEW_ONE) {
		return give_up();
	}

	for (unsigned i = 0; i < TRIAL_STARTS; i++) {
		if (!marked(MARK_START + i)) {
			mark(MARK_START + i);
			return START_RRPTR;
		}
	}
	mark(MARK_UNDO);
	return undo(NEW_ONE);
}
