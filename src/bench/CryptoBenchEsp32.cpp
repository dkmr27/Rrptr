#include "bench/CryptoBench.h"

#if defined(RRPTR_CRYPTO_TEST) && defined(RRPTR_MCU_ESP32)

#include <Arduino.h>
#include <string.h>
#include <vector>

#include <mbedtls/sha256.h>
#include <sha/sha_dma.h>
#include <hal/sha_hal.h>
#include <sodium.h>

#include <SHA256.h>
#include <Curve25519.h>
#include <Ed25519.h>

#include <microReticulum/Bytes.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Cryptography/HKDF.h>
#include <microReticulum/Cryptography/Random.h>
#include <microReticulum/Cryptography/Ed25519.h>

#include "board/Board.h"

using RNS::Bytes;

namespace bench {

// The discovery stamp's work, as in src/discovery/Discovery.cpp: a workblock of
// WORKBLOCK_ROUNDS x 256 bytes derived from the material, then a 32-byte stamp
static const uint8_t WORKBLOCK_ROUNDS = 20;
static const size_t  WORKBLOCK_ROUND_LEN = 256;
static const size_t  WORKBLOCK_LEN = WORKBLOCK_ROUNDS * WORKBLOCK_ROUND_LEN;
static const size_t  STAMP_LEN = 32;
static const size_t  HASH_LEN = 32;
static const size_t  BLOCK_LEN = 64;

static const uint32_t RATE_ATTEMPTS = 20000;
static const uint32_t SEARCH_MAX_ATTEMPTS = 1UL << 26;
static const int X25519_RUNS = 50;
static const int ED25519_RUNS = 20;

// ─── The SHA engine, directly ───────────────────────────────
// The state after the workblock is saved, then each attempt writes it back and
// hashes one block: the stamp and SHA-256's padding for the whole message.
// Blocks and states are word aligned, as the engine is loaded a word at a time.
static uint32_t hw_state[8];
static uint32_t hw_block[BLOCK_LEN / 4];
static uint32_t hw_digest[8];
static bool hw_swap = false;     // the engine's digest words in the other byte order

static void hw_prepare_last_block() {
	uint8_t* b = (uint8_t*)hw_block;
	memset(b, 0, BLOCK_LEN);
	b[STAMP_LEN] = 0x80;
	uint64_t bits = (uint64_t)(WORKBLOCK_LEN + STAMP_LEN) * 8;
	for (int i = 0; i < 8; i++) b[BLOCK_LEN - 1 - i] = bits >> (8 * i);
}

// Within esp_sha_acquire_hardware() / esp_sha_release_hardware()
static void hw_attempt(const uint8_t* stamp, uint8_t* out) {
	sha_hal_write_digest(SHA2_256, hw_state);
	memcpy(hw_block, stamp, STAMP_LEN);
	sha_hal_hash_block(SHA2_256, hw_block, BLOCK_LEN / 4, false);
	sha_hal_wait_idle();
	sha_hal_read_digest(SHA2_256, hw_digest);
	if (hw_swap) {
		for (int i = 0; i < 8; i++) {
			uint32_t w = hw_digest[i];
			out[i * 4] = w >> 24; out[i * 4 + 1] = w >> 16; out[i * 4 + 2] = w >> 8; out[i * 4 + 3] = w;
		}
	} else {
		memcpy(out, hw_digest, HASH_LEN);
	}
}

// ─── Software and mbedTLS ───────────────────────────────────
static void sw_digest(const SHA256& workblock, const uint8_t* stamp, uint8_t* out) {
	SHA256 attempt(workblock);
	attempt.update(stamp, STAMP_LEN);
	attempt.finalize(out, HASH_LEN);
}

static void mb_digest(const mbedtls_sha256_context& workblock, const uint8_t* stamp, uint8_t* out) {
	mbedtls_sha256_context attempt;
	mbedtls_sha256_init(&attempt);
	mbedtls_sha256_clone(&attempt, &workblock);
	mbedtls_sha256_update_ret(&attempt, stamp, STAMP_LEN);
	mbedtls_sha256_finish_ret(&attempt, out);
	mbedtls_sha256_free(&attempt);
}

static int leading_zeros(const uint8_t* digest) {
	int n = 0;
	for (size_t i = 0; i < HASH_LEN; i++) {
		if (digest[i] == 0) { n += 8; continue; }
		uint8_t b = digest[i];
		while (!(b & 0x80)) { n++; b <<= 1; }
		break;
	}
	return n;
}

static void next_stamp(uint8_t* stamp) {
	uint32_t counter;
	memcpy(&counter, stamp, sizeof(counter));
	counter++;
	memcpy(stamp, &counter, sizeof(counter));
}

static unsigned long per_second(uint32_t count, uint32_t ms) {
	return ms ? (unsigned long)((uint64_t)count * 1000 / ms) : 0;
}

static void ms_each(Print print, const char* label, uint32_t us, int runs) {
	uint32_t each = us / runs;
	print("  %-22s %lu.%02lu ms each", label, (unsigned long)(each / 1000), (unsigned long)(each % 1000 / 10));
}

// ─── Stamps ─────────────────────────────────────────────────
static bool stamps(int value, Print print) {
	// The workblock, fed to all three. mbedTLS takes the SHA engine on each call
	// and stops its clock when it lets go, so it never runs while the direct
	// use holds the engine.
	Bytes material = RNS::Cryptography::random(HASH_LEN);
	std::vector<Bytes> blocks;
	SHA256 sw_workblock;
	mbedtls_sha256_context mb_workblock;
	mbedtls_sha256_init(&mb_workblock);
	mbedtls_sha256_starts_ret(&mb_workblock, 0);
	for (uint8_t round = 0; round < WORKBLOCK_ROUNDS; round++) {
		Bytes salt_material(material);
		salt_material << Bytes(&round, 1);     // msgpack of a small integer is itself
		Bytes salt = RNS::Identity::full_hash(salt_material);
		Bytes block = RNS::Cryptography::hkdf(WORKBLOCK_ROUND_LEN, material, salt);
		sw_workblock.update(block.data(), block.size());
		mbedtls_sha256_update_ret(&mb_workblock, block.data(), block.size());
		blocks.push_back(block);
	}
	esp_sha_acquire_hardware();
	bool first = true;
	for (const Bytes& block : blocks) {
		for (size_t off = 0; off < block.size(); off += BLOCK_LEN) {
			memcpy(hw_block, block.data() + off, BLOCK_LEN);
			sha_hal_hash_block(SHA2_256, hw_block, BLOCK_LEN / 4, first);
			sha_hal_wait_idle();
			first = false;
		}
	}
	sha_hal_read_digest(SHA2_256, hw_state);
	hw_prepare_last_block();
	esp_sha_release_hardware();

	// All must give the same digests; the engine's byte order is found here
	uint8_t stamp[STAMP_LEN];
	uint8_t sw[HASH_LEN], mb[HASH_LEN], hw[HASH_LEN];
	bool mb_ok = true, hw_ok = true;
	for (int i = 0; i < 8; i++) {
		memcpy(stamp, RNS::Cryptography::random(STAMP_LEN).data(), STAMP_LEN);
		sw_digest(sw_workblock, stamp, sw);
		mb_digest(mb_workblock, stamp, mb);
		esp_sha_acquire_hardware();
		hw_attempt(stamp, hw);
		if (i == 0 && memcmp(sw, hw, HASH_LEN)) {
			hw_swap = !hw_swap;
			hw_attempt(stamp, hw);
		}
		esp_sha_release_hardware();
		if (memcmp(sw, mb, HASH_LEN)) mb_ok = false;
		if (memcmp(sw, hw, HASH_LEN)) hw_ok = false;
	}
	print("stamp digests: mbedTLS %s, SHA engine %s software%s", mb_ok ? "matches" : "DIFFERS from",
		hw_ok ? "matches" : "DIFFERS from", hw_ok && hw_swap ? " (digest words byte-swapped)" : "");
	if (!mb_ok || !hw_ok) {
		mbedtls_sha256_free(&mb_workblock);
		return false;
	}

	// Attempts per second: a copy of the state after the workblock, then one
	// block per attempt. mbedTLS takes the SHA engine itself on each call, so
	// the direct one lets go of it meanwhile.
	uint32_t start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		sw_digest(sw_workblock, stamp, sw);
		next_stamp(stamp);
		if ((i & 4095) == 0) board.watchdog_feed();
	}
	uint32_t sw_ms = millis() - start;

