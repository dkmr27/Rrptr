// Runs the installer on a PC, with the flash simulated, and cuts the power
// wherever it is told to. See run.py.
//
//   simulate cuts <first> <step>     power cut at every <step>th flash operation
//   simulate storm <seed> <runs>     many power cuts in a row, at random
//   simulate noise <seed> <runs>     an external flash that reads wrongly
//   simulate faults                  damaged files, dead flash, other firmware
//   simulate unpack <in> <out>       only unpacks a file
//   simulate real <seed> <runs>      as storm, but with few cuts, for large images

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "external_flash.h"
#include "hardware.h"
#include "image.h"
#include "install.h"
#include "lfs.h"

#define RRPTR_END 0xEA000u
#define FAIL(...) do { printf("FAILED line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); exit(1); } while (0)
#define CHECK(x) do { if (!(x)) FAIL("%s (op %ld, cut %ld, kind %d)", #x, ops, cut_at, cut_kind); } while (0)

// ─── Internal flash ─────────────────────────────────────────
static uint8_t flash[0x100000];
static uint8_t writes[0x100000 / 4];   // to each word since it was erased
static long ops, cut_at;                // cut_at 0 = never
static int cut_kind;                    // 0 before it, 1 after it, 2 and 3 part way, 4 reads as done but is weak
static jmp_buf power_cut;
static uint32_t stuck_page;             // does not erase
static uint32_t rnd = 1;
static uint32_t weak_page;              // cut short: may read right, but has to be written again

static uint32_t random32(void) { rnd ^= rnd << 13; rnd ^= rnd >> 17; rnd ^= rnd << 5; return rnd; }

const uint8_t* flash_at(uint32_t address) { return flash + address; }

static void allowed(uint32_t address, int erase) {
	if (address >= RRPTR_START && address < RRPTR_END) return;
	if (!erase && address >= STATE_PAGE + offsetof(UpdateState, mark) && address < STATE_PAGE + sizeof(UpdateState)) return;
	FAIL("%s at 0x%x", erase ? "erase" : "write", address);
}

static int cut_now(void) { return ++ops == cut_at; }

void flash_erase(uint32_t page) {
	CHECK(page % PAGE_SIZE == 0);
	allowed(page, 1);
	int cut = cut_now();
	if (!(cut && cut_kind == 0) && page != stuck_page) {
		for (uint32_t i = 0; i < PAGE_SIZE; i++) {
			if (cut && (cut_kind == 2 || cut_kind == 3)) flash[page + i] |= (uint8_t)(random32() >> 7 & (cut_kind == 2 ? 0xFF : random32() >> 9));
			else flash[page + i] = 0xFF;
		}
		memset(writes + page / 4, 0, PAGE_SIZE / 4);
		if (page == weak_page) weak_page = 0;
	}
	if (cut && cut_kind >= 2) weak_page = page;
	if (cut) longjmp(power_cut, 1);
}

void flash_write(uint32_t address, uint32_t word) {
	CHECK(address % 4 == 0);
	allowed(address, 0);
	int cut = cut_now();
	if (!(cut && cut_kind == 0)) {
		uint32_t now;
		memcpy(&now, flash + address, 4);
		if (cut && (cut_kind == 2 || cut_kind == 3)) word |= cut_kind == 2 ? random32() : random32() | random32();
		now &= word;
		memcpy(flash + address, &now, 4);
		if (cut && cut_kind >= 2 && address < RRPTR_END) weak_page = address / PAGE_SIZE * PAGE_SIZE;
		if (++writes[address / 4] > 2) FAIL("word 0x%x written %d times", address, writes[address / 4]);
	}
	if (cut) longjmp(power_cut, 1);
}

static int watchdog;
void watchdog_start(void) { watchdog = 1; }
void watchdog_feed(void) { CHECK(watchdog); }

// ─── External flash ─────────────────────────────────────────
static uint8_t external[EXTERNAL_SIZE], external_copy[EXTERNAL_SIZE];
static int external_dead;
static long dead_at;                    // flash operation at which it dies
static uint32_t noise;                  // 1 read in this many has a wrong bit

int external_begin(void) { return !(external_dead || (dead_at && ops >= dead_at)); }
int external_read(uint32_t address, uint8_t* to, uint32_t len) {
	CHECK(address + len <= EXTERNAL_SIZE);
	memcpy(to, external + address, len);
	if (!external_begin()) memset(to, 0xFF, len);
	else if (noise && random32() % noise == 0) to[random32() % len] ^= (uint8_t)(1u << random32() % 8);
	return 1;                           // as the chip: it cannot tell
}

