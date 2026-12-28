// Board: the hardware services the rest of Rrptr uses.
//
// Common behaviour (LED, rail, button) is implemented here from board_config.h;
// each MCU family (NRF52Board, later ESP32Board) supplies the rest. A variant
// with special needs can subclass its MCU board and define RRPTR_CUSTOM_BOARD.

#pragma once

#include <Arduino.h>
#include <math.h>
#include <SPI.h>

#include "board/RadioPins.h"
#include "status/Status.h"

// A main loop that has not come round for this long is taken as hung, and the
// board resets. The longest normal pass, such as a store compacting on flash,
// takes a few seconds.
#ifndef BOARD_WATCHDOG_S
	#define BOARD_WATCHDOG_S 30
#endif

class Board {
public:
	virtual ~Board() {}

	// Rail on, LED and button pins set up, ADC configured
	virtual void begin();
	const char* name() const { return BOARD_NAME; }

	// SPI bus for radio `index`, started and on the radio's pins
	virtual SPIClass& radio_spi(uint8_t index) = 0;

	// Whether that bus can be used right now by a task that interrupts the main loop:
	// false while the main loop is in the middle of a transfer with another chip on it
	virtual bool radio_bus_free(uint8_t index) { (void)index; return true; }

	// Battery voltage in mV, 0 if the board cannot measure it
	virtual uint16_t battery_mv() = 0;
	// The MCU's own die temperature in degrees C, NaN if it cannot be read. A
	// rough figure (a few degrees either way), and above the air around it.
	virtual float mcu_temperature_c() { return NAN; }
	// Per-unit trim of the divider ratio, from the Battery Calibration setting
	void set_battery_calibration(float factor) { _vbat_calibration = factor; }

	void led(bool on);
	// LED for transmit activity; does nothing while the LED mode is off
	void tx_led(bool on) { if (_tx_led_enabled || !on) led(on); }
	void set_tx_led(bool enabled) { _tx_led_enabled = enabled; if (!enabled) led(false); }
	bool button_pressed();

	// Sleep until wake() is called or `max_ms` has passed
	virtual void idle(uint32_t max_ms) = 0;
	// Ends the current or next idle() early; safe to call from an interrupt.
	// Not virtual: on ESP32 it runs from IRAM while the flash cache may be off,
	// so it must not go through a vtable in flash. Each MCU file defines it.
	void wake();
	// Console activity: keep the console responsive for a while. Used by boards
	// whose idle() sleeps deeply enough to stop it.
	virtual void stay_awake() {}

	virtual void reboot() = 0;
	// Resets the board if watchdog_feed() is not called for `seconds`: a hung
	// main loop then reboots instead of staying off the air. Started once
	// set-up is done; loop() feeds it.
	virtual void watchdog_begin(uint32_t seconds) { (void)seconds; }
	virtual void watchdog_feed() {}
	// There is an OTA update mode, and enter_ota() reboots into it. Returns false if
	// it could not. ota_help() says what happens there, one line per reply.
	virtual bool has_ota() const { return false; }
	virtual bool enter_ota() { return false; }
	virtual const char* const* ota_help() const { return nullptr; }
	virtual const char* reset_reason() = 0;
	// The last crash the board recorded, as one line of text, or null if none
	virtual const char* last_crash() { return nullptr; }
	// Likely return addresses from the crashed stack, as one line, or null
	virtual const char* crash_stack() { return nullptr; }
	// Forgets the recorded crash. False if the board keeps no crash record.
	virtual bool clear_crash() { return false; }
	// The memory pool's free and lowest free bytes, kept for the crash record
	virtual void note_pool(size_t free, size_t lowest) { (void)free; (void)lowest; }
	// The low-water snapshot, kept for a fault's crash record
	virtual void note_snapshot(const status::MemSnapshot& s) { (void)s; }
	// The snapshot in the recorded crash, or null
	virtual const status::MemSnapshot* crash_snapshot() { return nullptr; }
	// Bootloader version, or null if the board cannot tell
	virtual const char* bootloader_version() { return nullptr; }

protected:
	float _vbat_calibration = 1.0f;
	bool  _tx_led_enabled = true;
};

extern Board& board;
