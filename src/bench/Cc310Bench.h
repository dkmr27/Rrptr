// Speed test of the nRF52840's CryptoCell CC310 against the software crypto
// Rrptr and microReticulum use: SHA-256 stamp attempts (as the discovery stamp
// and RNS 1.6 announce stamps do them), X25519 key generation (link request
// stamps) and Ed25519 verification (every announce received).
//
// Only built with -DRRPTR_CC310_TEST (and RRPTR_DEBUG_LOG for the test
// command), on nRF52840 boards. The test blocks the main loop while it runs.

#pragma once

#if defined(RRPTR_CC310_TEST)

namespace bench {
	typedef void (*Print)(const char* fmt, ...);

	// value: the stamp value for the full stamp search, 8..24
	void cc310(int value, Print print);
}

#endif