static int sim_read(const struct lfs_config* c, lfs_block_t b, lfs_off_t o, void* to, lfs_size_t n) {
	(void)c; memcpy(to, external + b * 4096 + o, n); return 0;
}
static int sim_prog(const struct lfs_config* c, lfs_block_t b, lfs_off_t o, const void* from, lfs_size_t n) {
	(void)c; memcpy(external + b * 4096 + o, from, n); return 0;
}
static int sim_erase(const struct lfs_config* c, lfs_block_t b) { (void)c; memset(external + b * 4096, 0xFF, 4096); return 0; }
static int sim_sync(const struct lfs_config* c) { (void)c; return 0; }

typedef struct { uint8_t* data; uint32_t len; } Blob;
static Blob load(const char* name) {
	Blob b;
	FILE* f = fopen(name, "rb");
	if (!f) FAIL("no %s", name);
	fseek(f, 0, SEEK_END);
	b.len = (uint32_t)ftell(f);
	rewind(f);
	b.data = malloc(b.len + 1);
	if (fread(b.data, 1, b.len, f) != b.len) FAIL("reading %s", name);
	fclose(f);
	return b;
}

static void store(Blob packed, Blob old) {
	struct lfs_config c;
	lfs_t fs;
	lfs_file_t file;
	memset(&c, 0, sizeof(c));
	c.read = sim_read; c.prog = sim_prog; c.erase = sim_erase; c.sync = sim_sync;
	c.read_size = c.prog_size = 256; c.block_size = 4096; c.block_count = EXTERNAL_SIZE / 4096; c.lookahead = 128;
	memset(external, 0xFF, sizeof(external));
	CHECK(!lfs_format(&fs, &c) && !lfs_mount(&fs, &c));
	CHECK(!lfs_mkdir(&fs, "/path_store"));
	// Some other files around and between, as on a node
	for (int i = 0; i < 12; i++) {
		char name[32];
		uint8_t junk[5000];
		sprintf(name, i % 2 ? "/path_store/seg%d.dat" : "/file%d", i);
		memset(junk, i, sizeof(junk));
		CHECK(!lfs_file_open(&fs, &file, name, LFS_O_WRONLY | LFS_O_CREAT) && lfs_file_write(&fs, &file, junk, sizeof(junk)) == sizeof(junk) && !lfs_file_close(&fs, &file));
	}
	// The new image is added to in blocks, as Rrptr does
	for (uint32_t at = 0; at < packed.len; at += 6912) {
		uint32_t n = packed.len - at < 6912 ? packed.len - at : 6912;
		CHECK(!lfs_file_open(&fs, &file, "/update.bin", LFS_O_WRONLY | LFS_O_CREAT | LFS_O_APPEND) && lfs_file_write(&fs, &file, packed.data + at, n) == (lfs_ssize_t)n && !lfs_file_close(&fs, &file));
	}
	CHECK(!lfs_file_open(&fs, &file, "/old.bin", LFS_O_WRONLY | LFS_O_CREAT) && lfs_file_write(&fs, &file, old.data, old.len) == (lfs_ssize_t)old.len && !lfs_file_close(&fs, &file));
	lfs_unmount(&fs);
	memcpy(external_copy, external, sizeof(external));
}

// Flips a bit in the stored copy of a file, found by its contents
static void damage(Blob b) {
	uint32_t at = b.len / 2 & ~15u;
	for (uint32_t i = 0; i + 16 <= EXTERNAL_SIZE; i++) {
		if (!memcmp(external + i, b.data + at, 16)) { external[i + 3] ^= 4; return; }
	}
	FAIL("nothing to damage");
}

// ─── The node ───────────────────────────────────────────────
static Blob new_image, old_image, other_image, packed;
static const UpdateState* state(void) { return (const UpdateState*)(flash + STATE_PAGE); }
static int holds(Blob b) { return !memcmp(flash + RRPTR_START, b.data, b.len); }
static int marked(unsigned m) { return update_marked(state(), m); }

static void put_firmware(Blob b) {
	memset(flash + RRPTR_START, 0xFF, RRPTR_END - RRPTR_START);
	memcpy(flash + RRPTR_START, b.data, b.len);
}

static void arm_with(Blob to, Blob from) {
	UpdateState s;
	memset(&s, 0xFF, sizeof(s));
	s.magic = UPDATE_MAGIC;
	memcpy(s.new_sha, to.data + IMAGE_SHA_AT, 32);
	memcpy(s.old_sha, from.data + IMAGE_SHA_AT, 32);
	s.check = update_check(&s);
	s.armed = UPDATE_ARMED;
	memset(flash + STATE_PAGE, 0xFF, PAGE_SIZE);
	memcpy(flash + STATE_PAGE, &s, sizeof(s));
}

