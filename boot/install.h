#pragma once

#include <stddef.h>
#include <stdint.h>

enum Next {
	START_RRPTR,                    // a complete Rrptr is in place, or nothing was asked of us
	BLUETOOTH_UPDATE                // there is none, and none could be written
};

// Does whatever the update state calls for. Safe to cut short at any point: it
// carries on at the next start.
enum Next install_run(void);

// The pieces, in sha256.c and inflate.c
typedef struct {
	uint32_t state[8];
	uint64_t length;
	uint8_t  block[64];
} Sha256;
void sha256_begin(Sha256* s);
void sha256_add(Sha256* s, const uint8_t* data, size_t len);
void sha256_end(Sha256* s, uint8_t out[32]);

// Unpacks a zlib stream. `read` is as file_read(); `write` takes the output a
// piece at a time and returns 0 to stop. Returns 1 if it all came out.
int inflate_zlib(int (*read)(uint8_t* to, size_t max), int (*write)(const uint8_t* data, size_t len));
