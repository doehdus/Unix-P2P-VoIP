/*
 * recording.c - 통화 녹음 (송신 TX / 수신 RX / 합본 MIX) 구현
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * 설계
 *   송신과 수신은 fork()로 만든 별개의 프로세스라 메모리를 공유하지 않는다.
 *   두 프로세스가 한 파일에 같이 쓰려면 공유 메모리 + 세마포어 같은 동기화가
 *   필요하다. 대신 각 프로세스가 자기 WAV 파일에만 쓰고, 부모가 waitpid()로
 *   자식을 회수한 뒤 두 파일을 합친다. 두 프로세스가 같은 파일에 쓰는 일이
 *   없으므로 잠금이 필요 없다.
 *
 * 주요 함수
 *   recording_start / recording_write / recording_stop   스트림별 녹음
 *   recording_write_silence                              손실 프레임 채우기
 *   recording_mix                                        tx + rx → mix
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

// 스트림마다 WAV 쓰기 상태 하나씩 ([0] = TX, [1] = RX)
// fork() 후에는 각 프로세스가 자기 복사본을 가지므로,
// 송신 프로세스는 REC_TX만, 수신 프로세스는 REC_RX만 사용한다.
static wav_writer_t writers[2] = { { -1, 0 }, { -1, 0 } };
// 스트림별로 지금까지 쓴 프레임 수
static uint32_t frame_counts[2];

// 통화 시작 시각
// CLOCK_MONOTONIC: 시스템 시계를 바꿔도 영향을 받지 않고 계속 증가하는 시계
// fork() 전에 부모가 설정하고, 각 자식에 복사된다.
static struct timespec call_start;
static int call_start_set = 0;      // 1 = 시작 시각이 설정됨

// 스트림 번호로 파일 이름과 로그용 이름을 찾기 위한 표
static const char *stream_files[2] = { REC_TX_FILE, REC_RX_FILE };
static const char *stream_names[2] = { "TX", "RX" };


// 올바른 스트림 번호인지 확인 (배열 범위 밖 접근 방지)
static int valid_stream(rec_stream_t stream)
{
    return stream == REC_TX || stream == REC_RX;
}


// dir + "/" + name 경로 만들기
// 결과가 버퍼에 다 들어가지 않으면 -1
static int join_path(char *out, size_t size, const char *dir, const char *name)
{
    int n = snprintf(out, size, "%s/%s", dir, name);

    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}


// 녹음 시작: session_dir/tx.wav 또는 rx.wav를 만든다
int recording_start(rec_stream_t stream, const char *session_dir)
{
    char path[REC_PATH_MAX];

    if (!valid_stream(stream) || session_dir == NULL)
        return -1;

    // 이미 녹음 중이면 기존 파일을 먼저 마무리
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


// 통화 시작 시각 기록
void recording_set_call_start(void)
{
    clock_gettime(CLOCK_MONOTONIC, &call_start);
    call_start_set = 1;
}


// 통화 시작부터 지금까지 끊김 없이 녹음했다면 있어야 할 프레임 수
// = 흐른 시간(초) * 초당 프레임 수(16000 / 512 = 31.25)
static uint32_t frames_since_call_start(void)
{
    struct timespec now;
    double elapsed;

    clock_gettime(CLOCK_MONOTONIC, &now);
    // 초 + 나노초를 합쳐 실수 초 단위로 계산
    elapsed = (double)(now.tv_sec - call_start.tv_sec) +
              (double)(now.tv_nsec - call_start.tv_nsec) / 1e9;

    if (elapsed <= 0.0)
        return 0;

    return (uint32_t)(elapsed * SAMPLE_RATE / FRAME_SIZE);
}


// 1프레임 쓰고 개수 세기 (시간 확인 없이 그대로 씀)
// REC_HEADER_SYNC_FRAMES(약 1초)마다 WAV 헤더를 갱신한다.
static int write_frame_raw(rec_stream_t stream, const int16_t *frame)
{
    if (wav_write_frame(&writers[stream], frame) == -1)
    {
        LOG_ERROR("REC", "%s write error: %s",
                  stream_names[stream], strerror(errno));
        return -1;
    }

    frame_counts[stream]++;

    // 주기적으로 헤더를 갱신해 두면 강제 종료돼도 파일이 재생 가능
    if (frame_counts[stream] % REC_HEADER_SYNC_FRAMES == 0)
        wav_update_header(&writers[stream]);

    return 0;
}


// 무음 프레임 (static 배열은 자동으로 0으로 초기화됨 = 소리 없음)
static const int16_t silence_frame[FRAME_SIZE * CHANNELS];   // 모두 0


// 1프레임 녹음 (필요하면 앞에 무음을 채워 시간을 맞춤)
int recording_write(rec_stream_t stream, const int16_t *frame)
{
    // 녹음 중이 아니면 아무것도 하지 않음 (오류 아님)
    if (!valid_stream(stream) || writers[stream].fd == -1)
        return 0;

    // 이 프레임을 쓰기 전에 시간 공백을 무음으로 채운다.
    // 작은 차이(< slack)는 평범한 네트워크 흔들림이므로 무시한다.
    // 그렇지 않으면 패킷이 몰려 도착할 때마다 rx가 조금씩 뒤로 밀린다.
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


// 손실된 패킷은 수신 측에서 버려지므로, 그대로 두면 rx.wav가 tx.wav보다
// 짧아지고 합본의 싱크가 점점 어긋난다. 손실된 프레임마다 무음을 써 두면
// 두 파일이 같은 시간축을 유지한다.
//
// recording_set_call_start()를 쓰면 긴 공백은 자동으로 채워지므로,
// 이 함수는 짧은 손실(REC_SYNC_SLACK_FRAMES 미만)에만 필요하다.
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


// 지금까지 쓴 프레임 수
uint32_t recording_frames(rec_stream_t stream)
{
    return valid_stream(stream) ? frame_counts[stream] : 0;
}


// 녹음 종료: WAV 헤더 마무리 후 파일 닫기
int recording_stop(rec_stream_t stream)
{
    int result;

    // 녹음 중이 아니면 할 일 없음 (여러 번 호출해도 안전)
    if (!valid_stream(stream) || writers[stream].fd == -1)
        return 0;

    result = wav_close(&writers[stream]);

    // 녹음 길이(초) = 프레임 수 * 512 / 16000
    LOG_INFO("REC", "%s recording stopped: %u frames (%.1f s)",
             stream_names[stream], (unsigned)frame_counts[stream],
             (double)frame_counts[stream] * FRAME_SIZE / SAMPLE_RATE);

    return result;
}


// 두 샘플을 더하고 16비트 범위로 자르기(클리핑)
// 합을 먼저 32비트로 계산한다. 자르지 않으면 32767을 넘는 값이
// 음수로 넘어가(오버플로) 큰 "딱" 소리가 난다.
static int16_t mix_sample(int16_t a, int16_t b)
{
    int32_t sum = (int32_t)a + (int32_t)b;

    if (sum > INT16_MAX)
        sum = INT16_MAX;
    else if (sum < INT16_MIN)
        sum = INT16_MIN;

    return (int16_t)sum;
}


// tx + rx 두 파일을 합쳐 out_path에 저장
int recording_mix(const char *tx_path, const char *rx_path,
                  const char *out_path)
{
    wav_reader_t tx;
    wav_reader_t rx;
    wav_writer_t out;
    int16_t a[FRAME_SIZE * CHANNELS];   // tx에서 읽은 샘플
    int16_t b[FRAME_SIZE * CHANNELS];   // rx에서 읽은 샘플
    int16_t m[FRAME_SIZE * CHANNELS];   // 합친 샘플
    int have_tx;
    int have_rx;
    int status = 0;

    // 한쪽 파일이 없어도(예: 마이크 실패) 있는 쪽만으로 합본을 만든다
    have_tx = (wav_reader_open(&tx, tx_path) == 0);
    have_rx = (wav_reader_open(&rx, rx_path) == 0);

    if (!have_tx && !have_rx)
    {
        LOG_WARN("REC", "Nothing to mix: %s, %s", tx_path, rx_path);
        return -1;
    }

    // 샘플 단위로 더하려면 두 파일이 우리 형식(config.h)과 같아야 한다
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

    // 1프레임씩 읽어 더한 뒤 쓰기를 두 파일이 모두 끝날 때까지 반복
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

        // 이번에 처리할 샘플 수 = 둘 중 많은 쪽
        n = na > nb ? na : nb;
        if (n == 0)
            break;      // 둘 다 끝남

        // 짧은 쪽은 무음(0)으로 채워서 더함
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


// WAV 파일 길이(초), 읽을 수 없으면 -1
static double wav_seconds(const char *path)
{
    wav_info_t info;

    return wav_read_info(path, &info) == 0 ? info.seconds : -1.0;
}


// 통화 마무리: mix.wav 생성 + info.txt 작성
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

    // 세션 디렉터리 안의 네 파일 경로 만들기
    if (join_path(tx_path, sizeof(tx_path), session_dir, REC_TX_FILE) == -1 ||
        join_path(rx_path, sizeof(rx_path), session_dir, REC_RX_FILE) == -1 ||
        join_path(mix_path, sizeof(mix_path), session_dir, REC_MIX_FILE) == -1 ||
        join_path(info_path, sizeof(info_path), session_dir, REC_INFO_FILE) == -1)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    status = recording_mix(tx_path, rx_path, mix_path);

    // 통화 요약을 open()/write() 시스템 호출로 작성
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

    // 내용이 버퍼보다 길어 잘렸으면 실제로 들어간 길이로 맞춤
    if (len >= (int)sizeof(text))
        len = (int)sizeof(text) - 1;

    // O_TRUNC: 같은 파일이 있으면 내용을 지우고 새로 씀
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
