#include "bench/CryptoBench.h"

#if defined(RRPTR_CRYPTO_TEST) && defined(RRPTR_MCU_NRF52)

#include <Arduino.h>
#include <string.h>

#include <Adafruit_nRFCrypto.h>
#include <nrf_cc310/include/crys_hash.h>
#include <nrf_cc310/include/crys_ec_mont_api.h>
#include <nrf_cc310/include/crys_ec_edw_api.h>

#include <SHA256.h>
#include <Curve25519.h>
#include <Ed25519.h>

#include <microReticulum/Bytes.h>
#include <microReticulum/Identity.h>
#include <microReticulum/Cryptography/HKDF.h>
#include <microReticulum/Cryptography/Random.h>
#include <microReticulum/Cryptography/Ed25519.h>

#include "board/Board.h"
#include "board/nrf52/Cc310.h"

using RNS::Bytes;

namespace bench {

// The discovery stamp's work, as in src/discovery/Discovery.cpp: a workblock of
// WORKBLOCK_ROUNDS x 256 bytes derived from the material, then a 32-byte stamp
static const uint8_t WORKBLOCK_ROUNDS = 20;
static const size_t  WORKBLOCK_ROUND_LEN = 256;
static const size_t  STAMP_LEN = 32;
static const size_t  HASH_LEN = 32;

static const uint32_t RATE_ATTEMPTS = 5000;
static const uint32_t SEARCH_MAX_ATTEMPTS = 1UL << 26;
static const int X25519_RUNS = 20;
static const int ED25519_RUNS = 10;

// The CC310 temp buffers are too big for the loop's stack
static CRYS_HASHUserContext_t hw_workblock;
static CRYS_HASHUserContext_t hw_attempt;
static CRYS_ECMONT_TempBuff_t mont_temp;
static CRYS_ECEDW_TempBuff_t edw_temp;

static bool hw_ok(CRYSError_t err, const char* what, Print print) {
	if (err == CRYS_OK) return true;
	print("Error: CC310 %s failed, 0x%08lx", what, (unsigned long)err);
	return false;
}

static void sw_digest(const SHA256& workblock, const uint8_t* stamp, uint8_t* out) {
	SHA256 attempt(workblock);
	attempt.update(stamp, STAMP_LEN);
	attempt.finalize(out, HASH_LEN);
}

// The CC310 needs the data in RAM, which the stamp is
static bool hw_digest(uint8_t* stamp, uint8_t* out) {
	memcpy(&hw_attempt, &hw_workblock, sizeof(hw_attempt));
	CRYS_HASH_Result_t result;
	if (CRYS_HASH_Update(&hw_attempt, stamp, STAMP_LEN) != CRYS_OK) return false;
	if (CRYS_HASH_Finish(&hw_attempt, result) != CRYS_OK) return false;
	memcpy(out, result, HASH_LEN);
	return true;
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

// ─── Stamps ─────────────────────────────────────────────────
static bool stamps(int value, Print print) {
	// The workblock, fed to both
	Bytes material = RNS::Cryptography::random(HASH_LEN);
	SHA256 sw_workblock;
	if (!hw_ok(CRYS_HASH_Init(&hw_workblock, CRYS_HASH_SHA256_mode), "hash init", print)) return false;
	for (uint8_t round = 0; round < WORKBLOCK_ROUNDS; round++) {
		Bytes salt_material(material);
		salt_material << Bytes(&round, 1);     // msgpack of a small integer is itself
		Bytes salt = RNS::Identity::full_hash(salt_material);
		Bytes block = RNS::Cryptography::hkdf(WORKBLOCK_ROUND_LEN, material, salt);
		sw_workblock.update(block.data(), block.size());
		if (!hw_ok(CRYS_HASH_Update(&hw_workblock, (uint8_t*)block.data(), block.size()), "hash update", print)) return false;
	}

	// Both must give the same digests
	uint8_t stamp[STAMP_LEN];
	uint8_t sw[HASH_LEN], hw[HASH_LEN];
	for (int i = 0; i < 8; i++) {
		memcpy(stamp, RNS::Cryptography::random(STAMP_LEN).data(), STAMP_LEN);
		sw_digest(sw_workblock, stamp, sw);
		if (!hw_digest(stamp, hw)) { print("Error: CC310 hash failed"); return false; }
		if (memcmp(sw, hw, HASH_LEN)) { print("Error: CC310 digest differs from software"); return false; }
	}
	print("stamp digests: CC310 matches software");

	// Attempts per second, the discovery stamp's way: a copy of the hash state
	// after the workblock, then one block per attempt
	uint32_t start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		sw_digest(sw_workblock, stamp, sw);
		next_stamp(stamp);
		if ((i & 1023) == 0) board.watchdog_feed();
	}
	uint32_t sw_ms = millis() - start;

	start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		hw_digest(stamp, hw);
		next_stamp(stamp);
		if ((i & 1023) == 0) board.watchdog_feed();
	}
	uint32_t hw_ms = millis() - start;

