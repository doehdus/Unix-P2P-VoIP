/*
 * wav.c - WAV (PCM) file input/output
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * How a recording is written:
 *   1. wav_open()  : create the file and write a header with data size 0,
 *                    because the final length is not known yet.
 *   2. wav_write() : append samples to the end with write().
 *   3. wav_close() : lseek() back to offset 0 and rewrite the header
 *                    with the real sizes, then close().
 *
 * See wav.h for the header layout.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "config.h"
#include "wav.h"

// WAV stores every field in little-endian byte order.
// Values are packed byte by byte so the file is correct on any CPU.

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}


static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}


static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}


static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


// write() until every byte is written.
// write() may write fewer bytes than asked, and may fail with EINTR when a
// signal (e.g. Ctrl+C -> SIGINT) arrives, so it is called in a loop.
static int write_all(int fd, const void *buf, size_t len)
{
    const char *data = (const char *)buf;
    size_t total = 0;
    ssize_t result;

    while (total < len)
    {
        result = write(fd, data + total, len - total);

        if (result == -1)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }

        total += (size_t)result;
    }

    return 0;
}


// read() exactly len bytes; returns bytes read (less only at end of file)
static ssize_t read_full(int fd, void *buf, size_t len)
{
    char *data = (char *)buf;
    size_t total = 0;
    ssize_t result;

    while (total < len)
    {
        result = read(fd, data + total, len - total);

        if (result == -1)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }

        if (result == 0)
            break;

        total += (size_t)result;
    }

    return (ssize_t)total;
}


// Build the 44-byte header for data_bytes of PCM data
static void build_header(uint8_t h[WAV_HEADER_BYTES], uint32_t data_bytes)
{
    const uint16_t block_align = CHANNELS * BIT_DEPTH / 8;
    const uint32_t byte_rate = SAMPLE_RATE * block_align;

    memcpy(h, "RIFF", 4);
    put_le32(h + 4, 36 + data_bytes);       // file size - 8
    memcpy(h + 8, "WAVE", 4);

    memcpy(h + 12, "fmt ", 4);
    put_le32(h + 16, 16);                   // fmt chunk size (PCM)
    put_le16(h + 20, 1);                    // audio format 1 = PCM
    put_le16(h + 22, CHANNELS);
    put_le32(h + 24, SAMPLE_RATE);
    put_le32(h + 28, byte_rate);
    put_le16(h + 32, block_align);
    put_le16(h + 34, BIT_DEPTH);

    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
}


// Create a WAV file and write a header with size 0.
// The real sizes are filled in by wav_close().
int wav_open(wav_writer_t *writer, const char *path)
{
    uint8_t header[WAV_HEADER_BYTES];

    // O_CREAT: create if missing, O_TRUNC: start empty if it exists,
    // 0644: rw-r--r-- (owner can write, others can read)
    writer->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    writer->data_bytes = 0;

    if (writer->fd == -1)
    {
        perror("WAV open error");
        return -1;
    }

    build_header(header, 0);

    if (write_all(writer->fd, header, sizeof(header)) == -1)
    {
        perror("WAV header write error");
        close(writer->fd);
        writer->fd = -1;
        return -1;
    }

    return 0;
}


// Append count samples of PCM data
int wav_write(wav_writer_t *writer, const int16_t *samples, size_t count)
{
    uint8_t buf[FRAME_BYTES];
    size_t done = 0;

    if (writer->fd == -1)
        return -1;

    // WAV data is little-endian. Bytes are packed by hand so the file is
    // correct even on a big-endian CPU. Done one frame at a time so the
    // buffer stays small and each frame is one write() call.
    while (done < count)
    {
        size_t n = count - done;
        size_t i;

        if (n > FRAME_SIZE)
            n = FRAME_SIZE;

        for (i = 0; i < n; i++)
            put_le16(buf + i * 2, (uint16_t)samples[done + i]);

        if (write_all(writer->fd, buf, n * 2) == -1)
        {
            perror("WAV data write error");
            return -1;
        }

        writer->data_bytes += (uint32_t)(n * 2);
        done += n;
    }

    return 0;
}


// Append one audio frame (FRAME_SIZE samples)
int wav_write_frame(wav_writer_t *writer, const int16_t *frame)
{
    return wav_write(writer, frame, FRAME_SIZE * CHANNELS);
}


// Rewrite the header in place while recording continues.
// pwrite() writes at the given offset (0) WITHOUT moving the file offset,
// so the next wav_write() still appends at the end of the file.
// (wav_close() uses lseek() instead because the file is closed right after.)
int wav_update_header(wav_writer_t *writer)
{
    uint8_t header[WAV_HEADER_BYTES];
    ssize_t result;

    if (writer->fd == -1)
        return -1;

    build_header(header, writer->data_bytes);

    do
        result = pwrite(writer->fd, header, sizeof(header), 0);
    while (result == -1 && errno == EINTR);

    return result == (ssize_t)sizeof(header) ? 0 : -1;
}


// Go back to the start with lseek(), write the final sizes, close the file
int wav_close(wav_writer_t *writer)
{
    uint8_t header[WAV_HEADER_BYTES];
    int status = 0;

    if (writer->fd == -1)
        return -1;

    build_header(header, writer->data_bytes);

    // The header was written with size 0 in wav_open(). Now that the
    // length is known, move the file offset back to the beginning and
    // overwrite the 44-byte header in place.
    if (lseek(writer->fd, 0, SEEK_SET) == (off_t)-1 ||
        write_all(writer->fd, header, sizeof(header)) == -1)
    {
        perror("WAV header update error");
        status = -1;
    }

    if (close(writer->fd) == -1)
        status = -1;

    writer->fd = -1;
    return status;
}


// Open a WAV file, check its header and move to the start of PCM data.
// Chunks other than "fmt " and "data" (e.g. "LIST") are skipped.
int wav_reader_open(wav_reader_t *reader, const char *path)
{
    uint8_t riff[12];
    uint8_t chunk[8];
    uint8_t fmt[16];
    int have_fmt = 0;
    struct stat st;

    memset(reader, 0, sizeof(*reader));
    reader->fd = open(path, O_RDONLY);

    if (reader->fd == -1)
        return -1;

    if (read_full(reader->fd, riff, 12) != 12 ||
        memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0)
        goto invalid;

    for (;;)
    {
        uint32_t size;

        if (read_full(reader->fd, chunk, 8) != 8)
            goto invalid;

        size = get_le32(chunk + 4);

        if (memcmp(chunk, "fmt ", 4) == 0)
        {
            if (size < 16 || read_full(reader->fd, fmt, 16) != 16)
                goto invalid;

            reader->info.channels = get_le16(fmt + 2);
            reader->info.sample_rate = get_le32(fmt + 4);
            reader->info.bits_per_sample = get_le16(fmt + 14);
            have_fmt = 1;

            // Skip extra fmt bytes (+ pad byte for odd sizes)
            if (lseek(reader->fd, (off_t)(size - 16 + (size & 1)),
                      SEEK_CUR) == (off_t)-1)
                goto invalid;
        }
        else if (memcmp(chunk, "data", 4) == 0)
        {
            off_t here;

            if (!have_fmt)
                goto invalid;

            // A recording that was not closed has size 0 in its header.
            // Use the real file size in that case (or if the header is too big).
            here = lseek(reader->fd, 0, SEEK_CUR);
            if (fstat(reader->fd, &st) == 0 && here != (off_t)-1)
            {
                uint32_t actual = (uint32_t)(st.st_size - here);
                if (size == 0 || size > actual)
                    size = actual;
            }

            reader->info.data_bytes = size;
            reader->remaining = size;
            break;
        }
        else
        {
            if (lseek(reader->fd, (off_t)(size + (size & 1)),
                      SEEK_CUR) == (off_t)-1)
                goto invalid;
        }
    }

    if (reader->info.channels == 0 || reader->info.sample_rate == 0 ||
        reader->info.bits_per_sample == 0)
        goto invalid;

    reader->info.seconds = (double)reader->info.data_bytes /
        ((double)reader->info.sample_rate * reader->info.channels *
         (reader->info.bits_per_sample / 8.0));

    return 0;

invalid:
    close(reader->fd);
    reader->fd = -1;
    errno = EINVAL;
    return -1;
}


// Read up to count 16-bit samples. Returns samples read, 0 at end, -1 on error.
long wav_read(wav_reader_t *reader, int16_t *samples, size_t count)
{
    uint8_t buf[FRAME_BYTES];
    size_t done = 0;

    if (reader->fd == -1 || reader->info.bits_per_sample != 16)
        return -1;

    while (done < count && reader->remaining >= 2)
    {
        size_t n = count - done;
        ssize_t got;
        size_t i;

        if (n > FRAME_SIZE)
            n = FRAME_SIZE;
        if (n * 2 > reader->remaining)
            n = reader->remaining / 2;

        got = read_full(reader->fd, buf, n * 2);
        if (got == -1)
            return -1;

        for (i = 0; i < (size_t)got / 2; i++)
            samples[done + i] = (int16_t)get_le16(buf + i * 2);

        done += (size_t)got / 2;
        reader->remaining -= (uint32_t)got;

        if ((size_t)got < n * 2)
            break;
    }

    return (long)done;
}


void wav_reader_close(wav_reader_t *reader)
{
    if (reader->fd != -1)
        close(reader->fd);
    reader->fd = -1;
}


// Read only the header information
int wav_read_info(const char *path, wav_info_t *info)
{
    wav_reader_t reader;

    if (wav_reader_open(&reader, path) == -1)
        return -1;

    *info = reader.info;
    wav_reader_close(&reader);
    return 0;
}
