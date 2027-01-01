// Unpacks a zlib stream (RFC 1950 and 1951), written for size. The last 32 KB
// of the output are kept, as the stream refers back to them. The checksum at
// the end is not looked at: the image has a SHA-256 of its own.
//
// INFLATE_WINDOW can be less when only the start of the output is wanted.

#include <string.h>

#include "install.h"

#ifndef INFLATE_WINDOW
	#define INFLATE_WINDOW 32768u
#endif
#define WINDOW     INFLATE_WINDOW
#define CODES_MAX  288
#define BITS_MAX   15

typedef struct {
	uint16_t count[BITS_MAX + 1];   // codes of each length
	uint16_t symbol[CODES_MAX];     // in order of code
} Codes;

static struct {
	int (*read)(uint8_t* to, size_t max);
	int (*write)(const uint8_t* data, size_t len);
	uint8_t  in[256];
	int      in_len, in_at;
	uint32_t bits;                  // read but not used yet, lowest first
	unsigned bit_count;
	uint32_t out;                   // bytes put out so far
	int      failed;
	Codes    lengths, distances;
	uint8_t  window[WINDOW];
} z;

static unsigned next_byte(void) {
	if (z.failed) return 0;
	if (z.in_at == z.in_len) {
		z.in_len = z.read(z.in, sizeof(z.in));
		z.in_at = 0;
		if (z.in_len <= 0) { z.in_len = 0; z.failed = 1; return 0; }
	}
	return z.in[z.in_at++];
}

static uint32_t take_bits(unsigned n) {
	while (z.bit_count < n) {
		z.bits |= (uint32_t)next_byte() << z.bit_count;
		z.bit_count += 8;
	}
	uint32_t value = z.bits & ((1u << n) - 1);
	z.bits >>= n;
	z.bit_count -= n;
	return value;
}

static void put(uint8_t byte) {
	z.window[z.out++ % WINDOW] = byte;
	if (z.out % WINDOW == 0 && !z.write(z.window, WINDOW)) z.failed = 1;
}

// Returns 0 if the lengths ask for more codes than there are. A set with codes
// to spare is allowed: one unused is refused when it turns up.
static int make_codes(Codes* codes, const uint8_t* lengths, unsigned n) {
	uint16_t at[BITS_MAX + 1];
	memset(codes->count, 0, sizeof(codes->count));
	for (unsigned i = 0; i < n; i++) codes->count[lengths[i]]++;
	codes->count[0] = 0;
	int left = 1;
	at[0] = at[1] = 0;
	for (unsigned len = 1; len <= BITS_MAX; len++) {
		left = left * 2 - codes->count[len];
		if (left < 0) return 0;
		if (len < BITS_MAX) at[len + 1] = (uint16_t)(at[len] + codes->count[len]);
	}
	for (unsigned i = 0; i < n; i++) if (lengths[i]) codes->symbol[at[lengths[i]]++] = (uint16_t)i;
	return 1;
}

// Codes of one length are consecutive numbers, so counting through the lengths
// finds the symbol without a table of codes
static unsigned take_symbol(const Codes* codes) {
	int code = 0, first = 0, index = 0;
	for (unsigned len = 1; len <= BITS_MAX; len++) {
		code |= (int)take_bits(1);
		int count = codes->count[len];
		if (code - first < count) return codes->symbol[index + code - first];
		index += count;
		first = (first + count) * 2;
		code *= 2;
	}
	z.failed = 1;
	return 0;
}

static void copy_stored(void) {
	z.bits = 0;                     // never holds a whole byte here, see take_bits()
	z.bit_count = 0;
	unsigned len = next_byte();
	len |= next_byte() << 8;
	unsigned inverse = next_byte();
	inverse |= next_byte() << 8;
	if (len != (inverse ^ 0xFFFF)) z.failed = 1;
	while (len-- && !z.failed) put((uint8_t)next_byte());
}

static void unpack_block(void) {
	static const uint16_t LENGTH[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59,
		67, 83, 99, 115, 131, 163, 195, 227, 258 };
	static const uint8_t LENGTH_BITS[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3,
		4, 4, 4, 4, 5, 5, 5, 5, 0 };
	static const uint16_t DISTANCE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385,
		513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
	while (!z.failed) {
		unsigned symbol = take_symbol(&z.lengths);
		if (symbol == 256) return;
		if (symbol < 256) {
			if (!z.failed) put((uint8_t)symbol);
			continue;
		}
		symbol -= 257;
		if (symbol >= 29) { z.failed = 1; return; }
		unsigned len = LENGTH[symbol] + take_bits(LENGTH_BITS[symbol]);
		symbol = take_symbol(&z.distances);
		if (symbol >= 30) { z.failed = 1; return; }
		uint32_t distance = DISTANCE[symbol] + take_bits(symbol < 4 ? 0 : symbol / 2 - 1);
		if (distance > z.out) { z.failed = 1; return; }
		while (len-- && !z.failed) put(z.window[(z.out - distance) % WINDOW]);
	}
}

static int fixed_codes(void) {
	uint8_t lengths[CODES_MAX];
	for (unsigned i = 0; i < CODES_MAX; i++) lengths[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
	make_codes(&z.lengths, lengths, CODES_MAX);
	memset(lengths, 5, 30);
	return make_codes(&z.distances, lengths, 30);
}

static int read_codes(void) {
	static const uint8_t ORDER[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
	uint8_t lengths[286 + 30];
	unsigned literals = take_bits(5) + 257, distances = take_bits(5) + 1, count = take_bits(4) + 4;
	if (literals > 286 || distances > 30) return 0;
	memset(lengths, 0, 19);
	for (unsigned i = 0; i < count; i++) lengths[ORDER[i]] = (uint8_t)take_bits(3);
	if (!make_codes(&z.lengths, lengths, 19)) return 0;
	for (unsigned i = 0; i < literals + distances; ) {
		unsigned symbol = take_symbol(&z.lengths);
		if (z.failed) return 0;
		if (symbol < 16) { lengths[i++] = (uint8_t)symbol; continue; }
		if (symbol == 16 && i == 0) return 0;
		uint8_t value = symbol == 16 ? lengths[i - 1] : 0;
		unsigned times = symbol == 16 ? 3 + take_bits(2) : symbol == 17 ? 3 + take_bits(3) : 11 + take_bits(7);
		if (i + times > literals + distances) return 0;
		while (times--) lengths[i++] = value;
	}
	return lengths[256] && make_codes(&z.lengths, lengths, literals)
		&& make_codes(&z.distances, lengths + literals, distances);
}

int inflate_zlib(int (*read)(uint8_t* to, size_t max), int (*write)(const uint8_t* data, size_t len)) {
	z.read = read;
	z.write = write;
	z.in_len = z.in_at = 0;
	z.bits = 0;
	z.bit_count = 0;
	z.out = 0;
	z.failed = 0;
	unsigned method = next_byte(), flags = next_byte();
	if ((method & 0x0F) != 8 || (method >> 4) > 7 || (flags & 0x20) || (method * 256 + flags) % 31) return 0;
	unsigned last;
	do {
		last = take_bits(1);
		unsigned type = take_bits(2);
		if (type == 0) copy_stored();
		else if (type == 3 || !(type == 1 ? fixed_codes() : read_codes())) z.failed = 1;
		else unpack_block();
	} while (!last && !z.failed);
	if (!z.failed && z.out % WINDOW && !z.write(z.window, z.out % WINDOW)) z.failed = 1;
	return !z.failed;
}
