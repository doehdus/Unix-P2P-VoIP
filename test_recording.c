/*
 * test_recording.c - standalone test for recording / wav / file_manager / logger
 *
 * Author : Kim Junyeop (recording / file management)
 */

// Standalone test for the recording / file / log modules.
// No microphone, speaker or network is needed: sine waves stand in for voices.
//
//   make test-recording
//
// What it does:
//   1. creates recordings/YYYY-MM-DD/session_HHMMSS/
//   2. forks a "sender" child (440 Hz -> tx.wav) and a "receiver" child
//      (660 Hz -> rx.wav, with 5 "lost" frames filled with silence)
//   3. parent waits, then builds mix.wav and info.txt
//   4. checks the WAV headers / lengths / mixed samples
//   5. time alignment: the "peer" joins 1 s late and pauses 0.5 s;
//      rx.wav must still line up with tx.wav (real-time, takes ~3 s)
//   6. a recording process killed by SIGKILL still leaves a valid header
//   7. prints the call list and file info, writes to logs/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>

#include "config.h"
#include "wav.h"
#include "recording.h"
#include "file_manager.h"
#include "logger.h"

#define TEST_SECONDS 3
#define TEST_FRAMES (SAMPLE_RATE * TEST_SECONDS / FRAME_SIZE)
#define LOST_FROM 20
#define LOST_COUNT 5
#define AMPLITUDE 8000.0

static int failures = 0;

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (cond) { printf("  [PASS] "); }                \
        else { printf("  [FAIL] "); failures++; }         \
        printf(__VA_ARGS__);                              \
        printf("\n");                                     \
    } while (0)


// Sample i of a sine wave (continuous across frames)
static int16_t sine(double freq, long i)
{
    return (int16_t)(AMPLITUDE * sin(2.0 * M_PI * freq * i / SAMPLE_RATE));
}


static void fill_frame(int16_t *frame, double freq, long frame_no)
{
    int i;

    for (i = 0; i < FRAME_SIZE; i++)
        frame[i] = sine(freq, frame_no * FRAME_SIZE + i);
}


// Child process: plays the role of the sender (capture -> tx.wav)
static int child_sender(const char *dir)
{
    int16_t frame[FRAME_SIZE];
    long f;

    if (recording_start(REC_TX, dir) == -1)
        return 1;

    for (f = 0; f < TEST_FRAMES; f++)
    {
        fill_frame(frame, 440.0, f);
        if (recording_write(REC_TX, frame) == -1)
            return 1;
    }

    return recording_stop(REC_TX) == -1;
}


// Child process: plays the role of the receiver (network -> rx.wav).
// Frames LOST_FROM.. are "lost" and replaced with silence, like
// recording_write_silence(REC_RX, receiver.lost - prev_lost) would do.
static int child_receiver(const char *dir)
{
    int16_t frame[FRAME_SIZE];
    long f;

    if (recording_start(REC_RX, dir) == -1)
        return 1;

    for (f = 0; f < TEST_FRAMES; f++)
    {
        if (f == LOST_FROM)
        {
            LOG_WARN("NET", "simulated loss of %d frames", LOST_COUNT);
            recording_write_silence(REC_RX, LOST_COUNT);
            f += LOST_COUNT - 1;
            continue;
        }

        fill_frame(frame, 660.0, f);
        if (recording_write(REC_RX, frame) == -1)
            return 1;
    }

    return recording_stop(REC_RX) == -1;
}


// ---- Time alignment test (real time) ----------------------------------

#define LATE_FRAMES  31          // peer joins ~1 s late
#define PAUSE_FROM   50
#define PAUSE_FRAMES 16          // peer pauses ~0.5 s

static struct timespec t0;      // set in the parent, inherited by children


// Sleep until frame f is "due" (t0 + f * frame duration)
static void wait_frame_time(long f)
{
    struct timespec now;
    double due = (double)f * FRAME_SIZE / SAMPLE_RATE;
    double elapsed;

    for (;;)
    {
        struct timespec ts;

        clock_gettime(CLOCK_MONOTONIC, &now);
        elapsed = (double)(now.tv_sec - t0.tv_sec) +
                  (double)(now.tv_nsec - t0.tv_nsec) / 1e9;
        if (elapsed >= due)
            return;

        ts.tv_sec = 0;
        ts.tv_nsec = (long)((due - elapsed) * 1e9);
        if (ts.tv_nsec > 999999999L)
            ts.tv_nsec = 999999999L;
        nanosleep(&ts, NULL);
    }
}


static int is_missing(long f)
{
    return f < LATE_FRAMES || (f >= PAUSE_FROM && f < PAUSE_FROM + PAUSE_FRAMES);
}


// Sender in real time: one frame every 32 ms from the call start
static int child_sender_rt(const char *dir)
{
    int16_t frame[FRAME_SIZE];
    long f;

    if (recording_start(REC_TX, dir) == -1)
        return 1;

    for (f = 0; f < TEST_FRAMES; f++)
    {
        wait_frame_time(f);
        fill_frame(frame, 440.0, f);
        if (recording_write(REC_TX, frame) == -1)
            return 1;
    }

    return recording_stop(REC_TX) == -1;
}


