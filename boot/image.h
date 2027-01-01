// What Rrptr and the boot part (boot/) agree on: the header in front of a
// firmware image, and the page that says how far an update has got.

#pragma once

#include <stdint.h>

// ─── Image header ───────────────────────────────────────────
// The first 256 bytes of Rrptr's area, filled in by scripts/boot_part.py. The
// interrupt table follows it.
#define IMAGE_MAGIC   0x49505252u   // "RRPI"
#define IMAGE_LAYOUT  1u            // changes if the boot part and Rrptr no longer fit together

typedef struct {
	uint32_t magic;
	uint32_t layout;
	uint32_t size;                  // of the whole image, this header included
	char     board[32];
	char     version[32];
	uint8_t  spare[148];            // 0xFF
	uint8_t  sha[32];               // SHA-256 of the whole image except this field
} ImageHeader;

#define IMAGE_SHA_AT  224u
typedef char image_header_is_256_bytes[sizeof(ImageHeader) == 256 ? 1 : -1];

// How long the hardware watchdog waits. The boot part starts it for an update,
// and Rrptr feeds it from then on: during its start-up that has to fit in.
#define HARDWARE_WATCHDOG_S 120u

// ─── Update state ───────────────────────────────────────────
// One page of internal flash. Each step only clears one more word, so a power
// cut can lose the last step but not the ones before. Rrptr erases the page
// when it arms an update, and never while one is under way.
#define UPDATE_MAGIC  0x55505252u   // "RRPU"
#define UPDATE_ARMED  0x4D524157u
#define TRIAL_STARTS  3
#define PAGES_MAX     200           // more than Rrptr's area has

enum UpdateMark {
	MARK_BEGUN,                     // the old firmware is being overwritten
	MARK_WRITTEN,                   // the new firmware is complete, its trial begins
	MARK_START,                     // one for each start of the trial
	MARK_CONFIRMED = MARK_START + TRIAL_STARTS,  // the new firmware stays (written by Rrptr)
	MARK_UNDO,                      // put the old firmware back (written by either)
	MARK_UNDONE,                    // the old firmware is back
	MARK_GAVE_UP,                   // left as it is, see install.c
	MARK_COUNT
};

typedef struct {
	uint32_t magic;
	uint8_t  new_sha[32], old_sha[32];   // from the headers
	uint32_t check;                      // update_check()
	uint32_t armed;                      // written last
	uint32_t mark[MARK_COUNT];           // 0xFFFFFFFF = not reached
	uint32_t touched[2][PAGES_MAX];      // the same, for each page before it is erased: for
	// Requests from Rrptr to start the bootloader in a mode: 0xFFFFFF and the value
	// for GPREGRET, and 0 once taken. Needed while the hardware watchdog runs, as
	// its reset clears GPREGRET.
	uint32_t bootloader[8];
	                                     // the new firmware and for the old one
} UpdateState;

static inline uint32_t update_check(const UpdateState* s) {
	const uint32_t* w = (const uint32_t*)s;
	uint32_t sum = 0x52A7F013u;
	for (unsigned i = 0; i < 17; i++) sum = ((sum << 5) | (sum >> 27)) ^ w[i];
	return sum;
}

static inline int update_armed(const UpdateState* s) {
	return s->magic == UPDATE_MAGIC && s->armed == UPDATE_ARMED && s->check == update_check(s);
}

static inline int update_marked(const UpdateState* s, unsigned mark) { return s->mark[mark] != 0xFFFFFFFFu; }

// Under way: the boot part has work to do, or the new firmware is on trial
static inline int update_open(const UpdateState* s) {
	return update_armed(s) && !update_marked(s, MARK_CONFIRMED) && !update_marked(s, MARK_UNDONE)
		&& !update_marked(s, MARK_GAVE_UP);
}
