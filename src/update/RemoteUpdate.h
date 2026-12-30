// Remote update, stage 1: receives a firmware image over the radio, slowly,
// stores it on the external flash and checks it.
//
// EXPERIMENTAL. Nothing here installs an image or touches the running firmware.
//
// Control goes over remote management, so it is encrypted and only for the
// identities on the `prov` list. The image itself goes in PLAIN packets to
// rrptrupdate.data, which transport never passes on: the sender has to be in
// direct radio range. Each carries a code made with a key from the control
// link, so nobody else can add to the image. Its contents can be read by
// anyone. tools/rrptrupdate.py is the sender.
//
// The image is sent in blocks of 32 chunks. A block is put together in RAM,
// the sender fills its gaps, and it is then added to the file in one write, as
// the flash filesystem can only add to a file cheaply at its end. So the length
// of the file is the progress, and it survives a restart.
//
// All numbers are little-endian.
//
// Control: request /rrptr/update on the remote management destination, with a
// msgpack bin:
//   [version 1][1 = start][size: uint32][SHA-256 32][session 4][key 16]
//   [version 1][2 = status]
//   [version 1][3 = cancel]             deletes the image
// A start with the size and SHA-256 of the image already held carries on with
// it. The response is a msgpack bin:
//   [version 1][result][state][size: uint32][saved: uint32][SHA-256 32]
//
// Packets: [version 1][type][session 4][number], then by type, then the code:
// the first 8 bytes of HMAC-SHA256(key, all before it).
//   1 data    [block: uint16][chunk][up to 216 bytes]
//   2 ask     nothing more; the node answers with a report
//   3 report  [state][block: uint16][chunks held of it: uint32 bitmap]
// A report repeats the number of the packet it answers. Data with 0x80 added to
// its type asks for one too.

#pragma once

#include <microReticulum/Interface.h>

#include "board_config.h"

// Needs room for a whole image besides the node's own files
#ifndef RRPTR_REMOTE_UPDATE
	#define RRPTR_REMOTE_UPDATE BOARD_HAS_EXT_FLASH
#endif

namespace update {
	// Picks up an unfinished image; call once Reticulum has started
	void begin(const RNS::Interface& interface);
	// Sends reports, and checks a finished image a piece at a time; call from loop()
	void loop();
	// Has something to do now: the main loop should not sleep long
	bool busy();

	typedef void (*Print)(const char* fmt, ...);
	void print(Print print);
	// Deletes the image, whether finished or not
	void cancel();
}