	// As RNS 1.6 announce stamps are done in the microReticulum PR: SHA-256 of
	// 90 bytes of material plus a fresh random 14-byte stamp, with allocations
	Bytes announce_material = RNS::Cryptography::random(90);
	start = millis();
	for (uint32_t i = 0; i < RATE_ATTEMPTS; i++) {
		Bytes digest = RNS::Identity::full_hash(announce_material + RNS::Cryptography::random(14));
		if ((i & 1023) == 0) board.watchdog_feed();
	}
	uint32_t pr_ms = millis() - start;

	print("stamp attempts per second (%lu each):", (unsigned long)RATE_ATTEMPTS);
	print("  software, saved hash state    %6lu  (%lu ms)", per_second(RATE_ATTEMPTS, sw_ms), (unsigned long)sw_ms);
	print("  CC310, saved hash state       %6lu  (%lu ms)", per_second(RATE_ATTEMPTS, hw_ms), (unsigned long)hw_ms);
	print("  software, as in the PR        %6lu  (%lu ms)", per_second(RATE_ATTEMPTS, pr_ms), (unsigned long)pr_ms);

	// A full stamp search from the same starting stamp: both find the same
	// stamp after the same number of attempts, so only the time differs
	uint8_t first[STAMP_LEN];
	memcpy(first, RNS::Cryptography::random(STAMP_LEN).data(), STAMP_LEN);
	print("stamp search to value %d (about %lu attempts expected)...", value, 1UL << value);

	uint32_t sw_attempts = 0;
	memcpy(stamp, first, STAMP_LEN);
	start = millis();
	while (sw_attempts < SEARCH_MAX_ATTEMPTS) {
		sw_attempts++;
		sw_digest(sw_workblock, stamp, sw);
		if (leading_zeros(sw) >= value) break;
		next_stamp(stamp);
		if ((sw_attempts & 1023) == 0) board.watchdog_feed();
	}
	sw_ms = millis() - start;
	uint8_t sw_found[STAMP_LEN];
	memcpy(sw_found, stamp, STAMP_LEN);

	uint32_t hw_attempts = 0;
	memcpy(stamp, first, STAMP_LEN);
	start = millis();
	while (hw_attempts < SEARCH_MAX_ATTEMPTS) {
		hw_attempts++;
		hw_digest(stamp, hw);
		if (leading_zeros(hw) >= value) break;
		next_stamp(stamp);
		if ((hw_attempts & 1023) == 0) board.watchdog_feed();
	}
	hw_ms = millis() - start;

	bool same = sw_attempts == hw_attempts && !memcmp(sw_found, stamp, STAMP_LEN);
	print("  software  %lu attempts in %lu ms", (unsigned long)sw_attempts, (unsigned long)sw_ms);
	print("  CC310     %lu attempts in %lu ms%s", (unsigned long)hw_attempts, (unsigned long)hw_ms,
		same ? ", same stamp" : ", DIFFERENT stamp");
	return true;
}

// ─── X25519 ─────────────────────────────────────────────────
static bool x25519(Print print) {
	uint8_t prv[32], sw_pub[32], hw_pub[32];
	memcpy(prv, RNS::Cryptography::random(32).data(), 32);
	prv[0] &= 248; prv[31] = (prv[31] & 127) | 64;
	Curve25519::eval(sw_pub, prv, 0);
	size_t size = sizeof(hw_pub);
	if (!hw_ok(CRYS_ECMONT_ScalarmultBase(hw_pub, &size, prv, 32, &mont_temp), "X25519", print)) return false;
	print("X25519 public key: CC310 %s software", memcmp(sw_pub, hw_pub, 32) ? "DIFFERS from" : "matches");

	uint32_t start = millis();
	for (int i = 0; i < X25519_RUNS; i++) {
		prv[1] = i;
		Curve25519::eval(sw_pub, prv, 0);
		board.watchdog_feed();
	}
	uint32_t sw_ms = millis() - start;
	start = millis();
	for (int i = 0; i < X25519_RUNS; i++) {
		prv[1] = i;
		size = sizeof(hw_pub);
		CRYS_ECMONT_ScalarmultBase(hw_pub, &size, prv, 32, &mont_temp);
		board.watchdog_feed();
	}
	uint32_t hw_ms = millis() - start;
	print("X25519 key generation (%d each):", X25519_RUNS);
	print("  software  %lu.%lu ms each", (unsigned long)(sw_ms / X25519_RUNS), (unsigned long)(sw_ms * 10 / X25519_RUNS % 10));
	print("  CC310     %lu.%lu ms each", (unsigned long)(hw_ms / X25519_RUNS), (unsigned long)(hw_ms * 10 / X25519_RUNS % 10));
	return true;
}

