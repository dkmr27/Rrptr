// Settings: Rrptr's own provisioning namespaces, on top of microReticulum's
// built-in ones (General Config, Transport Config, Info, Metrics).
//
// The provisioning engine stores each namespace as a file on the flash
// filesystem and fires the setters below when a value is committed (live
// fields) or loaded at boot. The CLI and remote /provision both go through it.
//
// Namespace ids are permanent once shipped: append fields, never renumber.

#pragma once

#include <stdint.h>
#include <string>

#include "radio/RadioBand.h"

class Radio;

// Default radio settings for a blank node. Frequency 0 means "not configured":
// the radio stays off until `set radio`. A build can supply its own defaults
// with -DRRPTR_DEFAULT_FREQ_HZ=... (and the others), e.g. in platformio.local.ini.
#ifndef RRPTR_DEFAULT_FREQ_HZ
	#define RRPTR_DEFAULT_FREQ_HZ 0
#endif
#ifndef RRPTR_DEFAULT_BW_HZ
	#define RRPTR_DEFAULT_BW_HZ 125000
#endif
#ifndef RRPTR_DEFAULT_SF
	#define RRPTR_DEFAULT_SF 9
#endif
#ifndef RRPTR_DEFAULT_CR
	#define RRPTR_DEFAULT_CR 5
#endif
#ifndef RRPTR_DEFAULT_TX_DBM
	#define RRPTR_DEFAULT_TX_DBM 10
#endif

namespace settings {

	// ─── Namespace and field ids ────────────────────────────
	namespace node {
		constexpr uint16_t Id = 200;
		constexpr uint16_t Name      = 1;
		constexpr uint16_t LedMode   = 2;
		// 3: retired (Idle Sleep); do not reuse
		constexpr uint16_t Symmetry  = 4;
		// next-id: 5
	}
	namespace radio {
		constexpr uint16_t Id0 = 201;   // radio 0; 202 reserved for radio 1
		constexpr uint16_t Frequency = 1;
		constexpr uint16_t Bandwidth = 2;
		constexpr uint16_t SpreadingFactor = 3;
		constexpr uint16_t CodingRate = 4;
		constexpr uint16_t TxPower = 5;
		constexpr uint16_t AgcResetMinutes = 6;
		// 7: retired (Preamble, now worked out from the modem settings); do not reuse
		constexpr uint16_t RxBoostedGain = 8;
		constexpr uint16_t ChannelAccess = 9;
		constexpr uint16_t FemLna = 10;            // only on boards that can bypass it
		constexpr uint16_t AgcFix = 11;            // only on boards with an SX1262
		// next-id: 12
	}
	namespace power {
		constexpr uint16_t Id = 210;
		constexpr uint16_t BatteryCalibration = 1;
		constexpr uint16_t Battery = 2;            // read-only, mV
		// next-id: 3
	}
	namespace nomad {
		constexpr uint16_t Id = 211;
		constexpr uint16_t Enabled = 1;
		constexpr uint16_t Destination = 2;        // read-only
		// next-id: 3
	}
	namespace discovery_ns {
		constexpr uint16_t Id = 212;
		constexpr uint16_t Enabled = 1;
		constexpr uint16_t PublishLocation = 2;
		constexpr uint16_t Latitude = 3;
		constexpr uint16_t Longitude = 4;
		constexpr uint16_t Height = 5;            // metres
		constexpr uint16_t Destination = 6;        // read-only
		// next-id: 7
	}
	namespace linktest_ns {
		constexpr uint16_t Id = 213;
		constexpr uint16_t Enabled = 1;
		// next-id: 2
	}

	namespace update_ns {
		constexpr uint16_t Id = 214;
		constexpr uint16_t Enabled = 1;
		constexpr uint16_t BatteryLimit = 2;       // mV, 0 = not checked
		// next-id: 3
	}

	enum LedMode : uint8_t { LED_OFF = 0, LED_TX = 1 };
	enum SymmetryMode : uint8_t { SYMMETRY_OFF = 0, SYMMETRY_WATCH = 1, SYMMETRY_FILTER = 2 };
	enum ChannelAccessMode : uint8_t { CHANNEL_LBT = 0, CHANNEL_CAD = 1 };

	// ─── Current values ─────────────────────────────────────
	// The node's name, or empty to use the default from node_name()
	extern std::string name;
	extern uint8_t led_mode;
	// Radio 0 settings; freq_hz 0 = not configured
	extern RadioConfig radio0;
	extern uint16_t agc_reset_minutes;
	extern uint8_t channel_access;
	extern float battery_calibration;
	// NomadNet pages; only read at boot, and only in builds that have them
	extern bool nomadnet_enabled;
	// Interface discovery announces; the location is only sent while enabled
	extern bool discovery_enabled;
	extern bool location_enabled;
	extern double latitude, longitude, height;
	// Checks of which relays hear us, and the announce filter (neighbours/Symmetry.h)
	extern uint8_t symmetry_mode;
	// Radio link test responder (linktest/LinkTest.h)
	extern bool linktest_enabled;
	// Receiving firmware images over the radio (update/RemoteUpdate.h)
	extern bool update_enabled;
	// Installing one is refused with the battery below this, when not on USB power
	extern uint16_t update_battery_mv;

	// Name to show: the setting, or "Rrptr-" plus the last 4 hex digits of the
	// transport identity
	std::string node_name();

	// Registers the namespaces. Call after the filesystem is registered and
	// before Provisioner::begin() / Reticulum::start().
	void register_namespaces();

	// Radio 0 instance, so radio changes can be validated against the chip
	void attach_radio(Radio* radio);

	// Rewrites a stored TX power above the board's ceiling as the ceiling
	// (e.g. settings carried over from another board). Call once at boot after
	// the settings are loaded and the radio is attached.
	void clamp_stored_power();

	// True once after the radio settings changed; the main loop then applies
	// them (the provisioning engine wants setters to return quickly)
	bool take_radio_changed();
}
