#if defined(RRPTR_MCU_NRF52)

#include "board/nrf52/Cc310.h"
#include "board/Ed25519Verify.h"
#include "board/StampSearch.h"

#include <Arduino.h>

#include <Adafruit_nRFCrypto.h>
#include <nrf_cc310/include/crys_ec_edw_api.h>
#include <nrf_cc310/include/crys_hash.h>

#include "log/Log.h"

namespace cc310 {

enum State { NOT_STARTED, READY, UNUSABLE };
static State state = NOT_STARTED;

bool begin() {
	if (state == NOT_STARTED) {
		on();
		state = nRFCrypto.begin() ? READY : UNUSABLE;
		off();
		if (state == UNUSABLE) R_WARNING("CC310 did not start, crypto stays in software");
	}
	return state == READY;
}

void on() { NRF_CRYPTOCELL->ENABLE = 1; }
void off() { NRF_CRYPTOCELL->ENABLE = 0; }

}

namespace ed25519_verify {
	const char* const backend = "the CC310";
	uint32_t verified = 0;
	uint32_t fallbacks = 0;
}

// Too big for the loop's stack
static CRYS_ECEDW_TempBuff_t edw_temp;

extern "C" bool rrptr_ed25519_verify(const uint8_t* signature, size_t signature_len,
		const uint8_t* public_key, size_t public_key_len, const uint8_t* message, size_t message_len) {
	if (signature_len != 64 || public_key_len != 32 || !message || !cc310::begin()) {
		ed25519_verify::fallbacks++;
		return false;
	}
	cc310::on();
	// The CC310 reads the message by DMA, so it must be in RAM: microReticulum's
	// Bytes are. It does not change it, though the API is not const.
	CRYSError_t err = CRYS_ECEDW_Verify(signature, signature_len, public_key, public_key_len,
		const_cast<uint8_t*>(message), message_len, &edw_temp);
	cc310::off();
	if (err == CRYS_OK) ed25519_verify::verified++;
	else ed25519_verify::fallbacks++;
	return err == CRYS_OK;
}

// ─── Stamps ─────────────────────────────────────────────────
// The workblock's whole 64-byte blocks are hashed once into a saved context;
// each attempt copies it and hashes the rest with the candidate. The CC310
// reads its input by DMA, so everything it hashes is copied into RAM here.
static uint8_t stamp_workblock[stamp_search::WORKBLOCK_MAX];
static size_t stamp_workblock_len = 0;
static bool stamp_ready = false;
static CRYS_HASHUserContext_t stamp_base;
static uint8_t stamp_tail[64 + stamp_search::CANDIDATE_MAX];
static size_t stamp_rest = 0;              // workblock bytes after the whole blocks

static bool stamp_prepare(const uint8_t* workblock, size_t len) {
	if (stamp_ready && len == stamp_workblock_len && !memcmp(workblock, stamp_workblock, len)) return true;
	stamp_ready = false;
	memcpy(stamp_workblock, workblock, len);
	stamp_workblock_len = len;
	size_t whole = len / 64 * 64;
	stamp_rest = len - whole;
	if (CRYS_HASH_Init(&stamp_base, CRYS_HASH_SHA256_mode) != CRYS_OK) return false;
	if (whole && CRYS_HASH_Update(&stamp_base, stamp_workblock, whole) != CRYS_OK) return false;
	memcpy(stamp_tail, stamp_workblock + whole, stamp_rest);
	stamp_ready = true;
	return true;
}

extern "C" uint32_t rrptr_stamp_search(const uint8_t* workblock, size_t workblock_len,
		uint8_t* candidate, uint8_t size, const uint8_t* limit, uint32_t count, bool* found) {
	*found = false;
	if (workblock_len > stamp_search::WORKBLOCK_MAX || size == 0 || size > stamp_search::CANDIDATE_MAX
			|| !cc310::begin()) {
		return 0;
	}
	cc310::on();
	if (!stamp_prepare(workblock, workblock_len)) {
		cc310::off();
		return 0;
	}
	uint32_t tried = 0;
	while (tried < count) {
		CRYS_HASHUserContext_t attempt;
		memcpy(&attempt, &stamp_base, sizeof(attempt));
		memcpy(stamp_tail + stamp_rest, candidate, size);
		CRYS_HASH_Result_t result;
		if (CRYS_HASH_Update(&attempt, stamp_tail, stamp_rest + size) != CRYS_OK
				|| CRYS_HASH_Finish(&attempt, result) != CRYS_OK) {
			stamp_ready = false;
			break;                        // software carries on from this candidate
		}
		tried++;
		// Big-endian comparison of the digest with the limit
		if (memcmp(result, limit, 32) <= 0) {
			*found = true;
			break;
		}
		stamp_search::next(candidate, size);
	}
	cc310::off();
	return tried;
}

#endif