// ─── Ed25519 ────────────────────────────────────────────────
static bool ed25519(Print print) {
	// About an announce's signed data
	uint8_t message[200];
	memcpy(message, RNS::Cryptography::random(sizeof(message)).data(), sizeof(message));
	uint8_t prv[32], pub[32], signature[64];
	Ed25519::generatePrivateKey(prv);
	Ed25519::derivePublicKey(pub, prv);
	Ed25519::sign(signature, prv, pub, message, sizeof(message));

	bool sw_valid = Ed25519::verify(signature, pub, message, sizeof(message));
	CRYSError_t err = CRYS_ECEDW_Verify(signature, 64, pub, 32, message, sizeof(message), &edw_temp);
	print("Ed25519 verify: software %s, CC310 %s", sw_valid ? "valid" : "INVALID",
		err == CRYS_OK ? "valid" : "INVALID");
	if (err != CRYS_OK) print("  CC310 error 0x%08lx", (unsigned long)err);

	uint32_t start = millis();
	for (int i = 0; i < ED25519_RUNS; i++) {
		Ed25519::verify(signature, pub, message, sizeof(message));
		board.watchdog_feed();
	}
	uint32_t sw_ms = millis() - start;
	start = millis();
	for (int i = 0; i < ED25519_RUNS; i++) {
		CRYS_ECEDW_Verify(signature, 64, pub, 32, message, sizeof(message), &edw_temp);
		board.watchdog_feed();
	}
	uint32_t hw_ms = millis() - start;
	print("Ed25519 verification, %u-byte message (%d each):", (unsigned)sizeof(message), ED25519_RUNS);
	print("  software  %lu.%lu ms each", (unsigned long)(sw_ms / ED25519_RUNS), (unsigned long)(sw_ms * 10 / ED25519_RUNS % 10));
	print("  CC310     %lu.%lu ms each", (unsigned long)(hw_ms / ED25519_RUNS), (unsigned long)(hw_ms * 10 / ED25519_RUNS % 10));

	// microReticulum's own verify, as announces use it: with the Rrptr patch it
	// goes to the CC310 (and powers it off after each one)
	auto key = RNS::Cryptography::Ed25519PublicKey::from_public_bytes(Bytes(pub, 32));
	Bytes signature_bytes(signature, 64);
	Bytes message_bytes(message, sizeof(message));
	bool valid = key->verify(signature_bytes, message_bytes);
	uint8_t bad[64];
	memcpy(bad, signature, 64);
	bad[10] ^= 0x01;
	bool bad_rejected = !key->verify(Bytes(bad, 64), message_bytes);
	start = millis();
	for (int i = 0; i < ED25519_RUNS; i++) {
		key->verify(signature_bytes, message_bytes);
		board.watchdog_feed();
	}
	uint32_t ur_ms = millis() - start;
	print("  microReticulum verify  %lu.%lu ms each (good signature %s, bad one %s)",
		(unsigned long)(ur_ms / ED25519_RUNS), (unsigned long)(ur_ms * 10 / ED25519_RUNS % 10),
		valid ? "valid" : "INVALID", bad_rejected ? "rejected" : "ACCEPTED");
	return true;
}

void run(int value, Print print) {
	// The CryptoCell is powered only while the test runs; the library stays
	// started, as Ed25519 verification uses it too
	if (!cc310::begin()) {
		print("Error: CC310 did not start");
		return;
	}
	print("Crypto speed test, CC310 against software; the main loop waits until it is done");
	cc310::on();
	if (stamps(value, print)) {
		x25519(print);
		ed25519(print);
	}
	cc310::off();
	print("Done");
}

}

#endif
