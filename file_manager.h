/*
 * file_manager.h - recording directories and call history
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * Directory layout:
 *   recordings/
 *     2026-11-30/                 one directory per date
 *       session_160300/           one directory per call
 *         tx.wav rx.wav mix.wav info.txt
 */

#ifndef FILE_MANAGER_H
#define FILE_MANAGER_H

#include <stddef.h>
#include "config.h"

#define FM_PATH_MAX 512

// Create a directory and any missing parents (like "mkdir -p")
int fm_mkdirs(const char *path);

// Create a new session directory for one call:
//   <base>/YYYY-MM-DD/session_HHMMSS       (base == NULL uses RECORDING_DIR)
// A suffix _2, _3, ... is added if the name is already taken.
// The created path is copied to out.
int fm_create_session_dir(const char *base, char *out, size_t out_size);

// Print every recorded call under base (date -> session -> files)
// with file size, WAV length and modification time.
// Returns the number of sessions found, or -1 on error.
int fm_print_call_list(const char *base);

// Print detailed information of one file (stat + WAV header if it is a WAV)
int fm_print_file_info(const char *path);

#endif
