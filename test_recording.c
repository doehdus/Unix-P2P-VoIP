/*
 * test_recording.c - 녹음 / wav / file_manager / logger 모듈 단독 테스트
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 */

// 녹음·파일·로그 모듈을 따로 떼어 시험하는 프로그램.
// 마이크, 스피커, 네트워크가 필요 없다: 목소리 대신 사인파를 쓴다.
//
//   make test-recording
//
// 하는 일:
//   1. recordings/YYYY-MM-DD/session_HHMMSS/ 생성
//   2. "송신" 자식(440Hz → tx.wav)과 "수신" 자식(660Hz → rx.wav,
//      중간 5프레임은 "손실"로 보고 무음으로 채움)을 fork
//   3. 부모가 자식을 기다린 뒤 mix.wav와 info.txt 생성
//   4. WAV 헤더 / 길이 / 합친 샘플 값 검사
//   5. 시간 맞추기: "상대"가 1초 늦게 들어오고 0.5초 멈춰도
//      rx.wav가 tx.wav와 시간이 맞는지 확인 (실제 시간으로 약 3초 걸림)
//   6. SIGKILL로 강제 종료된 녹음 프로세스도 올바른 헤더를 남기는지 확인
//   7. 통화 목록과 파일 정보 출력, logs/에 로그 기록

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

#define TEST_SECONDS 3                                          // 녹음 길이(초)
#define TEST_FRAMES (SAMPLE_RATE * TEST_SECONDS / FRAME_SIZE)   // = 93프레임
#define LOST_FROM 20            // 손실을 흉내 낼 시작 프레임
#define LOST_COUNT 5            // 손실 프레임 수
#define AMPLITUDE 8000.0        // 사인파 진폭 (두 파형을 더해도 32767을 넘지 않음)

// 실패한 검사 수
static int failures = 0;

// 조건을 검사해 [PASS]/[FAIL]과 메시지를 출력하는 매크로
// do { ... } while (0): if 문 안에서도 한 문장처럼 안전하게 쓰기 위한 관용구
#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (cond) { printf("  [PASS] "); }                \
        else { printf("  [FAIL] "); failures++; }         \
        printf(__VA_ARGS__);                              \
        printf("\n");                                     \
    } while (0)


// 사인파의 i번째 샘플 (프레임이 바뀌어도 파형이 끊기지 않게 전체 번호 사용)
static int16_t sine(double freq, long i)
{
    return (int16_t)(AMPLITUDE * sin(2.0 * M_PI * freq * i / SAMPLE_RATE));
}


// frame_no번째 프레임을 freq Hz 사인파로 채우기
static void fill_frame(int16_t *frame, double freq, long frame_no)
{
    int i;

    for (i = 0; i < FRAME_SIZE; i++)
        frame[i] = sine(freq, frame_no * FRAME_SIZE + i);
}


// 자식 프로세스: 송신 역할 (캡처 → tx.wav)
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

    // 종료 코드: 0 성공, 1 실패
    return recording_stop(REC_TX) == -1;
}


// 자식 프로세스: 수신 역할 (네트워크 → rx.wav)
// LOST_FROM번 프레임부터는 "손실"로 보고 무음으로 채운다.
// 실제 수신 코드의 recording_write_silence(REC_RX, 새로 늘어난 손실 수)와 같다.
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
            // 손실 구간만큼 건너뜀 (루프의 f++ 때문에 1을 뺌)
            f += LOST_COUNT - 1;
            continue;
        }

        fill_frame(frame, 660.0, f);
        if (recording_write(REC_RX, frame) == -1)
            return 1;
    }

    return recording_stop(REC_RX) == -1;
}


// ---- 시간 맞추기 테스트 (실제 시간으로 진행) ---------------------------

#define LATE_FRAMES  31          // 상대가 약 1초 늦게 들어옴
#define PAUSE_FROM   50          // 50번 프레임부터
#define PAUSE_FRAMES 16          // 약 0.5초 동안 상대가 멈춤

static struct timespec t0;      // 부모가 설정하고 자식들이 물려받는 기준 시각