// Receiver in real time: nothing arrives for the first second and during
// a 0.5 s pause. recording_write_silence() is NOT called; the gaps must be
// filled by the time alignment in recording_write().
static int child_receiver_rt(const char *dir)
{
    int16_t frame[FRAME_SIZE];
    long f;

    if (recording_start(REC_RX, dir) == -1)
        return 1;

    for (f = 0; f < TEST_FRAMES; f++)
    {
        wait_frame_time(f);
        if (is_missing(f))
            continue;

        fill_frame(frame, 660.0, f);
        if (recording_write(REC_RX, frame) == -1)
            return 1;
    }

    return recording_stop(REC_RX) == -1;
}


// Records 40 frames, then kills itself with SIGKILL (no recording_stop)
static int child_killed(const char *dir)
{
    int16_t frame[FRAME_SIZE];
    long f;

    recording_start(REC_TX, dir);
    for (f = 0; f < 40; f++)
    {
        fill_frame(frame, 440.0, f);
        recording_write(REC_TX, frame);
    }

    kill(getpid(), SIGKILL);
    return 1;
}


static pid_t spawn(int (*fn)(const char *), const char *dir)
{
    pid_t pid = fork();

    if (pid == 0)
        _exit(fn(dir));

    return pid;
}


static int wait_ok(pid_t pid)
{
    int status;

    if (pid == -1 || waitpid(pid, &status, 0) == -1)
        return 0;

    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}


static void check_format(const char *path, double expect_seconds)
{
    wav_info_t info;
    int ok = (wav_read_info(path, &info) == 0);

    CHECK(ok && info.sample_rate == SAMPLE_RATE && info.channels == CHANNELS &&
          info.bits_per_sample == BIT_DEPTH,
          "%s header: %u Hz, %u ch, %u bit", path,
          ok ? (unsigned)info.sample_rate : 0, ok ? (unsigned)info.channels : 0,
          ok ? (unsigned)info.bits_per_sample : 0);

    CHECK(ok && fabs(info.seconds - expect_seconds) < 0.001,
          "%s length: %.3f s (expected %.3f s)", path,
          ok ? info.seconds : -1.0, expect_seconds);
}


