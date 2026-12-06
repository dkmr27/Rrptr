// Speed test of the hardware crypto each board has against the software crypto
// Rrptr and microReticulum use: SHA-256 stamp attempts (as the discovery stamp
// and RNS 1.6 announce stamps do them), X25519 key generation (link request
// stamps) and Ed25519 verification (every announce received).
//   nRF52840  the CryptoCell CC310 (CryptoBenchNrf52.cpp)
//   ESP32     the SHA engine, through mbedTLS and directly, and libsodium for
//             X25519 and Ed25519 (CryptoBenchEsp32.cpp)
//
// Only built with -DRRPTR_CRYPTO_TEST (and RRPTR_DEBUG_LOG for the test
// command). The test blocks the main loop while it runs.

#pragma once

#if defined(RRPTR_CRYPTO_TEST)

namespace bench {
	typedef void (*Print)(const char* fmt, ...);

	// value: the stamp value for the full stamp search, 8..24
	void run(int value, Print print);
}

#endif
