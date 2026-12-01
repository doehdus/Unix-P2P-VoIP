/*
 * wav.h - WAV(PCM) 파일 입출력
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * config.h에 정의된 형식(SAMPLE_RATE, CHANNELS, BIT_DEPTH)의
 * 16비트 PCM WAV 파일을 쓰고 읽는다. 표준 입출력 라이브러리(fopen 등)
 * 대신 POSIX 시스템 호출만 사용한다:
 * open(), read(), write(), lseek(), fstat(), close().
 *
 * WAV 헤더 구조 (44바이트, 모든 숫자는 리틀엔디언)
 *   오프셋 크기 내용
 *    0     4    "RIFF"
 *    4     4    파일 크기 - 8           (= 36 + 데이터 크기)
 *    8     4    "WAVE"
 *   12     4    "fmt "
 *   16     4    16                      (PCM의 fmt 청크 크기)
 *   20     2    1                       (오디오 형식: 1 = PCM)
 *   22     2    채널 수
 *   24     4    샘플링 속도
 *   28     4    초당 바이트 수          (= 속도 * 채널 * 비트 / 8)
 *   32     2    블록 정렬               (= 채널 * 비트 / 8, 샘플 1개의 바이트 수)
 *   34     2    샘플당 비트 수
 *   36     4    "data"
 *   40     4    데이터 크기             (뒤따르는 PCM 바이트 수)
 *   44     ...  PCM 샘플
 *
 * 주요 함수
 *   wav_open / wav_write_frame / wav_close   파일 녹음(쓰기)
 *   wav_reader_open / wav_read / ..._close   샘플 다시 읽기
 *   wav_read_info                            헤더 정보만 읽기
 */

#ifndef WAV_H
#define WAV_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

// 표준 PCM WAV 헤더 크기 (RIFF + fmt + data 청크 헤더)
#define WAV_HEADER_BYTES 44

// WAV 파일 헤더에서 읽은 형식 정보
typedef struct
{
    uint16_t channels;          // 채널 수
    uint32_t sample_rate;       // 샘플링 속도 (Hz)
    uint16_t bits_per_sample;   // 샘플당 비트 수
    uint32_t data_bytes;        // PCM 데이터 청크 크기 (바이트)
    double seconds;             // 재생 길이 (초)
} wav_info_t;

// 쓰기 상태: 녹음 중인 WAV 파일 하나
typedef struct
{
    int fd;                     // 파일 디스크립터 (-1 = 닫힘)
    uint32_t data_bytes;        // 지금까지 쓴 PCM 바이트 수
} wav_writer_t;

// 읽기 상태: PCM 데이터 위치로 이동해 둔 WAV 파일 하나
typedef struct
{
    int fd;                     // 파일 디스크립터 (-1 = 닫힘)
    wav_info_t info;            // 헤더에서 읽은 형식 정보
    uint32_t remaining;         // 아직 읽지 않은 PCM 바이트 수
} wav_reader_t;

// 쓰기 함수 (형식은 config.h의 SAMPLE_RATE, CHANNELS, BIT_DEPTH를 따름)
// 모두 반환값 0 성공, -1 실패
int wav_open(wav_writer_t *writer, const char *path);
int wav_write(wav_writer_t *writer, const int16_t *samples, size_t count);
int wav_write_frame(wav_writer_t *writer, const int16_t *frame);
int wav_close(wav_writer_t *writer);

// 파일을 닫지 않고, 지금까지 쓴 크기로 헤더만 다시 쓴다.
// 녹음 중에 주기적으로 호출해 두면, 프로세스가 SIGKILL이나 충돌로
// 갑자기 죽어도 마지막 갱신 시점까지는 정상적인 WAV 파일로 남는다.
int wav_update_header(wav_writer_t *writer);

// 읽기 함수
// wav_reader_open : 파일을 열고 헤더 검사 후 PCM 시작 위치로 이동 (0/-1)
// wav_read        : 최대 count개 샘플 읽기 (읽은 샘플 수, 끝이면 0, 오류 -1)
// wav_reader_close: 파일 닫기
int wav_reader_open(wav_reader_t *reader, const char *path);
long wav_read(wav_reader_t *reader, int16_t *samples, size_t count);
void wav_reader_close(wav_reader_t *reader);

// WAV 파일의 헤더 정보만 읽기 (0/-1)
int wav_read_info(const char *path, wav_info_t *info);

#endif
