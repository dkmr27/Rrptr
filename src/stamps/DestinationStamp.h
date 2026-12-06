// RNS 1.6 destination stamps. From RNS 1.6.2 an announce without one is
// dropped. The stamp is 14 bytes for which SHA-256(destination hash + public key
// + name hash + stamp) is at most 2^(256 - VALUE), and it goes on the end of the
// app data with a marker, flags and the link request cost. It depends only on
// the destination, so it is found once and kept in flash.
//
// A test for now (-DRRPTR_DSTAMP_TEST), on the discovery and NomadNet
// announces: receivers before RNS 1.6 do not expect the extension (discovery
// ones drop the announce, NomadNet ones show it in the name). nRF52 boards
// search on the CC310 unless -DRRPTR_DSTAMP_SOFTWARE.

#pragma once

#if defined(RRPTR_DSTAMP_TEST)

#include <SHA256.h>

#include <microReticulum/Bytes.h>
#include <microReticulum/Destination.h>

#if defined(RRPTR_MCU_NRF52) && !defined(RRPTR_DSTAMP_SOFTWARE)
#define DSTAMP_CC310 1
#include <Adafruit_nRFCrypto.h>
#endif

namespace stamps {

class DestinationStamp {
public:
	static const size_t LEN = 14;
	static const int VALUE = 25;                 // RNS 1.6's default destination value
	static const size_t MATERIAL_LEN = 16 + 64 + 10;

	// full_name: the app name and aspects, "nomadnetwork.node" for one; file:
	// the name it is saved under in storage. Loads the saved stamp or starts the
	// search, which stamps::loop() does a slice of at a time.
	void begin(const RNS::Destination& dest, const char* full_name, const char* file);
	bool ready() const { return _ready; }
	// The stamp extension, on the end of the app data
	void append(RNS::Bytes& app_data) const;

private:
	friend void loop();
	friend bool busy();
	void step();
	bool valid(const uint8_t* candidate) const;
	bool load();
	void save();
	void found();

	char _label[24] = {0};
	char _path[64] = {0};
	uint8_t _stamp[LEN];
	uint8_t _material[MATERIAL_LEN];
	SHA256 _digest;          // state after the material: each attempt hashes only the stamp
	bool _ready = false;     // announces may go out
	bool _stamped = false;   // with a stamp
	bool _searching = false;
	uint32_t _started = 0;
	uint32_t _attempts = 0;
	uint32_t _last_report = 0;
#if defined(DSTAMP_CC310)
	// The CC310 takes whole 64-byte blocks until the last update, so its state is
	// kept after the first block and each attempt hashes the rest plus the stamp
	CRYS_HASHUserContext_t _hw;
	uint8_t _tail[MATERIAL_LEN - 64 + LEN];
	bool _use_hw = false;
#endif
};

// A slice of work for a stamp being searched for; call from the main loop
void loop();
// A search is going on: the main loop should not sleep meanwhile
bool busy();

}

#else

namespace stamps {
	inline void loop() {}
	inline bool busy() { return false; }
}

#endif