int main(void)
{
    char dir[FM_PATH_MAX];
    char path[FM_PATH_MAX + 16];
    const double seconds = (double)TEST_FRAMES * FRAME_SIZE / SAMPLE_RATE;
    pid_t tx_pid;
    pid_t rx_pid;
    struct stat st;

    // 1. Log + session directory (in the parent, before fork)
    printf("== 1. Log and session directory\n");
    CHECK(log_open(NULL) == 0, "log opened in %s/", LOG_DIR);
    log_set_echo(0);
    LOG_INFO("TEST", "test_recording started");

    CHECK(fm_create_session_dir(NULL, dir, sizeof(dir)) == 0,
          "session directory: %s", dir);

    // 2. Record TX and RX in two child processes
    printf("== 2. Recording in two processes (%d frames each)\n", TEST_FRAMES);
    tx_pid = spawn(child_sender, dir);
    rx_pid = spawn(child_receiver, dir);
    CHECK(wait_ok(tx_pid), "sender child (pid %d) exited normally", (int)tx_pid);
    CHECK(wait_ok(rx_pid), "receiver child (pid %d) exited normally", (int)rx_pid);

    // 3. Mix + summary in the parent
    printf("== 3. Finalize (mix.wav, info.txt)\n");
    CHECK(recording_finalize(dir, "127.0.0.1 (test)") == 0, "finalize");

    // 4. Verify files
    printf("== 4. Verify\n");
    snprintf(path, sizeof(path), "%s/%s", dir, REC_TX_FILE);
    check_format(path, seconds);
    snprintf(path, sizeof(path), "%s/%s", dir, REC_RX_FILE);
    check_format(path, seconds);
    snprintf(path, sizeof(path), "%s/%s", dir, REC_MIX_FILE);
    check_format(path, seconds);

    // mix = tx + rx, and silence where rx was lost
    {
        wav_reader_t r;
        int16_t buf[FRAME_SIZE];
        long f;
        int mix_ok = 1;
        int lost_ok = 1;

        if (wav_reader_open(&r, path) == 0)
        {
            for (f = 0; f < TEST_FRAMES; f++)
            {
                int i;
                int lost = (f >= LOST_FROM && f < LOST_FROM + LOST_COUNT);

                if (wav_read(&r, buf, FRAME_SIZE) != FRAME_SIZE)
                {
                    mix_ok = 0;
                    break;
                }

                for (i = 0; i < FRAME_SIZE; i++)
                {
                    long n = f * FRAME_SIZE + i;
                    int expect = sine(440.0, n) + (lost ? 0 : sine(660.0, n));

                    if (buf[i] != expect)
                    {
                        if (lost)
                            lost_ok = 0;
                        else
                            mix_ok = 0;
                    }
                }
            }
            wav_reader_close(&r);
        }
        else
        {
            mix_ok = lost_ok = 0;
        }

        CHECK(mix_ok, "mix.wav samples == tx + rx");
        CHECK(lost_ok, "lost frames %d-%d are silent in rx (mix == tx only)",
              LOST_FROM, LOST_FROM + LOST_COUNT - 1);
    }

    snprintf(path, sizeof(path), "%s/%s", dir, REC_INFO_FILE);
    CHECK(stat(path, &st) == 0 && st.st_size > 0, "%s written", path);
    CHECK(wav_read_info(path, &(wav_info_t){0}) == -1,
          "non-WAV file is rejected by wav_read_info");

    // A recording that was killed before wav_close() still reads back
    {
        wav_writer_t w;
        int16_t frame[FRAME_SIZE];
        wav_info_t info;

        snprintf(path, sizeof(path), "%s/crash.wav", dir);
        fill_frame(frame, 440.0, 0);
        wav_open(&w, path);
        wav_write_frame(&w, frame);
        wav_write_frame(&w, frame);
        close(w.fd);    // simulate a crash: header still says 0 bytes

        CHECK(wav_read_info(path, &info) == 0 &&
              info.data_bytes == 2 * FRAME_BYTES,
              "unclosed WAV is recovered from file size (%u bytes)",
              (unsigned)info.data_bytes);
        unlink(path);
    }

    // 5. Time alignment
    printf("== 5. Time alignment (peer joins 1 s late, pauses 0.5 s; ~3 s)\n");
    {
        char dir2[FM_PATH_MAX];
        wav_reader_t r;
        int16_t buf[FRAME_SIZE];
        int16_t want[FRAME_SIZE];
        long f;
        int silent_ok = 1;
        int aligned = 0;
        int received = 0;

        CHECK(fm_create_session_dir(NULL, dir2, sizeof(dir2)) == 0,
              "second session directory: %s", dir2);

        clock_gettime(CLOCK_MONOTONIC, &t0);
        recording_set_call_start();

        tx_pid = spawn(child_sender_rt, dir2);
        rx_pid = spawn(child_receiver_rt, dir2);
        CHECK(wait_ok(tx_pid) && wait_ok(rx_pid), "real-time children exited normally");
        recording_finalize(dir2, "late peer (test)");

        snprintf(path, sizeof(path), "%s/%s", dir2, REC_RX_FILE);
        if (wav_reader_open(&r, path) == 0)
        {
            for (f = 0; f < TEST_FRAMES; f++)
            {
                int i;
                int zero = 1;

                if (wav_read(&r, buf, FRAME_SIZE) != FRAME_SIZE)
                    break;

                for (i = 0; i < FRAME_SIZE; i++)
                    if (buf[i] != 0)
                        zero = 0;

                if (is_missing(f))
                {
                    if (!zero)
                        silent_ok = 0;
                    continue;
                }

                received++;
                fill_frame(want, 660.0, f);
                if (memcmp(buf, want, sizeof(want)) == 0)
                    aligned++;
            }
            wav_reader_close(&r);
        }

        CHECK(silent_ok, "rx.wav is silent while the peer was absent");
        // Allow a couple of frames of scheduling delay on a busy machine
        CHECK(received > 0 && aligned >= received - 2,
              "rx frames at the same time position as sent: %d / %d",
              aligned, received);

        // 6. Killed process: header refreshed every REC_HEADER_SYNC_FRAMES
        printf("== 6. Recording process killed by SIGKILL\n");
        {
            char dir3[FM_PATH_MAX];
            uint8_t h[WAV_HEADER_BYTES];
            uint32_t data_size = 0;
            int fd;

            fm_create_session_dir(NULL, dir3, sizeof(dir3));
            recording_set_call_start();
            tx_pid = spawn(child_killed, dir3);
            waitpid(tx_pid, NULL, 0);

            // Read the raw header bytes (no file size recovery)
            snprintf(path, sizeof(path), "%s/%s", dir3, REC_TX_FILE);
            fd = open(path, O_RDONLY);
            if (fd != -1 && read(fd, h, sizeof(h)) == (ssize_t)sizeof(h))
                data_size = (uint32_t)h[40] | ((uint32_t)h[41] << 8) |
                            ((uint32_t)h[42] << 16) | ((uint32_t)h[43] << 24);
            if (fd != -1)
                close(fd);

            CHECK(data_size == (uint32_t)REC_HEADER_SYNC_FRAMES * FRAME_BYTES,
                  "header written before the kill: %u bytes (%d frames)",
                  (unsigned)data_size, REC_HEADER_SYNC_FRAMES);
        }
    }

    // 7. Listing and file info
    printf("== 7. Call list\n");
    CHECK(fm_print_call_list(NULL) >= 1, "call list shows the session");

    printf("== 8. File info\n");
    snprintf(path, sizeof(path), "%s/%s", dir, REC_MIX_FILE);
    fm_print_file_info(path);

    LOG_INFO("TEST", "test_recording finished, %d failure(s)", failures);
    log_close();

    printf("\n%s (%d failure(s))\n", failures ? "TEST FAILED" : "ALL TESTS PASSED",
           failures);
    printf("Listen: %s/mix.wav  (macOS: afplay, Ubuntu: aplay)\n", dir);
    return failures ? 1 : 0;
}
