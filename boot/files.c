// The update's files on the external flash, through LittleFS: the same code and
// settings as Rrptr's (Adafruit SPIFlash, FlashFileSystem.cpp), but refusing to
// write.

#include "hardware.h"

#include <string.h>

#include "external_flash.h"
#include "lfs.h"

#define BLOCK_LEN  4096u
#define READ_LEN   256u
#define LOOKAHEAD  128u

// Wrong data from a failing chip can send LittleFS round in circles, or to a
// block that is not there. Its own checks for that would stop the board, so they
// are compiled out (LFS_NO_ASSERT), and reading fails instead: for a block out
// of range, and after far more reads than any file needs.
#define READS_MAX  (16 * 1024 * 1024 / READ_LEN)
static uint32_t reads_left;

static int dev_read(const struct lfs_config* c, lfs_block_t block, lfs_off_t off, void* to, lfs_size_t len) {
	if (block >= c->block_count || off > BLOCK_LEN || len > BLOCK_LEN - off || !reads_left) return LFS_ERR_IO;
	reads_left--;
	return external_read(block * BLOCK_LEN + off, (uint8_t*)to, len) ? 0 : LFS_ERR_IO;
}
static int dev_prog(const struct lfs_config* c, lfs_block_t block, lfs_off_t off, const void* from, lfs_size_t len) {
	(void)c; (void)block; (void)off; (void)from; (void)len;
	return LFS_ERR_IO;
}
static int dev_erase(const struct lfs_config* c, lfs_block_t block) { (void)c; (void)block; return LFS_ERR_IO; }
static int dev_sync(const struct lfs_config* c) { (void)c; return 0; }

static uint32_t read_buffer[READ_LEN / 4], prog_buffer[READ_LEN / 4], file_buffer[READ_LEN / 4];
static uint32_t lookahead_buffer[LOOKAHEAD / 32];
static struct lfs_config config;
static lfs_t lfs;
static lfs_file_t lfs_file;

int file_open(enum File file) {
	if (!external_begin()) return 0;
	memset(&config, 0, sizeof(config));
	config.read = dev_read;
	config.prog = dev_prog;
	config.erase = dev_erase;
	config.sync = dev_sync;
	config.read_size = config.prog_size = READ_LEN;
	config.block_size = BLOCK_LEN;
	config.block_count = EXTERNAL_SIZE / BLOCK_LEN;
	config.lookahead = LOOKAHEAD;
	config.read_buffer = read_buffer;
	config.prog_buffer = prog_buffer;
	config.lookahead_buffer = lookahead_buffer;
	config.file_buffer = file_buffer;
	reads_left = READS_MAX;
	if (lfs_mount(&lfs, &config)) return 0;
	return !lfs_file_open(&lfs, &lfs_file, file == FILE_NEW ? "/update.bin" : "/old.bin", LFS_O_RDONLY);
}

int file_read(uint8_t* to, size_t max) { return (int)lfs_file_read(&lfs, &lfs_file, to, (lfs_size_t)max); }

void file_close(void) { lfs_file_close(&lfs, &lfs_file); }