// f번 프레임이 "나올 시각"(t0 + f * 프레임 길이)까지 잠듦
// 실제 마이크처럼 32ms마다 한 프레임씩 나오게 흉내 낸다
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

        // 남은 시간만큼 잠들기 (nanosleep의 나노초 필드는 1초 미만이어야 함)
        ts.tv_sec = 0;
        ts.tv_nsec = (long)((due - elapsed) * 1e9);
        if (ts.tv_nsec > 999999999L)
            ts.tv_nsec = 999999999L;
        nanosleep(&ts, NULL);
    }
}


// f번 프레임이 상대가 없던 구간(늦게 들어오기 전, 멈춘 동안)인지
static int is_missing(long f)
{
    return f < LATE_FRAMES || (f >= PAUSE_FROM && f < PAUSE_FROM + PAUSE_FRAMES);
}


// 실제 시간으로 동작하는 송신: 통화 시작부터 32ms마다 한 프레임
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


// 실제 시간으로 동작하는 수신: 처음 1초 동안과 0.5초 멈춘 동안은
// 아무것도 도착하지 않는다. recording_write_silence()는 부르지 않는다.
// 빈 구간은 recording_write()의 시간 맞추기 기능이 채워야 한다.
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


// 40프레임을 녹음한 뒤 스스로 SIGKILL로 죽는다 (recording_stop 호출 없음)
// 강제 종료돼도 주기적인 헤더 갱신 덕분에 파일이 남는지 확인하기 위함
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


// 자식 프로세스를 만들어 fn(dir)을 실행시키고 PID를 반환
// _exit(): 자식에서 부모의 stdio 버퍼를 다시 비우지 않도록 exit() 대신 사용
static pid_t spawn(int (*fn)(const char *), const char *dir)
{
    pid_t pid = fork();

    if (pid == 0)
        _exit(fn(dir));

    return pid;
}


// 자식이 끝날 때까지 기다리고, 정상 종료(코드 0)했으면 1
static int wait_ok(pid_t pid)
{
    int status;

    if (pid == -1 || waitpid(pid, &status, 0) == -1)
        return 0;

    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}


