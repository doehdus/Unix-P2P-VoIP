/*
 * recording.h - 통화 녹음 (송신 TX / 수신 RX / 합본 MIX)
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * 내 목소리(TX)와 상대 목소리(RX)를 각각 별도의 WAV 파일로 저장하고,
 * 통화가 끝나면 둘을 하나의 파일로 합친다. 사용법은 아래 설명 참고.
 */

#ifndef RECORDING_H
#define RECORDING_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

// 통화 녹음
//
// 세션 디렉터리 하나에 통화 하나가 저장된다:
//   tx.wav   내 목소리 (상대에게 보낸 소리)
//   rx.wav   상대 목소리 (상대에게서 받은 소리)
//   mix.wav  tx + rx를 합친 파일 (실제 통화처럼 둘 다 들림)
//   info.txt 통화 요약
//
// 송신과 수신은 서로 다른 프로세스에서 실행되므로, 각 프로세스가
// 자기 스트림만 녹음하고 통화가 끝난 뒤 부모가 두 파일을 합친다:
//
//   부모:     fm_create_session_dir(NULL, dir, sizeof(dir));
//             recording_set_call_start();     (공통 시간축, 아래 설명 참고)
//   송신:     recording_start(REC_TX, dir); ... recording_write(REC_TX, frame);
//             ... recording_stop(REC_TX);
//   수신:     recording_start(REC_RX, dir); ... recording_write(REC_RX, frame);
//             ... recording_stop(REC_RX);
//   부모:     (waitpid로 자식 회수 후) recording_finalize(dir, peer_ip);

// 세션 디렉터리 안의 파일 이름
#define REC_TX_FILE   "tx.wav"
#define REC_RX_FILE   "rx.wav"
#define REC_MIX_FILE  "mix.wav"
#define REC_INFO_FILE "info.txt"

// 녹음 스트림 종류
typedef enum
{
    REC_TX = 0,     // 보낸 소리 (마이크)
    REC_RX = 1      // 받은 소리 (네트워크)
} rec_stream_t;

// 시간 맞추기
//
// tx.wav와 rx.wav는 같은 시간축을 가져야 한다. 그렇지 않으면 mix.wav에서
// 상대 목소리가 엉뚱한 시점에 들린다. 시간을 맞추지 않으면 생기는 문제:
//   - rx는 상대의 첫 패킷이 도착해야 기록이 시작됨 (상대가 늦게 켠 경우)
//   - 패킷이 안 오는 동안(상대가 멈춤, 네트워크 끊김)에는 아무것도 기록되지 않음
// recording_set_call_start()가 부모에서 통화 시작 시각을 저장하고,
// 자식들은 fork()로 그 값을 물려받는다. recording_write()는 매 프레임을
// 쓰기 전에 "지금까지 쓴 프레임 수"와 "통화 시작 후 흐른 시간"을 비교해서,
// 차이가 REC_SYNC_SLACK_FRAMES보다 크면 그만큼 무음으로 채운다.
// recording_set_call_start()를 호출하지 않으면 시간 기준 채우기는 하지 않는다.
#define REC_SYNC_SLACK_FRAMES 10        // 약 0.32초까지의 네트워크 흔들림은 허용

// 이 프레임 수(약 1초)마다 WAV 헤더를 갱신한다.
// recording_stop() 없이 프로세스가 죽어도 파일을 재생할 수 있게 하기 위함
#define REC_HEADER_SYNC_FRAMES (SAMPLE_RATE / FRAME_SIZE)

// 통화 시작 시각 기록 (fork 전에 부모가 호출)
void recording_set_call_start(void);

// session_dir 안에 tx.wav 또는 rx.wav를 열고 녹음 시작 (0/-1)
int recording_start(rec_stream_t stream, const char *session_dir);

// 1프레임(FRAME_SIZE 샘플) 이어 쓰기 (0/-1)
// 녹음을 시작하지 않았으면 아무것도 하지 않고 0을 반환
int recording_write(rec_stream_t stream, const int16_t *frame);

// 무음 프레임 이어 쓰기 (0/-1)
// 예: 손실된 패킷 자리를 채워 rx가 tx와 같은 시간을 유지하게 함
int recording_write_silence(rec_stream_t stream, uint32_t frames);

// 지금까지 이 스트림에 쓴 프레임 수
uint32_t recording_frames(rec_stream_t stream);

// WAV 헤더를 최종 크기로 마무리하고 파일 닫기 (0/-1)
int recording_stop(rec_stream_t stream);

// 두 WAV 파일을 샘플 단위로 더해(클리핑 포함) out_path에 저장 (0/-1)
// 짧은 쪽은 무음으로 채우고, 없는 입력 파일은 무음으로 취급한다.
int recording_mix(const char *tx_path, const char *rx_path,
                  const char *out_path);

// 통화 후: session_dir 안에 mix.wav와 info.txt 생성 (0/-1)
// peer는 NULL이어도 됨 (예: 루프백)
int recording_finalize(const char *session_dir, const char *peer);

#endif
