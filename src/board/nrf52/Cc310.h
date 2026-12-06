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
}

// Also rrptr_ed25519_verify() (board/Ed25519Verify.h), on the CC310

#endif