	esp_sha_acquire_hardware();
	start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		hw_attempt(stamp, hw);
		next_stamp(stamp);
		if ((i & 4095) == 0) board.watchdog_feed();
	}
	uint32_t hw_ms = millis() - start;
	esp_sha_release_hardware();

	start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		mb_digest(mb_workblock, stamp, mb);
		next_stamp(stamp);
		if ((i & 4095) == 0) board.watchdog_feed();
	}
	uint32_t mb_ms = millis() - start;

	// As RNS 1.6 announce stamps are done in the microReticulum PR: SHA-256 of
	// 90 bytes of material plus a fresh random 14-byte stamp, with allocations
	Bytes announce_material = RNS::Cryptography::random(90);
	start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		Bytes digest = RNS::Identity::full_hash(announce_material + RNS::Cryptography::random(14));
		if ((i & 4095) == 0) board.watchdog_feed();
	}
	uint32_t pr_ms = millis() - start;

	print("stamp attempts per second (%lu each):", (unsigned long)RATE_ATTEMPTS);
	print("  software, saved hash state    %7lu  (%lu ms)", per_second(RATE_ATTEMPTS, sw_ms), (unsigned long)sw_ms);
	print("  SHA engine, saved state       %7lu  (%lu ms)", per_second(RATE_ATTEMPTS, hw_ms), (unsigned long)hw_ms);
	print("  mbedTLS (SHA engine), cloned  %7lu  (%lu ms)", per_second(RATE_ATTEMPTS, mb_ms), (unsigned long)mb_ms);
	print("  software, as in the PR        %7lu  (%lu ms)", per_second(RATE_ATTEMPTS, pr_ms), (unsigned long)pr_ms);

	// A full stamp search from the same starting stamp: both find the same
	// stamp after the same number of attempts, so only the time differs
	uint8_t first_stamp[STAMP_LEN];
	memcpy(first_stamp, RNS::Cryptography::random(STAMP_LEN).data(), STAMP_LEN);
	print("stamp search to value %d (about %lu attempts expected)...", value, 1UL << value);

	uint32_t sw_attempts = 0;
	memcpy(stamp, first_stamp, STAMP_LEN);
	start = millis();
	while (sw_attempts < SEARCH_MAX_ATTEMPTS) {
		sw_attempts++;
		sw_digest(sw_workblock, stamp, sw);
		if (leading_zeros(sw) >= value) break;
		next_stamp(stamp);
		if ((sw_attempts & 4095) == 0) board.watchdog_feed();
	}
	sw_ms = millis() - start;
	uint8_t sw_found[STAMP_LEN];
	memcpy(sw_found, stamp, STAMP_LEN);

	uint32_t hw_attempts = 0;
	memcpy(stamp, first_stamp, STAMP_LEN);
	esp_sha_acquire_hardware();
	start = millis();
	while (hw_attempts < SEARCH_MAX_ATTEMPTS) {
		hw_attempts++;
		hw_attempt(stamp, hw);
		if (leading_zeros(hw) >= value) break;
		next_stamp(stamp);
		if ((hw_attempts & 4095) == 0) board.watchdog_feed();
	}
	hw_ms = millis() - start;
	esp_sha_release_hardware();
	mbedtls_sha256_free(&mb_workblock);

	bool same = sw_attempts == hw_attempts && !memcmp(sw_found, stamp, STAMP_LEN);
	print("  software    %lu attempts in %lu ms", (unsigned long)sw_attempts, (unsigned long)sw_ms);
	print("  SHA engine  %lu attempts in %lu ms%s", (unsigned long)hw_attempts, (unsigned long)hw_ms,
		same ? ", same stamp" : ", DIFFERENT stamp");
	return true;
}

