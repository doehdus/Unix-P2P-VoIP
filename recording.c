/*
 * recording.c - call recording (TX / RX / mixed)
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * Design
 *   The sender and receiver are separate processes created by fork(), so
 *   they do not share memory. Instead of synchronising writes to one file
 *   (which would need shared memory + semaphores), each process writes its
 *   own WAV file, and the parent mixes them after waitpid(). No locking is
 *   needed because no two processes ever write the same file.
 *
 * Main functions
 *   recording_start / recording_write / recording_stop   per stream
 *   recording_write_silence                              fill lost frames
 *   recording_mix                                        tx + rx -> mix
 *   recording_finalize                                   mix.wav + info.txt
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#include "config.h"
#include "recording.h"
#include "wav.h"
#include "logger.h"

#define REC_PATH_MAX 512

// One writer per stream. After fork() each process has its own copy,
// so the sender only uses REC_TX and the receiver only uses REC_RX.
static wav_writer_t writers[2] = { { -1, 0 }, { -1, 0 } };
static uint32_t frame_counts[2];

// Call start time (CLOCK_MONOTONIC: not affected by clock changes).
// Set in the parent before fork(); copied into each child.
static struct timespec call_start;
static int call_start_set = 0;

static const char *stream_files[2] = { REC_TX_FILE, REC_RX_FILE };
static const char *stream_names[2] = { "TX", "RX" };


static int valid_stream(rec_stream_t stream)
{
    return stream == REC_TX || stream == REC_RX;
}


// dir + "/" + name; returns -1 if the result does not fit
static int join_path(char *out, size_t size, const char *dir, const char *name)
{
    int n = snprintf(out, size, "%s/%s", dir, name);

    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}


int recording_start(rec_stream_t stream, const char *session_dir)
{
    char path[REC_PATH_MAX];

    if (!valid_stream(stream) || session_dir == NULL)
        return -1;

    if (writers[stream].fd != -1)
        recording_stop(stream);

    if (join_path(path, sizeof(path), session_dir, stream_files[stream]) == -1)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (wav_open(&writers[stream], path) == -1)
    {
        LOG_ERROR("REC", "Cannot open %s: %s", path, strerror(errno));
        return -1;
    }

    frame_counts[stream] = 0;
    LOG_INFO("REC", "%s recording started: %s", stream_names[stream], path);
    return 0;
}


void recording_set_call_start(void)
{
    clock_gettime(CLOCK_MONOTONIC, &call_start);
    call_start_set = 1;
}


// Frames that should exist by now if audio had been recorded
// continuously since the call started
static uint32_t frames_since_call_start(void)
{
    struct timespec now;
    double elapsed;

    clock_gettime(CLOCK_MONOTONIC, &now);
    elapsed = (double)(now.tv_sec - call_start.tv_sec) +
              (double)(now.tv_nsec - call_start.tv_nsec) / 1e9;

    if (elapsed <= 0.0)
        return 0;

    return (uint32_t)(elapsed * SAMPLE_RATE / FRAME_SIZE);
}


// Write one frame and count it (no time check).
// Every REC_HEADER_SYNC_FRAMES the WAV header is refreshed.
static int write_frame_raw(rec_stream_t stream, const int16_t *frame)
{
    if (wav_write_frame(&writers[stream], frame) == -1)
    {
        LOG_ERROR("REC", "%s write error: %s",
                  stream_names[stream], strerror(errno));
        return -1;
    }

    frame_counts[stream]++;

    if (frame_counts[stream] % REC_HEADER_SYNC_FRAMES == 0)
        wav_update_header(&writers[stream]);

    return 0;
}


static const int16_t silence_frame[FRAME_SIZE * CHANNELS];   // all zero


int recording_write(rec_stream_t stream, const int16_t *frame)
{
    if (!valid_stream(stream) || writers[stream].fd == -1)
        return 0;

    // Fill a time gap with silence before this frame.
    // A small gap (< slack) is normal network jitter and is ignored;
    // otherwise rx would drift later every time packets arrive in a burst.
    if (call_start_set)
    {
        uint32_t expected = frames_since_call_start();

        if (expected > frame_counts[stream] + REC_SYNC_SLACK_FRAMES)
        {
            uint32_t gap = expected - frame_counts[stream];

            LOG_DEBUG("REC", "%s time gap: %u silent frames",
                      stream_names[stream], (unsigned)gap);

            while (gap-- > 0)
            {
                if (write_frame_raw(stream, silence_frame) == -1)
                    return -1;
            }
        }
    }

    return write_frame_raw(stream, frame);
}


// Lost packets are dropped by the receiver, so rx.wav would become shorter
// than tx.wav and the mix would drift out of sync. Writing silence for each
// lost frame keeps both files on the same time line.
//
// With recording_set_call_start() long gaps are filled automatically, so
// this is only needed for short losses (fewer than REC_SYNC_SLACK_FRAMES).
int recording_write_silence(rec_stream_t stream, uint32_t frames)
{
    uint32_t i;

    if (!valid_stream(stream) || writers[stream].fd == -1)
        return 0;

    for (i = 0; i < frames; i++)
    {
        if (write_frame_raw(stream, silence_frame) == -1)
            return -1;
    }

    return 0;
}


uint32_t recording_frames(rec_stream_t stream)
{
    return valid_stream(stream) ? frame_counts[stream] : 0;
}


int recording_stop(rec_stream_t stream)
{
    int result;

    if (!valid_stream(stream) || writers[stream].fd == -1)
        return 0;

    result = wav_close(&writers[stream]);

    LOG_INFO("REC", "%s recording stopped: %u frames (%.1f s)",
             stream_names[stream], (unsigned)frame_counts[stream],
             (double)frame_counts[stream] * FRAME_SIZE / SAMPLE_RATE);

    return result;
}


// Add two samples and clip to the 16-bit range.
// The sum is computed in 32 bits first; without clipping, a value above
// 32767 would wrap around to a negative number and make a loud click.
static int16_t mix_sample(int16_t a, int16_t b)
{
    int32_t sum = (int32_t)a + (int32_t)b;

    if (sum > INT16_MAX)
        sum = INT16_MAX;
    else if (sum < INT16_MIN)
        sum = INT16_MIN;

    return (int16_t)sum;
}


int recording_mix(const char *tx_path, const char *rx_path,
                  const char *out_path)
{
    wav_reader_t tx;
    wav_reader_t rx;
    wav_writer_t out;
    int16_t a[FRAME_SIZE * CHANNELS];
    int16_t b[FRAME_SIZE * CHANNELS];
    int16_t m[FRAME_SIZE * CHANNELS];
    int have_tx;
    int have_rx;
    int status = 0;

    have_tx = (wav_reader_open(&tx, tx_path) == 0);
    have_rx = (wav_reader_open(&rx, rx_path) == 0);

    if (!have_tx && !have_rx)
    {
        LOG_WARN("REC", "Nothing to mix: %s, %s", tx_path, rx_path);
        return -1;
    }

    // Only files in our own format can be mixed sample by sample
    if ((have_tx && (tx.info.sample_rate != SAMPLE_RATE ||
                     tx.info.channels != CHANNELS ||
                     tx.info.bits_per_sample != BIT_DEPTH)) ||
        (have_rx && (rx.info.sample_rate != SAMPLE_RATE ||
                     rx.info.channels != CHANNELS ||
                     rx.info.bits_per_sample != BIT_DEPTH)))
    {
        LOG_ERROR("REC", "Mix failed: input format differs from config.h");
        status = -1;
        goto done;
    }

    if (wav_open(&out, out_path) == -1)
    {
        status = -1;
        goto done;
    }

    for (;;)
    {
        long na = have_tx ? wav_read(&tx, a, FRAME_SIZE * CHANNELS) : 0;
        long nb = have_rx ? wav_read(&rx, b, FRAME_SIZE * CHANNELS) : 0;
        long n;
        long i;

        if (na < 0 || nb < 0)
        {
            status = -1;
            break;
        }

        n = na > nb ? na : nb;
        if (n == 0)
            break;

        // Pad the shorter input with silence
        for (i = 0; i < n; i++)
            m[i] = mix_sample(i < na ? a[i] : 0, i < nb ? b[i] : 0);

        if (wav_write(&out, m, (size_t)n) == -1)
        {
            status = -1;
            break;
        }
    }

    if (wav_close(&out) == -1)
        status = -1;

done:
    if (have_tx)
        wav_reader_close(&tx);
    if (have_rx)
        wav_reader_close(&rx);

    if (status == 0)
        LOG_INFO("REC", "Mixed recording saved: %s", out_path);

    return status;
}


// Length of a WAV file in seconds, or -1 if it cannot be read
static double wav_seconds(const char *path)
{
    wav_info_t info;

    return wav_read_info(path, &info) == 0 ? info.seconds : -1.0;
}


int recording_finalize(const char *session_dir, const char *peer)
{
    char tx_path[REC_PATH_MAX];
    char rx_path[REC_PATH_MAX];
    char mix_path[REC_PATH_MAX];
    char info_path[REC_PATH_MAX];
    char text[1024];
    char when[32];
    time_t now = time(NULL);
    struct tm tm_now;
    int fd;
    int len;
    int status;

    if (join_path(tx_path, sizeof(tx_path), session_dir, REC_TX_FILE) == -1 ||
        join_path(rx_path, sizeof(rx_path), session_dir, REC_RX_FILE) == -1 ||
        join_path(mix_path, sizeof(mix_path), session_dir, REC_MIX_FILE) == -1 ||
        join_path(info_path, sizeof(info_path), session_dir, REC_INFO_FILE) == -1)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    status = recording_mix(tx_path, rx_path, mix_path);

    // Call summary, written with open()/write()
    localtime_r(&now, &tm_now);
    strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm_now);

    len = snprintf(text, sizeof(text),
                   "session   : %s\n"
                   "peer      : %s\n"
                   "ended     : %s\n"
                   "format    : %d Hz, %d ch, %d bit\n"
                   "tx.wav    : %.1f s\n"
                   "rx.wav    : %.1f s\n"
                   "mix.wav   : %.1f s\n",
                   session_dir, peer ? peer : "-", when,
                   SAMPLE_RATE, CHANNELS, BIT_DEPTH,
                   wav_seconds(tx_path), wav_seconds(rx_path),
                   wav_seconds(mix_path));

    if (len >= (int)sizeof(text))
        len = (int)sizeof(text) - 1;

    fd = open(info_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd == -1 || write(fd, text, (size_t)len) != len)
    {
        LOG_ERROR("REC", "Cannot write %s: %s", info_path, strerror(errno));
        status = -1;
    }

    if (fd != -1)
        close(fd);

    LOG_INFO("REC", "Session finalized: %s (peer %s)",
             session_dir, peer ? peer : "-");

    return status;
}
