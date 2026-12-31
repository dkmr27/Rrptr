// Storage: the flash filesystem that microReticulum and Rrptr's own settings
// live on, through microStore.
//
// nRF52 boards need external flash (BOARD_HAS_EXT_FLASH): the internal
// filesystem is only 28 KB, too small for microReticulum's tables. There is no
// fallback; if the chip does not mount, the node does not start.

#pragma once

#include <microStore/FileSystem.h>

// Mounts the filesystem; call once before anything reads or writes files.
// Returns false if it could not be mounted, with the reason in storage_error().
bool storage_begin();

// Deletes the packet hashlist earlier versions kept in flash; it is now in RAM only.
void storage_remove_hashlist();

// Asks for the stored paths to be deleted at the next start. False if the
// request could not be written.
bool storage_request_path_purge();
// Deletes the stored paths if that was asked for. Call before Reticulum starts,
// as it keeps the files open.
void storage_purge_paths();

microStore::FileSystem& storage_filesystem();

// Where the files live, for status output, e.g. "W25Q128 16384 KB"
const char* storage_description();
// Why storage_begin() failed, or nullptr
const char* storage_error();