// ─── X25519 ─────────────────────────────────────────────────
static void x25519(Print print) {
	uint8_t prv[32], sw_pub[32], na_pub[32];
	memcpy(prv, RNS::Cryptography::random(32).data(), 32);
	prv[0] &= 248; prv[31] = (prv[31] & 127) | 64;
	Curve25519::eval(sw_pub, prv, 0);
	int err = crypto_scalarmult_curve25519_base(na_pub, prv);
	print("X25519 public key: libsodium %s software", err || memcmp(sw_pub, na_pub, 32) ? "DIFFERS from" : "matches");

	uint32_t start = micros();
	for (int i = 0; i < X25519_RUNS; i++) {
		prv[1] = i;
		Curve25519::eval(sw_pub, prv, 0);
		board.watchdog_feed();
	}
	uint32_t sw_us = micros() - start;
	start = micros();
	for (int i = 0; i < X25519_RUNS; i++) {
		prv[1] = i;
		crypto_scalarmult_curve25519_base(na_pub, prv);
		board.watchdog_feed();
	}
	uint32_t na_us = micros() - start;
	print("X25519 key generation (%d each):", X25519_RUNS);
	ms_each(print, "software (rweather)", sw_us, X25519_RUNS);
	ms_each(print, "libsodium", na_us, X25519_RUNS);
}

