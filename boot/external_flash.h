// The external flash chip, read only

#pragma once

#include <stdint.h>

#ifndef EXTERNAL_SIZE
	#define EXTERNAL_SIZE (16u * 1024 * 1024)
#endif

int external_begin(void);           // 1 = the chip answers
int external_read(uint32_t address, uint8_t* to, uint32_t len);
