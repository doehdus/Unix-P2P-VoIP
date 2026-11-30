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
//   5. prints the call list and file info, writes to logs/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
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

    // 5. Listing and file info
    printf("== 5. Call list\n");
    CHECK(fm_print_call_list(NULL) >= 1, "call list shows the session");

    printf("== 6. File info\n");
    snprintf(path, sizeof(path), "%s/%s", dir, REC_MIX_FILE);
    fm_print_file_info(path);

    LOG_INFO("TEST", "test_recording finished, %d failure(s)", failures);
    log_close();

    printf("\n%s (%d failure(s))\n", failures ? "TEST FAILED" : "ALL TESTS PASSED",
           failures);
    printf("Listen: %s/mix.wav  (macOS: afplay, Ubuntu: aplay)\n", dir);
    return failures ? 1 : 0;
}
