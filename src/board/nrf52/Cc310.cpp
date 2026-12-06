#if defined(RRPTR_MCU_NRF52)

#include "board/nrf52/Cc310.h"
#include "board/Ed25519Verify.h"

#include <Arduino.h>

#include <Adafruit_nRFCrypto.h>
#include <nrf_cc310/include/crys_ec_edw_api.h>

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

#endif
