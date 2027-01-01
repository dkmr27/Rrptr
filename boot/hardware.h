// What the installer needs from the board. hardware.c is the nRF52840's; the
// tests have their own.

#pragma once

#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE   4096u
#define STATE_PAGE  0xF2000u

// Internal flash, as memory
const uint8_t* flash_at(uint32_t address);
void flash_erase(uint32_t page);
void flash_write(uint32_t address, uint32_t word);

// The update's files on the external flash, read from start to end, one at a
// time. The installer never writes to that flash.
enum File { FILE_NEW, FILE_OLD };                  // FILE_NEW is compressed (zlib)
int file_open(enum File file);                     // 1 = opened
int file_read(uint8_t* to, size_t max);            // bytes read, 0 = end, less than 0 = failed
void file_close(void);

void watchdog_start(void);                         // does nothing if it is running
void watchdog_feed(void);

void hardware_end(void);                           // leaves the pins as after a reset
