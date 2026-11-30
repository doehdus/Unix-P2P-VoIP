/*
 * wav.h - WAV (PCM) file input/output
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * Writes and reads 16-bit PCM WAV files in the format defined in config.h
 * (SAMPLE_RATE, CHANNELS, BIT_DEPTH). Only POSIX system calls are used:
 * open(), read(), write(), lseek(), fstat(), close().
 *
 * WAV header layout (44 bytes, all numbers little-endian):
 *   offset size field
 *    0     4    "RIFF"
 *    4     4    file size - 8           (= 36 + data size)
 *    8     4    "WAVE"
 *   12     4    "fmt "
 *   16     4    16                      (fmt chunk size for PCM)
 *   20     2    1                       (audio format: PCM)
 *   22     2    channels
 *   24     4    sample rate
 *   28     4    byte rate               (= rate * channels * bits / 8)
 *   32     2    block align             (= channels * bits / 8)
 *   34     2    bits per sample
 *   36     4    "data"
 *   40     4    data size               (PCM bytes that follow)
 *   44     ...  PCM samples
 *
 * Main functions
 *   wav_open / wav_write_frame / wav_close   record a file
 *   wav_reader_open / wav_read / ..._close   read samples back
 *   wav_read_info                            header information only
 */

#ifndef WAV_H
#define WAV_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

// Canonical PCM WAV header size (RIFF + fmt + data chunk headers)
#define WAV_HEADER_BYTES 44

// Format information read from a WAV file header
typedef struct
{
    uint16_t channels;
    uint32_t sample_rate;
    uint16_t bits_per_sample;
    uint32_t data_bytes;      // size of the PCM data chunk
    double seconds;           // playback length
} wav_info_t;

// Writer state: one open WAV file being recorded
typedef struct
{
    int fd;
    uint32_t data_bytes;      // PCM bytes written so far
} wav_writer_t;

// Reader state: one open WAV file positioned at its PCM data
typedef struct
{
    int fd;
    wav_info_t info;
    uint32_t remaining;       // PCM bytes not read yet
} wav_reader_t;

// Writer (format comes from config.h: SAMPLE_RATE, CHANNELS, BIT_DEPTH)
int wav_open(wav_writer_t *writer, const char *path);
int wav_write(wav_writer_t *writer, const int16_t *samples, size_t count);
int wav_write_frame(wav_writer_t *writer, const int16_t *frame);
int wav_close(wav_writer_t *writer);

// Rewrite the header with the sizes written so far, without closing.
// Called periodically so a recording killed by SIGKILL/crash is still
// a valid WAV file up to the last update.
int wav_update_header(wav_writer_t *writer);

// Reader
int wav_reader_open(wav_reader_t *reader, const char *path);
long wav_read(wav_reader_t *reader, int16_t *samples, size_t count);
void wav_reader_close(wav_reader_t *reader);

// Read only the header information of a WAV file
int wav_read_info(const char *path, wav_info_t *info);

#endif
