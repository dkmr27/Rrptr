#if defined(RRPTR_MCU_ESP32)

#include "board/Ed25519Verify.h"

#include <sodium.h>

namespace ed25519_verify {
	const char* const backend = "libsodium";
	uint32_t verified = 0;
	uint32_t fallbacks = 0;
}

// libsodium is stricter than the software library (it refuses some unusual
// keys and signatures); those go to software as before, so nothing that was
// accepted is refused
extern "C" bool rrptr_ed25519_verify(const uint8_t* signature, size_t signature_len,
		const uint8_t* public_key, size_t public_key_len, const uint8_t* message, size_t message_len) {
	static bool started = false;
	if (!started) started = sodium_init() >= 0;
	if (!started || signature_len != 64 || public_key_len != 32 || (!message && message_len)) {
		ed25519_verify::fallbacks++;
		return false;
	}
	bool valid = crypto_sign_ed25519_verify_detached(signature, message, message_len, public_key) == 0;
	if (valid) ed25519_verify::verified++;
	else ed25519_verify::fallbacks++;
	return valid;
}

#endif