static void fresh(void) {
	memcpy(external, external_copy, sizeof(external));
	external_dead = 0;
	dead_at = 0;
	noise = 0;
	stuck_page = weak_page = 0;
	cut_at = ops = 0;
	memset(writes, 0, sizeof(writes));
	put_firmware(old_image);
	arm_with(new_image, old_image);
}

// One start. Returns -1 if the power was cut, or what the installer said.
static int start(void) {
	watchdog = 0;
	if (setjmp(power_cut)) return -1;
	enum Next next = install_run();
	if (next == START_RRPTR && !holds(other_image)) CHECK(weak_page == 0);
	if (next == START_RRPTR) CHECK(holds(new_image) || holds(old_image) || holds(other_image));
	return next;
}

// Starts until the installer is done; the cut, if any, happens once
static int settle(void) {
	for (int i = 0; i < 3; i++) {
		int next = start();
		if (next >= 0) return next;
	}
	FAIL("still not settled");
}

static void fail_trial(void) {          // the new firmware restarts unconfirmed
	while (!marked(MARK_START + TRIAL_STARTS - 1)) CHECK(start() == START_RRPTR);
}

// ─── Runs ───────────────────────────────────────────────────
static void cuts(long first, long step) {
	fresh();
	CHECK(settle() == START_RRPTR && holds(new_image));
	long install_ops = ops;
	fail_trial();
	ops = 0;
	CHECK(settle() == START_RRPTR && holds(old_image) && marked(MARK_UNDONE));
	long undo_ops = ops, runs = 0;

	for (long k = first; k <= install_ops; k += step) {
		for (cut_kind = 0; cut_kind < 5; cut_kind++, runs++) {
			fresh();
			cut_at = k;
			CHECK(settle() == START_RRPTR);
			// A cut on the last mark can use up the first start
			CHECK(holds(new_image) && marked(MARK_WRITTEN) && marked(MARK_START) && !marked(MARK_UNDO) && !marked(MARK_GAVE_UP));
			CHECK(!marked(MARK_START + 2));
		}
	}
	for (long k = first; k <= undo_ops; k += step) {
		for (cut_kind = 0; cut_kind < 5; cut_kind++, runs++) {
			fresh();
			CHECK(settle() == START_RRPTR);
			fail_trial();
			ops = 0;
			cut_at = k;
			CHECK(settle() == START_RRPTR && holds(old_image) && marked(MARK_UNDONE) && !marked(MARK_GAVE_UP));
			ops = cut_at = 0;
			CHECK(start() == START_RRPTR && ops == 0);      // and stays so
		}
	}
	printf("%ld power cuts (%ld install and %ld undo operations)\n", runs, install_ops, undo_ops);
}

static void storm(uint32_t seed, long runs, uint32_t spacing, uint32_t noisy) {
	long total = 0, given_up = 0;
	rnd = seed * 2654435761u | 1;
	for (long r = 0; r < runs; r++) {
		fresh();
		noise = noisy;
		int confirm = random32() % 2, next = -1;
		for (int turn = 0; update_open(state()); turn++) {
			if (turn > 4000) FAIL("no end to it");
			ops = 0;
			cut_kind = (int)(random32() % 5);
			cut_at = 1 + random32() % spacing;
			next = start();
			if (next < 0) { total++; continue; }
			CHECK(next == START_RRPTR || noisy);
			if (next == START_RRPTR && marked(MARK_WRITTEN) && !marked(MARK_UNDO) && confirm && update_open(state())) {
				CHECK(holds(new_image));
				cut_at = 0;
				flash_write(STATE_PAGE + offsetof(UpdateState, mark) + 4 * MARK_CONFIRMED, 0);
			}
		}
		noise = 0;
		cut_at = 0;
		CHECK(start() == START_RRPTR);
		if (marked(MARK_GAVE_UP)) { given_up++; CHECK(noisy); }
		else if (marked(MARK_CONFIRMED)) CHECK(holds(new_image));
		else CHECK(marked(MARK_UNDONE) && holds(old_image));
	}
	printf("%ld updates, %ld power cuts, %ld given up\n", runs, total, given_up);
}

