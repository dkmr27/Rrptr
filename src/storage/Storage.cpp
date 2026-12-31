#include "storage/Storage.h"

#include <Arduino.h>
#include "log/Log.h"
#include <microReticulum/Transport.h>

#include "board_config.h"

#if defined(RRPTR_MCU_NRF52)
	#if !BOARD_HAS_EXT_FLASH
		#error "nRF52 boards need external flash: internal flash (28 KB) is too small for microReticulum"
	#endif
	#include <microStore/Adapters/FlashFSFileSystem.h>
#elif defined(RRPTR_MCU_ESP32)
	#include <LittleFS.h>
	#include <microStore/Adapters/PosixFileSystem.h>
#endif

static microStore::FileSystem filesystem;
static char description[32] = "none";
static const char* error = nullptr;

bool storage_begin() {
#if BOARD_HAS_EXT_FLASH
	// BOARD_FLASH_DEVICE names a chip definition from microStore (e.g. W25Q128).
	// The chip is on the board's default SPI bus.
	static const SPIFlash_Device_t device = BOARD_FLASH_DEVICE;
	filesystem = microStore::Adapters::FlashFSFileSystem(&device, BOARD_FLASH_CS);
	if (!filesystem.init()) {
		error = BOARD_FLASH_NAME " flash not found or not mountable, check its wiring and power";
		R_ERROR("Storage: %s", error);
		return false;
	}
	snprintf(description, sizeof(description), "%s %lu KB",
		BOARD_FLASH_NAME, (unsigned long)(device.total_size / 1024));

	// Far more room than the compiled-in defaults assume: keep a larger path table.
	// Not as large as on the ESP32: each path takes pool memory. 500 ran a busy
	// node's pool out (microReticulum then resets the board), and 300 still left
	// it only about 7 KB free.
	RNS::Transport::path_table_maxsize(250);
	RNS::Transport::path_store_segment_size(24576);
	RNS::Transport::path_store_segment_count(8);

	R_INFO("Storage: %s", description);
	return true;
#elif defined(RRPTR_MCU_ESP32)
	// LittleFS on the MCU's own flash, in the partition table's data partition.
	// The POSIX adapter mounts it at an empty base path, making it the default
	// file system, so microReticulum's relative paths ("./config") work; the
	// Arduino LittleFS API would need every path to start with "/".
	filesystem = microStore::Adapters::PosixFileSystem();
	if (!filesystem.init()) {
		error = "internal flash file system could not be mounted";
		R_ERROR("Storage: %s", error);
		return false;
	}
	snprintf(description, sizeof(description), "LittleFS %lu KB",
		(unsigned long)(LittleFS.totalBytes() / 1024));

	RNS::Transport::path_table_maxsize(500);
	RNS::Transport::path_store_segment_size(24576);
	RNS::Transport::path_store_segment_count(8);

	R_INFO("Storage: %s", description);
	return true;
#else
	error = "no storage configured for this board";
	return false;
#endif
}

void storage_remove_hashlist() {
	static const char* const FILES[] = { "./hashlist_store/seg0.dat", "./hashlist_store/seg1.dat",
		"./hashlist_store/journal.dat", "./hashlist_store/compact.tmp", "./hashlist_store/index.dat" };
	for (const char* file : FILES) {
		if (filesystem.exists(file)) filesystem.remove(file);
	}
}

static const char PURGE_MARKER[] = "./purge_paths";

bool storage_request_path_purge() {
	microStore::File file = filesystem.open(PURGE_MARKER, microStore::File::ModeWrite, true);
	if (!file) return false;
	bool written = file.write("1") == 1;
	file.close();
	return written && filesystem.exists(PURGE_MARKER);
}

void storage_purge_paths() {
	if (!filesystem.exists(PURGE_MARKER)) return;
	char path[40];
	bool ok = true;
	auto remove = [&](const char* name) {
		snprintf(path, sizeof(path), "./path_store/%s", name);
		if (filesystem.exists(path) && !filesystem.remove(path)) ok = false;
	};
	// The index first: without it the store never points at a missing segment
	remove("index.dat");
	remove("journal.dat");
	remove("compact.tmp");
	for (unsigned i = 0; i < RNS::Transport::path_store_segment_count(); i++) {
		char name[16];
		snprintf(name, sizeof(name), "seg%u.dat", i);
		remove(name);
	}
	// The marker last, so a power cut part way through starts this again
	filesystem.remove(PURGE_MARKER);
	if (ok) R_INFO("Storage: stored paths deleted");
	else R_ERROR("Storage: some stored paths could not be deleted");
}

microStore::FileSystem& storage_filesystem() { return filesystem; }
const char* storage_description() { return description; }
const char* storage_error() { return error; }