// ─── Ed25519 ────────────────────────────────────────────────
static void ed25519(Print print) {
	// About an announce's signed data
	uint8_t message[200];
	memcpy(message, RNS::Cryptography::random(sizeof(message)).data(), sizeof(message));
	uint8_t prv[32], pub[32], signature[64];
	Ed25519::generatePrivateKey(prv);
	Ed25519::derivePublicKey(pub, prv);
	Ed25519::sign(signature, prv, pub, message, sizeof(message));
	uint8_t bad[64];
	memcpy(bad, signature, 64);
	bad[10] ^= 0x01;

	bool sw_valid = Ed25519::verify(signature, pub, message, sizeof(message));
	bool na_valid = crypto_sign_ed25519_verify_detached(signature, message, sizeof(message), pub) == 0;
	bool na_bad = crypto_sign_ed25519_verify_detached(bad, message, sizeof(message), pub) == 0;
	print("Ed25519 verify: software %s, libsodium %s (bad signature %s)", sw_valid ? "valid" : "INVALID",
		na_valid ? "valid" : "INVALID", na_bad ? "ACCEPTED" : "rejected");

	uint32_t start = micros();
	for (int i = 0; i < ED25519_RUNS; i++) {
		Ed25519::verify(signature, pub, message, sizeof(message));
		board.watchdog_feed();
	}
	uint32_t sw_us = micros() - start;
	start = micros();
	for (int i = 0; i < ED25519_RUNS; i++) {
		crypto_sign_ed25519_verify_detached(signature, message, sizeof(message), pub);
		board.watchdog_feed();
	}
	uint32_t na_us = micros() - start;

	// microReticulum's own verify, as announces use it (software on ESP32)
	auto key = RNS::Cryptography::Ed25519PublicKey::from_public_bytes(Bytes(pub, 32));
	Bytes signature_bytes(signature, 64);
	Bytes message_bytes(message, sizeof(message));
	start = micros();
	for (int i = 0; i < ED25519_RUNS; i++) {
		key->verify(signature_bytes, message_bytes);
		board.watchdog_feed();
	}
	uint32_t ur_us = micros() - start;

	print("Ed25519 verification, %u-byte message (%d each):", (unsigned)sizeof(message), ED25519_RUNS);
	ms_each(print, "software (rweather)", sw_us, ED25519_RUNS);
	ms_each(print, "libsodium", na_us, ED25519_RUNS);
	ms_each(print, "microReticulum verify", ur_us, ED25519_RUNS);
}

// At the clock Rrptr runs at, then at 240 MHz if that is different
void run(int value, Print print) {
	if (sodium_init() < 0) print("Warning: libsodium did not start");
	uint32_t normal = getCpuFrequencyMhz();
	uint32_t clocks[2] = {normal, 240};
	for (int i = 0; i < (normal == 240 ? 1 : 2); i++) {
		setCpuFrequencyMhz(clocks[i]);
		print("Crypto speed test, ESP32 at %lu MHz; the main loop waits until it is done",
			(unsigned long)getCpuFrequencyMhz());
		if (!stamps(value, print)) break;
		x25519(print);
		ed25519(print);
	}
	setCpuFrequencyMhz(normal);
	print("Done, back at %lu MHz", (unsigned long)getCpuFrequencyMhz());
}

}

#endif
