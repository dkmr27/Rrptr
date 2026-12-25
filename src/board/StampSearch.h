// RNS 1.6 stamps found in hardware: the SHA-256 searches behind destination
// and path request stamps, which take about 33 million and 57,000 attempts
// on average. In software (microReticulum's miner) an nRF52840 manages about
// 11,500 attempts a second; in hardware:
//   nRF52840  the CC310 (board/nrf52/Cc310.cpp), about 46,000 a second
//   ESP32     the SHA engine (board/esp32/StampSha.cpp), about 93,000 at 80 MHz
//             on the S3 and 95,000 on the C3
//
// microReticulum's Stamps::mine_stamp() calls rrptr_stamp_search() in batches
// (the Rrptr fork, rrptr branch). A stamp found in hardware is checked in
// software before it is used, and returning 0 hands the search back to
// software, so a fault can cost time but never sends a bad stamp.

#pragma once

#if defined(RRPTR_MCU_NRF52) || defined(RRPTR_MCU_ESP32)

#include <stddef.h>
#include <stdint.h>

// Tries up to count candidates for SHA-256(workblock + candidate) <= limit (32
// bytes, big-endian), counting candidate up (little-endian) from the one given.
// Returns how many it tried, with *found set if the last one met the limit; 0
// if the hardware cannot do it.
extern "C" uint32_t rrptr_stamp_search(const uint8_t* workblock, size_t workblock_len,
	uint8_t* candidate, uint8_t size, const uint8_t* limit, uint32_t count, bool* found);

namespace stamp_search {
	// The longest workblock searched in hardware; longer ones stay in software
	static const size_t WORKBLOCK_MAX = 256;
	// The longest candidate
	static const size_t CANDIDATE_MAX = 64;

	// Counts up a little-endian candidate, as microReticulum's miner does
	inline void next(uint8_t* candidate, uint8_t size) {
		for (uint8_t i = 0; i < size && ++candidate[i] == 0; ++i) {}
	}
}

#endif