// Wrong bits in up to half of all reads, and the filesystem itself scribbled on.
// Any outcome will do that ends, and starts only a whole firmware.
static void noisy(long seed, long runs) {
	static long ends[2];
	rnd = (uint32_t)seed * 2654435761u | 1;
	for (long r = 0; r < runs; r++) {
		fresh();
		if (r % 2) noise = 2u << random32() % 8;
		else for (int i = 0; i < 40; i++) external[random32() % 0x8000] = (uint8_t)random32();
		if (r % 4 >= 2) {               // part way through: nothing whole in place
			uint32_t keep = noise;
			static uint8_t now[EXTERNAL_SIZE];
			memcpy(now, external, sizeof(now));
			memcpy(external, external_copy, sizeof(external));
			noise = 0;
			cut_at = 1 + random32() % 5000;
			CHECK(start() < 0);
			memcpy(external, now, sizeof(now));
			noise = keep;
		}
		int next = settle();
		ends[next]++;
		CHECK(next == BLUETOOTH_UPDATE || holds(new_image) || holds(old_image));
	}
	printf("%ld started a whole firmware, %ld asked for Bluetooth\n", ends[START_RRPTR], ends[BLUETOOTH_UPDATE]);
}

static void faults(void) {
	int n = 0;
	#define CASE(text) do { fresh(); n++; printf("  %s\n", text); } while (0)

	CASE("confirmed: nothing more is done, and a second update works");
	CHECK(settle() == START_RRPTR);
	flash_write(STATE_PAGE + offsetof(UpdateState, mark) + 4 * MARK_CONFIRMED, 0);
	ops = 0;
	for (int i = 0; i < 5; i++) CHECK(start() == START_RRPTR && ops == 0 && !watchdog && holds(new_image));

	CASE("damaged new image: refused with nothing erased");
	damage(packed);
	CHECK(settle() == START_RRPTR && ops == 1 && holds(old_image) && marked(MARK_GAVE_UP));

	CASE("damaged copy of the old firmware: refused with nothing erased");
	damage(old_image);
	CHECK(settle() == START_RRPTR && ops == 1 && holds(old_image) && marked(MARK_GAVE_UP));

	CASE("external flash dead from the start: refused with nothing erased");
	external_dead = 1;
	CHECK(settle() == START_RRPTR && ops == 1 && holds(old_image) && marked(MARK_GAVE_UP));

	CASE("not the image that was armed: refused with nothing erased");
	arm_with(other_image, old_image);
	CHECK(settle() == START_RRPTR && ops == 1 && holds(old_image) && marked(MARK_GAVE_UP));

	CASE("no update armed, blank and old data in the page: does nothing");
	memset(flash + STATE_PAGE, 0xFF, PAGE_SIZE);
	CHECK(start() == START_RRPTR && ops == 0 && !watchdog);
	for (int i = 0; i < 1000; i++) {
		for (uint32_t j = 0; j < sizeof(UpdateState); j++) flash[STATE_PAGE + j] = (uint8_t)random32();
		CHECK(start() == START_RRPTR && ops == 0 && !watchdog);
	}
	arm_with(new_image, old_image);
	memset(flash + STATE_PAGE + offsetof(UpdateState, armed), 0xFF, 4);
	CHECK(start() == START_RRPTR && ops == 0);

	CASE("power cut while writing, then the new image is damaged: old firmware back");
	cut_at = 5000;
	CHECK(start() < 0);
	damage(packed);
	CHECK(settle() == START_RRPTR && holds(old_image) && marked(MARK_UNDONE));

	CASE("power cut while writing, then the old copy is damaged: new firmware goes in");
	cut_at = 5000;
	CHECK(start() < 0);
	damage(old_image);
	CHECK(settle() == START_RRPTR && holds(new_image) && marked(MARK_WRITTEN));

	CASE("trial failed, but the old copy is damaged: the new firmware is kept");
	CHECK(settle() == START_RRPTR);
	fail_trial();
	damage(old_image);
	CHECK(settle() == START_RRPTR && holds(new_image) && marked(MARK_GAVE_UP));

	CASE("old firmware back in place, power cut before it was marked, copy damaged");
	CHECK(settle() == START_RRPTR);
	fail_trial();
	flash_write(STATE_PAGE + offsetof(UpdateState, mark) + 4 * MARK_UNDO, 0);
	put_firmware(old_image);
	damage(old_image);
	CHECK(settle() == START_RRPTR && holds(old_image) && marked(MARK_UNDONE));

	CASE("external flash dies at any point while writing: Bluetooth, and carries on once it is back");
	for (long k = 3; k < 9000; k += 97) {
		fresh();
		dead_at = k;
		int next = settle();
		if (next == START_RRPTR) { CHECK(holds(new_image) || holds(old_image)); continue; }
		CHECK(next == BLUETOOTH_UPDATE && start() == BLUETOOTH_UPDATE);
		dead_at = 0;
		CHECK(settle() == START_RRPTR && holds(old_image) && marked(MARK_UNDONE));
	}

	CASE("a page of internal flash that will not erase: never starts a broken firmware");
	stuck_page = RRPTR_START + 3 * PAGE_SIZE;
	{
		int next = settle();
		CHECK(next == BLUETOOTH_UPDATE || holds(new_image) || holds(old_image));
	}

	CASE("other firmware put in over USB at any stage: left alone");
	for (int stage = 0; stage < 4; stage++) {
		fresh();
		if (stage == 1) { cut_at = 5000; CHECK(start() < 0); }
		if (stage >= 2) CHECK(settle() == START_RRPTR);
		if (stage == 3) { fail_trial(); cut_at = ops + 5000; CHECK(start() < 0); }
		cut_at = 0;
		put_firmware(other_image);
		CHECK(start() == START_RRPTR && holds(other_image) && marked(MARK_GAVE_UP));
		CHECK(start() == START_RRPTR && holds(other_image));
	}

	CASE("old firmware put back over USB during the trial: left alone");
	CHECK(settle() == START_RRPTR);
	put_firmware(old_image);
	CHECK(start() == START_RRPTR && holds(old_image) && marked(MARK_GAVE_UP));

	CASE("firmware damaged during the trial: old firmware back");
	CHECK(settle() == START_RRPTR);
	flash[RRPTR_START + 9000] ^= 1;
	CHECK(settle() == START_RRPTR && holds(old_image) && marked(MARK_UNDONE));

	// Images that are whole but not for this node: the header alone must stop them
	static const char* const BAD[] = { "bad_board", "bad_layout", "bad_size", "bad_length" };
	for (int i = 0; i < 4; i++) {
		char name[40];
		sprintf(name, "%s.bin", BAD[i]);
		Blob bad = load(name);
		sprintf(name, "%s.z", BAD[i]);
		Blob bad_packed = load(name);
		store(bad_packed, old_image);
		CASE(BAD[i]);
		arm_with(bad, old_image);
		CHECK(settle() == START_RRPTR && ops == 1 && holds(old_image) && marked(MARK_GAVE_UP));
	}
	printf("%d kinds of fault\n", n);
}

