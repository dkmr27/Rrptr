// Chip-independent band and power helpers.
//
// Pure functions with no Arduino or RadioLib dependency. Each radio driver
// supplies a table of what its chip can do per band; the board's ceiling is
// applied on top. Adapted from the radio HAL in openHop_modem (dad650f), by the
// openHop_modem project and its contributors.

#pragma once

#include <math.h>
#include <stdint.h>

enum class RadioBand : uint8_t {
	SubGhz  = 0,
	Band2G4 = 1,
};

// Anything at or above 1 GHz is treated as the 2.4 GHz band
constexpr uint32_t RADIO_BAND_2G4_MIN_HZ = 1000000000UL;

// Power value meaning "this band is not usable on this board"
constexpr int8_t RADIO_POWER_NONE = INT8_MIN;

inline RadioBand radio_band_for(uint32_t freq_hz) {
	return freq_hz >= RADIO_BAND_2G4_MIN_HZ ? RadioBand::Band2G4 : RadioBand::SubGhz;
}

// Highest drive level allowed on a band: the lower of the chip's limit and the
// board's ceiling. A board ceiling of RADIO_POWER_NONE disables the band.
inline int8_t radio_power_ceiling(int8_t chip_max_dbm, int8_t board_ceiling_dbm) {
	if (board_ceiling_dbm == RADIO_POWER_NONE) return RADIO_POWER_NONE;
	return board_ceiling_dbm < chip_max_dbm ? board_ceiling_dbm : chip_max_dbm;
}

inline int8_t radio_clamp_power(int8_t requested_dbm, int8_t ceiling_dbm) {
	return requested_dbm > ceiling_dbm ? ceiling_dbm : requested_dbm;
}

// What a chip can do on one band. Board ceilings are applied separately.
struct RadioBandInfo {
	RadioBand band;
	uint32_t freq_min_hz;
	uint32_t freq_max_hz;
	int8_t   power_min_dbm;     // chip drive range on this band
	int8_t   power_max_dbm;
	uint8_t  sf_min, sf_max;
	uint8_t  cr_min, cr_max;    // coding-rate denominator, 5 = 4/5
};

// LoRa settings for one radio
struct RadioConfig {
	uint32_t freq_hz;
	uint32_t bandwidth_hz;
	uint8_t  sf;
	uint8_t  cr;                // 5 to 8
	int8_t   power_dbm;         // chip power, clamped to the ceiling
	uint8_t  sync_word;
	bool     rx_boosted_gain;   // better sensitivity, more receive current
	bool     fem_lna;           // front-end module's receive LNA, on boards that can bypass it
	bool     agc_fix;           // SX1262 only, read by begin(): see SX1262Radio::apply_agc_fix()
};

// Preamble length in symbols, the same as RNode firmware uses for these modem
// settings: 24 ms (6 ms above 30 kbit/s), and at least 18 symbols. It has to
// match: an SX1262 set for a shorter preamble than the sender's misses most
// packets, without reporting an error.
inline uint16_t radio_preamble_symbols(const RadioConfig& c) {
	const float min_symbols = 18.0f;
	if (c.bandwidth_hz == 0 || c.cr == 0) return (uint16_t)min_symbols;
	float symbols_per_s = (float)c.bandwidth_hz / (float)(1UL << c.sf);
	float bits_per_s = symbols_per_s * c.sf * 4.0f / c.cr;
	float target_s = bits_per_s > 30000.0f ? 0.006f : 0.024f;
	float symbols = ceilf(target_s * symbols_per_s);
	return (uint16_t)(symbols > min_symbols ? symbols : min_symbols);
}
