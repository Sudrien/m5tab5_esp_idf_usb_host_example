/*
 * Shared directory listing helper.
 *
 * SPDX-License-Identifier: MIT
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* Log every entry in one directory, with sizes. Used by both the USB
 * mass storage path and the SD card path, which mount ordinary FAT
 * volumes through the same VFS and so read identically. */
void fs_list_directory(const char *tag, const char *path);

#ifdef __cplusplus
}
#endif
