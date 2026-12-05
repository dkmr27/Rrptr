// The nRF52840's CryptoCell CC310: hardware crypto, through the Adafruit core's
// nRFCrypto library (Nordic's nrf_cc310). Started on first use, and powered
// only while an operation runs.

#pragma once

#if defined(RRPTR_MCU_NRF52)

#include <stddef.h>
#include <stdint.h>

namespace cc310 {
	// Starts the library once; false if the CC310 is not usable
	bool begin();
	// Power for the duration of one or more operations
	void on();
	void off();

	// Ed25519 signatures the CC310 found valid, and those left to software
	extern uint32_t verified;
	extern uint32_t fallbacks;
}

// For microReticulum's Ed25519PublicKey::verify (scripts/patch_microreticulum.py):
// true only if the CC310 found the signature valid. False means invalid or not
// checked, and the caller checks it in software, so a CC310 fault can cost time
// but never rejects a good signature.
extern "C" bool rrptr_ed25519_verify(const uint8_t* signature, size_t signature_len,
	const uint8_t* public_key, size_t public_key_len, const uint8_t* message, size_t message_len);

#endif
