// Faster Ed25519 signature checks than microReticulum's software ones, which
// take about 211 ms on a 64 MHz nRF52840 and 257 ms on an ESP32-S3 at 80 MHz,
// for every announce received:
//   nRF52840  the CC310 (board/nrf52/Cc310.cpp), 18 ms
//   ESP32     libsodium, in the Arduino core (board/esp32/Ed25519Sodium.cpp), 47 ms
//
// microReticulum's Ed25519PublicKey::verify calls rrptr_ed25519_verify() first
// (Rrptr's microReticulum fork, branch rrptr). It returns true only if the signature was
// found valid. False means invalid or not checked, and the caller checks it in
// software as before, so a fault can cost time but never rejects a good
// signature.

#pragma once

#if defined(RRPTR_MCU_NRF52) || defined(RRPTR_MCU_ESP32)

#include <stddef.h>
#include <stdint.h>

namespace ed25519_verify {
	// What checks them, for stats
	extern const char* const backend;
	// Signatures found valid that way, and those left to software
	extern uint32_t verified;
	extern uint32_t fallbacks;
}

extern "C" bool rrptr_ed25519_verify(const uint8_t* signature, size_t signature_len,
	const uint8_t* public_key, size_t public_key_len, const uint8_t* message, size_t message_len);

#endif
