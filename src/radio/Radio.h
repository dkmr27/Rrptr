// Radio: one LoRa radio, independent of the chip.
//
// One instance per fitted radio, created by radio_create() from the RADIOn_*
// wiring in board_config.h. Chip drivers (SX1262Radio, later LR1121, SX1280,
// LR2021) implement the protected chip hooks; band-aware power limits, config
// validation and the receive/transmit state are shared here.
//
// The interface follows the radio HAL in openHop_modem (dad650f), reshaped
// from a single global into instances so two radios can run side by side.
// Return codes are RadioLib's (RADIOLIB_ERR_NONE on success).
//
// The chip holds only the last 256 bytes it received, so a frame must be read out
// before the next one arrives, and handling a packet can keep the main loop busy
// for longer than that. A small task of higher priority therefore copies each frame
// into a queue as it arrives, and the main loop takes them from there. Everything
// else runs in the main loop. Both use the chip, so every public method that
// touches it holds a lock (Guard). The task must not allocate memory:
// microReticulum's pool is not safe to use from two tasks. RadioLib is built with
// RADIOLIB_STATIC_ONLY for that reason.

#pragma once

#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <atomic>
#if defined(RRPTR_MCU_ESP32)
	#include <freertos/FreeRTOS.h>
	#include <freertos/semphr.h>
	#include <freertos/task.h>
#endif

#include "board/RadioPins.h"
#include "radio/RadioBand.h"

// read_packet(): the frame's header said it carries no CRC, so its payload was
// never checked. Outside RadioLib's error code range.
#define RADIO_ERR_NO_CRC (-1100)

class Radio {
public:
	enum Event : uint8_t {
		EVENT_NONE,
		EVENT_RX_DONE,      // a packet (or a failed one) is waiting: call read_packet()
		EVENT_TX_DONE,      // transmit finished, radio is back in receive
		EVENT_SCAN_DONE,    // channel scan finished: call scan_found_activity(), then
		                    // start_transmit() or start_receive()
	};

	Radio(uint8_t index, const RadioPins& pins)
		: _index(index), _pins(pins), _mutex(xSemaphoreCreateRecursiveMutex()) {}
	virtual ~Radio() {}

	uint8_t index() const { return _index; }
	virtual const char* chip_name() const = 0;

	// Initialises the chip and applies `config`. The radio is left in standby.
	virtual int16_t begin(const RadioConfig& config) = 0;

	// ─── Capabilities ───────────────────────────────────────
	// The chip's band table (what it can do, before board limits)
	virtual uint8_t bands(const RadioBandInfo*& table) const = 0;
	// Effective power ceiling at a frequency, or RADIO_POWER_NONE
	int8_t max_output_power(uint32_t freq_hz) const;
	// True if every field of `config` is valid for this chip and board.
	// Power above the ceiling is allowed (it is clamped).
	bool config_supported(const RadioConfig& config) const;

	// ─── Configuration ──────────────────────────────────────
	// Validates and applies a whole config; on failure nothing is changed
	int16_t configure(const RadioConfig& config);
	const RadioConfig& config() const { return _config; }
	int16_t set_frequency(uint32_t freq_hz);
	// Clamped to the band's ceiling; applied_power_dbm() tells what was set
	int16_t set_output_power(int8_t power_dbm);
	int8_t  applied_power_dbm() const { return _applied_power_dbm; }

	// ─── Receive / transmit ─────────────────────────────────
	// Starts the task that reads frames as they arrive; call once, after begin().
	// Without it frames are still read, but only when the main loop calls poll().
	bool    start_rx_task();
	int16_t start_receive();
	int16_t start_transmit(const uint8_t* data, size_t len);
	// Until poll() has reported EVENT_TX_DONE
	bool    transmitting() const { return _transmitting || _tx_done; }

	// Channel activity detection. The radio stops receiving until the caller
	// follows EVENT_SCAN_DONE with start_transmit() or start_receive().
	int16_t start_scan();
	bool    scanning() const { return _scanning; }
	bool    scan_found_activity() { Guard guard(*this); return chip_scan_found_activity(); }

	// Call from the main loop: handles the radio interrupt and reports what
	// happened. After EVENT_TX_DONE the radio is already receiving again.
	Event   poll();

	// Takes the oldest waiting packet into `buf`. Returns the packet length, or a negative error: RadioLib's (CRC, header) or
	// RADIO_ERR_NO_CRC. On error the contents of `buf` must not be used.
	int16_t read_packet(uint8_t* buf, size_t max_len);
	bool    rx_waiting() const { return _rx_tail != _rx_head; }
	// Frames received while the queue was full, and so dropped
	uint32_t rx_overflows() const { return _rx_overflows; }
	// Signal of the packet read last
	float   packet_rssi() const { return _rssi; }
	float   packet_snr() const { return _snr; }

