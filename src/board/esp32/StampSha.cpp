#if defined(RRPTR_MCU_ESP32)

// RNS 1.6 stamps on the ESP32's SHA engine (board/StampSearch.h). The engine
// hashes whole 64-byte blocks: the workblock's whole blocks are hashed once and
// the state saved, then each attempt writes that state back and hashes the
// final block or two (the rest of the workblock, the candidate and SHA-256's
// padding), all built here. Found with the crypto test (test crypto) at about
// 93,000 attempts a second at 80 MHz.

#include "board/StampSearch.h"

#include <string.h>

#include <sha/sha_dma.h>
#include <hal/sha_hal.h>
#include <SHA256.h>

static const size_t BLOCK_LEN = 64;

static uint8_t workblock_copy[stamp_search::WORKBLOCK_MAX];
static size_t workblock_copy_len = 0;
static bool ready = false;
static bool unusable = false;            // gave wrong digests: software from now on
static bool from_start = false;          // no whole blocks: each attempt starts afresh
static uint32_t state[8];                // after the whole blocks
static uint32_t final_blocks[2 * BLOCK_LEN / 4];
static size_t final_count = 1;           // 1 or 2 blocks
static size_t rest = 0;                  // workblock bytes after the whole blocks
static uint8_t candidate_len = 0;
static bool swap_words = false;          // the engine's digest words in the other byte order

// Within esp_sha_acquire_hardware() / esp_sha_release_hardware()
static void attempt(const uint8_t* candidate, uint8_t* out) {
	uint8_t* blocks = (uint8_t*)final_blocks;
	memcpy(blocks + rest, candidate, candidate_len);
	if (!from_start) sha_hal_write_digest(SHA2_256, state);
	for (size_t i = 0; i < final_count; i++) {
		sha_hal_hash_block(SHA2_256, final_blocks + i * BLOCK_LEN / 4, BLOCK_LEN / 4, from_start && i == 0);
		sha_hal_wait_idle();
	}
	uint32_t digest[8];
	sha_hal_read_digest(SHA2_256, digest);
	if (swap_words) {
		for (int i = 0; i < 8; i++) {
			uint32_t w = digest[i];
			out[i * 4] = w >> 24; out[i * 4 + 1] = w >> 16; out[i * 4 + 2] = w >> 8; out[i * 4 + 3] = w;
		}
	} else {
		memcpy(out, digest, 32);
	}
}

// Within esp_sha_acquire_hardware() / esp_sha_release_hardware()
static bool prepare(const uint8_t* workblock, size_t len, uint8_t size, const uint8_t* candidate) {
	if (ready && len == workblock_copy_len && size == candidate_len && !memcmp(workblock, workblock_copy, len)) return true;
	ready = false;
	memcpy(workblock_copy, workblock, len);
	workblock_copy_len = len;
	candidate_len = size;
	size_t whole = len / BLOCK_LEN * BLOCK_LEN;
	rest = len - whole;
	from_start = whole == 0;

	// The final block(s): rest, candidate, 0x80, zeros, then the length in bits
	size_t used = rest + size;
	final_count = used + 9 <= BLOCK_LEN ? 1 : 2;
	if (used + 9 > 2 * BLOCK_LEN) return false;
	uint8_t* blocks = (uint8_t*)final_blocks;
	memset(blocks, 0, sizeof(final_blocks));
	memcpy(blocks, workblock_copy + whole, rest);
	blocks[used] = 0x80;
	uint64_t bits = (uint64_t)(len + size) * 8;
	size_t end = final_count * BLOCK_LEN;
	for (int i = 0; i < 8; i++) blocks[end - 1 - i] = bits >> (8 * i);

	if (!from_start) {
		uint32_t block[BLOCK_LEN / 4];
		for (size_t off = 0; off < whole; off += BLOCK_LEN) {
			memcpy(block, workblock_copy + off, BLOCK_LEN);
			sha_hal_hash_block(SHA2_256, block, BLOCK_LEN / 4, off == 0);
			sha_hal_wait_idle();
		}
		sha_hal_read_digest(SHA2_256, state);
	}

	// Check against software, and find the engine's byte order, once
	uint8_t soft[32], hard[32];
	SHA256 check;
	check.update(workblock_copy, len);
	check.update(candidate, size);
	check.finalize(soft, sizeof(soft));
	attempt(candidate, hard);
	if (memcmp(soft, hard, 32)) {
		swap_words = !swap_words;
		attempt(candidate, hard);
		if (memcmp(soft, hard, 32)) {
			unusable = true;
			return false;
		}
	}
	ready = true;
	return true;
}

extern "C" uint32_t rrptr_stamp_search(const uint8_t* workblock, size_t workblock_len,
		uint8_t* candidate, uint8_t size, const uint8_t* limit, uint32_t count, bool* found) {
	*found = false;
	if (unusable || workblock_len > stamp_search::WORKBLOCK_MAX || size == 0 || size > stamp_search::CANDIDATE_MAX) return 0;
	esp_sha_acquire_hardware();
	if (!prepare(workblock, workblock_len, size, candidate)) {
		esp_sha_release_hardware();
		return 0;
	}
	uint32_t tried = 0;
	uint8_t digest[32];
	while (tried < count) {
		attempt(candidate, digest);
		tried++;
		// Big-endian comparison of the digest with the limit
		if (memcmp(digest, limit, 32) <= 0) {
			*found = true;
			break;
		}
		stamp_search::next(candidate, size);
	}
	esp_sha_release_hardware();
	return tried;
}

#endif
