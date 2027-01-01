// Remote update, stage 2: installs the image that RemoteUpdate.cpp received.
//
// EXPERIMENTAL. Only in a build with the boot part in front of Rrptr (boot/,
// env promicro_sx1262_remote).
//
// Rrptr saves itself to the external flash, writes down in a page of internal
// flash what is to be done, and restarts. The boot part then does the writing.
// The new firmware runs on trial: unless an admin confirms it, the boot part puts
// the old one back after 3 starts, or Rrptr asks for that after 2 hours.

#pragma once

#include <stdint.h>

namespace install {
	enum State : uint8_t {
		NOT_AVAILABLE = 0,      // no boot part in this build
		IDLE = 1,
		SAVING = 2,             // the running firmware, before the restart
		TRIAL = 3,
		CONFIRMED = 4,          // how the last update ended, until the next one
		UNDONE = 5,
		GAVE_UP = 6
	};

	// Call once storage is up
	void begin();
	// The trial's time limit; call from loop(), whatever else is working
	void check_trial();
	// Saves the running firmware a piece at a time; call from loop()
	void loop();
	bool busy();

	// Each returns null if it is under way or done, or why not
	const char* start();
	const char* confirm();
	const char* revert();

	// For the bootloader, in the mode this value asks for, at the next start: the
	// boot part sees to it. Only while the chip's watchdog runs, see NRF52Board.cpp.
	void ask_bootloader(uint8_t mode);

	State state();
	// SHA-256 from the running image's header, 32 bytes, or null
	const uint8_t* running_sha();
	typedef void (*Print)(const char* fmt, ...);
	void print(Print print);
}