// ─── Unpacking alone ────────────────────────────────────────
static Blob in;
static uint32_t in_at;
static FILE* out;
static int unpack_read(uint8_t* to, size_t max) {
	size_t n = in.len - in_at < max ? in.len - in_at : max;
	if (n > 1) n = 1 + random32() % n;
	memcpy(to, in.data + in_at, n);
	in_at += (uint32_t)n;
	return (int)n;
}
static uint32_t out_len;
static int unpack_write(const uint8_t* data, size_t len) {
	out_len += (uint32_t)len;
	return out_len < 8000000 && (!out || fwrite(data, 1, len, out) == len);
}

int main(int argc, char** argv) {
	const char* mode = argc > 1 ? argv[1] : "";
	long a = argc > 2 ? atol(argv[2]) : 0, b = argc > 3 ? atol(argv[3]) : 0;
	if (!strcmp(mode, "unpack")) {
		in = load(argv[2]);
		out = fopen(argv[3], "wb");
		int good = inflate_zlib(unpack_read, unpack_write);
		fclose(out);
		return !good;
	}
	if (!strcmp(mode, "fuzz")) {        // <file> <runs>: damaged streams must never do harm
		in = load(argv[2]);
		long unpacked = 0;
		for (long i = 0; i < b; i++) {
			uint32_t at = random32() % (i % 2 ? in.len : 200), was = in.data[at];
			in.data[at] ^= (uint8_t)(1 + random32() % 255);
			in_at = out_len = 0;
			unpacked += inflate_zlib(unpack_read, unpack_write);
			in.data[at] = (uint8_t)was;
		}
		printf("%ld damaged streams, %ld unpacked to something\n", b, unpacked);
		return 0;
	}
	new_image = load("new.bin");
	old_image = load("old.bin");
	other_image = load("other.bin");
	packed = load("new.z");
	memset(flash, 0xEE, sizeof(flash));
	store(packed, old_image);
	if (!strcmp(mode, "cuts")) cuts(a, b);
	else if (!strcmp(mode, "storm")) { storm((uint32_t)a, b, 4000, 0); storm((uint32_t)a + 7, b / 2, 30000, 600); }
	else if (!strcmp(mode, "real")) storm((uint32_t)a, b, 150000, 0);
	else if (!strcmp(mode, "faults")) faults();
	else if (!strcmp(mode, "noise")) noisy(a, b);
	else FAIL("mode?");
	for (uint32_t i = 0; i < RRPTR_START; i++) CHECK(flash[i] == 0xEE);
	return 0;
}
