/*
 * config.h - 프로그램 전체에서 공유하는 설정값
 *
 * 모든 모듈(캡처, 재생, IPC, 네트워크, 녹음)이 이 파일의 값을 기준으로
 * 동작한다. 두 컴퓨터가 통화하려면 양쪽의 오디오 형식이 같아야 하므로
 * 이 값을 바꾸면 양쪽 모두 다시 빌드해야 한다.
 */

#ifndef CONFIG_H
#define CONFIG_H

// 오디오 설정
// 16kHz는 사람 목소리 대역(약 8kHz까지)을 담기에 충분한 전화 품질 샘플링 속도
#define SAMPLE_RATE 16000
// 모노(1채널): 음성 통화에는 스테레오가 필요 없고 전송량이 절반으로 줄어듦
#define CHANNELS 1
// 한 프레임 = 512샘플 = 512 / 16000 = 32ms 분량의 소리
// 프레임이 작을수록 지연은 줄지만 패킷 수와 처리 횟수가 늘어남
#define FRAME_SIZE 512
// 샘플 하나를 16비트 부호 있는 정수(int16_t)로 표현
#define BIT_DEPTH 16
// 한 프레임의 바이트 수 = 512 * 1 * 16 / 8 = 1024바이트
#define FRAME_BYTES (FRAME_SIZE * CHANNELS * BIT_DEPTH / 8)

// 네트워크 설정
// 포트 번호를 지정하지 않았을 때 사용하는 UDP 포트
#define DEFAULT_PORT 5000

// 공유 메모리 설정
// 링 버퍼에 담을 수 있는 프레임 수 (16 * 32ms = 약 0.5초 분량)
#define RING_BUFFER_SIZE 16

// 파일 설정
// 통화 녹음 파일이 저장되는 최상위 디렉터리
#define RECORDING_DIR "recordings"
// 로그 파일이 저장되는 디렉터리
#define LOG_DIR "logs"

#endif