	// Instantaneous RSSI while receiving (noise floor)
	virtual float    current_rssi() = 0;
	virtual uint32_t time_on_air_us(size_t len) = 0;
	// True while a frame is being received (preamble or header seen)
	virtual bool     receiving_packet() = 0;
	// Warm-sleep AGC recalibration; the radio is put back in receive
	virtual int16_t  reset_agc() = 0;
	// The register RadioConfig::agc_fix changes, read from the chip; negative on
	// error or on a chip without it
	virtual int16_t  agc_fix_register() { return RADIOLIB_ERR_UNSUPPORTED; }
	virtual int16_t  standby() = 0;
	// Lowest-power state that keeps the configuration; standby() wakes it
	virtual int16_t  sleep() = 0;
#if defined(RRPTR_TEST_NOCRC)
	// Test only: sends one frame with the payload CRC off and waits for it to
	// go out, then restores CRC and receive
	virtual int16_t  test_transmit_no_crc(const uint8_t* data, size_t len) = 0;
#endif

protected:
	// Holds the chip for the current scope; may be nested
	class Guard {
	public:
		explicit Guard(const Radio& radio) : _mutex(radio._mutex) { xSemaphoreTakeRecursive(_mutex, portMAX_DELAY); }
		~Guard() { xSemaphoreGiveRecursive(_mutex); }
		Guard(const Guard&) = delete;
		Guard& operator=(const Guard&) = delete;
	private:
		SemaphoreHandle_t _mutex;
	};

	// ─── Chip hooks ─────────────────────────────────────────
	virtual bool    accepts_bandwidth(RadioBand band, uint32_t bw_hz) const = 0;
	virtual int16_t chip_set_frequency(uint32_t freq_hz) = 0;
	virtual int16_t chip_set_output_power(int8_t power_dbm) = 0;
	virtual int16_t chip_set_modem(const RadioConfig& config) = 0;   // bw, sf, cr, sync, preamble
	virtual int16_t chip_start_receive() = 0;
	virtual int16_t chip_start_transmit(const uint8_t* data, size_t len) = 0;
	virtual int16_t chip_start_scan() = 0;
	virtual bool    chip_scan_found_activity() = 0;
	virtual int16_t chip_finish_transmit() = 0;
	virtual size_t  chip_packet_length() = 0;
	virtual int16_t chip_read(uint8_t* buf, size_t len) = 0;
	// Whether the header of the frame just read declared a payload CRC
	virtual bool    chip_rx_header_has_crc() = 0;
	// After a packet is read. A chip in continuous receive is still listening
	// and may already be taking in the next frame, so restarting receive would
	// cut that frame off; such chips override this to only reset their own
	// state. Others restart receive.
	virtual void    chip_continue_receive() { start_receive(); }
	virtual float   chip_packet_rssi() = 0;
	virtual float   chip_packet_snr() = 0;

	// Hooks DIO1 up to this instance's interrupt flag
	void (*irq_handler() const)(void);
	int8_t board_ceiling(RadioBand band) const;
	const RadioBandInfo* band_info(RadioBand band) const;
	int16_t apply_output_power();

	const uint8_t     _index;
	const RadioPins&  _pins;
	RadioConfig       _config = {};
	int8_t            _requested_power_dbm = 0;
	int8_t            _applied_power_dbm = 0;
	volatile bool     _transmitting = false;
	volatile bool     _tx_done = false;       // finished, not yet reported by poll()
	volatile bool     _scanning = false;
	float             _rssi = 0;
	float             _snr = 0;

private:
	// Frames read from the chip and not yet taken by the main loop
	static const uint8_t RX_QUEUE_MAX = 8;
	static const size_t  MAX_FRAME = 255;
	struct RxFrame {
		int16_t result;             // length, or a negative error
		float   rssi, snr;
		uint8_t data[MAX_FRAME];
	};

	static void rx_task(void* radio);
	void service();                 // handles a pending interrupt, except a scan's
	void collect();                 // reads the frame waiting in the chip

	SemaphoreHandle_t _mutex;
	RxFrame           _rx_queue[RX_QUEUE_MAX + 1];  // one place always stays free
	std::atomic<uint8_t>  _rx_head{0};              // next place to fill
	std::atomic<uint8_t>  _rx_tail{0};              // next frame to take
	std::atomic<uint32_t> _rx_overflows{0};
};

// Creates the driver for radio `index` on `spi`; nullptr if its chip is not
// supported in this build.
Radio* radio_create(uint8_t index, SPIClass& spi);