// WAV 파일의 형식과 길이가 기대값과 같은지 검사
static void check_format(const char *path, double expect_seconds)
{
    wav_info_t info;
    int ok = (wav_read_info(path, &info) == 0);

    CHECK(ok && info.sample_rate == SAMPLE_RATE && info.channels == CHANNELS &&
          info.bits_per_sample == BIT_DEPTH,
          "%s header: %u Hz, %u ch, %u bit", path,
          ok ? (unsigned)info.sample_rate : 0, ok ? (unsigned)info.channels : 0,
          ok ? (unsigned)info.bits_per_sample : 0);

    // 실수 비교는 오차를 허용 (0.001초 이내)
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

    // 1. 로그 + 세션 디렉터리 (fork 전에 부모에서)
    printf("== 1. Log and session directory\n");
    CHECK(log_open(NULL) == 0, "log opened in %s/", LOG_DIR);
    log_set_echo(0);
    LOG_INFO("TEST", "test_recording started");

    CHECK(fm_create_session_dir(NULL, dir, sizeof(dir)) == 0,
          "session directory: %s", dir);

    // 2. 자식 프로세스 두 개에서 TX와 RX를 동시에 녹음
    printf("== 2. Recording in two processes (%d frames each)\n", TEST_FRAMES);
    tx_pid = spawn(child_sender, dir);
    rx_pid = spawn(child_receiver, dir);
    CHECK(wait_ok(tx_pid), "sender child (pid %d) exited normally", (int)tx_pid);
    CHECK(wait_ok(rx_pid), "receiver child (pid %d) exited normally", (int)rx_pid);

    // 3. 부모에서 합치기 + 요약 작성
    printf("== 3. Finalize (mix.wav, info.txt)\n");
    CHECK(recording_finalize(dir, "127.0.0.1 (test)") == 0, "finalize");

    // 4. 파일 검사
    printf("== 4. Verify\n");
    snprintf(path, sizeof(path), "%s/%s", dir, REC_TX_FILE);
    check_format(path, seconds);
    snprintf(path, sizeof(path), "%s/%s", dir, REC_RX_FILE);
    check_format(path, seconds);
    snprintf(path, sizeof(path), "%s/%s", dir, REC_MIX_FILE);
    check_format(path, seconds);

    // mix = tx + rx 이고, rx가 손실된 구간은 tx만 들려야 함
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

                // 샘플마다 기대값(440Hz + 660Hz, 손실 구간은 440Hz만)과 비교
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

    // info.txt가 만들어졌는지, WAV가 아닌 파일은 거부되는지
    snprintf(path, sizeof(path), "%s/%s", dir, REC_INFO_FILE);
    CHECK(stat(path, &st) == 0 && st.st_size > 0, "%s written", path);
    CHECK(wav_read_info(path, &(wav_info_t){0}) == -1,
          "non-WAV file is rejected by wav_read_info");

    // wav_close() 전에 죽은 녹음 파일도 다시 읽을 수 있어야 함
    {
        wav_writer_t w;
        int16_t frame[FRAME_SIZE];
        wav_info_t info;

        snprintf(path, sizeof(path), "%s/crash.wav", dir);
        fill_frame(frame, 440.0, 0);
        wav_open(&w, path);
        wav_write_frame(&w, frame);
        wav_write_frame(&w, frame);
        close(w.fd);    // 충돌 흉내: 헤더의 데이터 크기는 아직 0

        CHECK(wav_read_info(path, &info) == 0 &&
              info.data_bytes == 2 * FRAME_BYTES,
              "unclosed WAV is recovered from file size (%u bytes)",
              (unsigned)info.data_bytes);
        unlink(path);
    }

    // 5. 시간 맞추기
    printf("== 5. Time alignment (peer joins 1 s late, pauses 0.5 s; ~3 s)\n");
    {
        char dir2[FM_PATH_MAX];
        wav_reader_t r;
        int16_t buf[FRAME_SIZE];
        int16_t want[FRAME_SIZE];
        long f;
        int silent_ok = 1;      // 상대가 없던 구간이 모두 무음인지
        int aligned = 0;        // 제 시간 위치에 기록된 프레임 수
        int received = 0;       // 실제로 받은 프레임 수

        CHECK(fm_create_session_dir(NULL, dir2, sizeof(dir2)) == 0,
              "second session directory: %s", dir2);

        // 테스트 기준 시각과 녹음 모듈의 통화 시작 시각을 같은 순간으로 맞춤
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

                // f번 위치에 f번 프레임이 그대로 들어 있으면 시간이 맞은 것
                received++;
                fill_frame(want, 660.0, f);
                if (memcmp(buf, want, sizeof(want)) == 0)
                    aligned++;
            }
            wav_reader_close(&r);
        }

        CHECK(silent_ok, "rx.wav is silent while the peer was absent");
        // 바쁜 컴퓨터에서는 스케줄링 지연으로 1~2프레임 어긋날 수 있으므로 허용
        CHECK(received > 0 && aligned >= received - 2,
              "rx frames at the same time position as sent: %d / %d",
              aligned, received);

        // 6. 강제 종료된 프로세스: 헤더가 REC_HEADER_SYNC_FRAMES마다 갱신됐는지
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

            // 헤더 바이트를 직접 읽음 (파일 크기로 보정하는 기능을 거치지 않기 위해)
            // 40~43번 바이트 = data 청크 크기 (리틀엔디언)
            snprintf(path, sizeof(path), "%s/%s", dir3, REC_TX_FILE);
            fd = open(path, O_RDONLY);
            if (fd != -1 && read(fd, h, sizeof(h)) == (ssize_t)sizeof(h))
                data_size = (uint32_t)h[40] | ((uint32_t)h[41] << 8) |
                            ((uint32_t)h[42] << 16) | ((uint32_t)h[43] << 24);
            if (fd != -1)
                close(fd);

            // 40프레임 중 마지막 헤더 갱신은 31프레임 시점
            CHECK(data_size == (uint32_t)REC_HEADER_SYNC_FRAMES * FRAME_BYTES,
                  "header written before the kill: %u bytes (%d frames)",
                  (unsigned)data_size, REC_HEADER_SYNC_FRAMES);
        }
    }

    // 7. 목록과 파일 정보 출력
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
