// History: hourly samples of the node's health, kept for 72 hours and fetched
// by a collector over remote management (tools/rrptrhistory.py).
//
// Each hour, by the node's clock, one record is closed and saved to flash. The
// noise floor is read every minute while nothing is being received; the record
// keeps the hour's lowest and average. The record's time is the node's own
// clock (microReticulum's, carried across reboots: after an unplanned reset it
// can be up to 10 minutes behind). The collector turns it into real time from
// the node's clock at the moment it answers.
//
// Served on the remote management destination at /rrptr/history, to the
// identities on the `prov` list. Request data: nil for every record, or an
// unsigned clock value T for only the records after T. The response is one
// msgpack bin:
//
//   [version 1][record length][count][node clock now: uint32] then count records,
//   oldest first, little-endian:
//     uint32  time             node clock, seconds, when the record was closed
//     uint16  battery          mV, 0 if not measured
//     int16   mcu temperature  0.1 degree C, -32768 if not read
//     int8    noise floor min  dBm, -128 if no reading in the hour
//     int8    noise floor avg  dBm, -128 if no reading in the hour
//     uint16  rx packets       in the hour
//     uint16  tx packets       in the hour
//     uint16  tx airtime       in the hour, 0.1 s steps
//     uint32  memory lowest    bytes free at the lowest since boot: the pool on
//                              nRF52, the heap on ESP32
//     uint8   flags            bit 0: the node started during this hour
//                              bit 1: the radio was off at the end of the hour

#pragma once

class Radio;
class LoRaInterface;

namespace history {
	// Loads saved records; call once Reticulum has started
	void begin(Radio* radio, LoRaInterface* lora);
	// Samples and closes records when due; call from loop()
	void loop();

	typedef void (*Print)(const char* fmt, ...);
	// The records as a table, newest first
	void print(Print print);
	// Closes the current hour now, for testing
	void close_now();
}
