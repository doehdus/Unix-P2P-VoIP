/*
 * network.h - UDP 오디오 송수신 모듈
 *
 * 오디오 1프레임을 UDP 패킷 1개로 보내고 받는다.
 *
 * TCP 대신 UDP를 쓰는 이유
 *   TCP는 잃어버린 데이터를 재전송하며 순서를 보장하지만, 그동안 뒤의
 *   데이터가 모두 기다려야 해서 지연이 커진다. 실시간 음성에서는 늦게
 *   도착한 소리는 이미 쓸모가 없으므로, 재전송 없이 빠르게 보내고
 *   잃어버린 프레임은 건너뛰는 UDP가 적합하다.
 *
 * 패킷마다 순서 번호(sequence number)를 붙여서 받는 쪽이
 * 손실(Lost), 늦게 도착(Late), 잘못된 패킷(Invalid)을 구분해 센다.
 */

#ifndef NETWORK_H
#define NETWORK_H

#include <stdint.h>
#include <netinet/in.h>

#include "config.h"

// 패킷 구조 (모든 필드는 네트워크 바이트 오더 = 빅엔디언)
//   [0..3]  매직 넘버 "VCHT" (이 프로그램의 패킷인지 확인용)
//   [4..7]  순서 번호 (프레임 번호, 0부터 1씩 증가)
//   [8.. ]  PCM 데이터, FRAME_SIZE개의 int16 샘플 (1024바이트)
// 전체 크기 1032바이트: 일반 네트워크 MTU(1500바이트)보다 작아서
// IP 단편화 없이 한 번에 전달된다.
#define NET_MAGIC 0x56434854u           // 'V' 'C' 'H' 'T'의 ASCII 코드
#define NET_HEADER_BYTES 8
#define NET_PACKET_BYTES (NET_HEADER_BYTES + FRAME_BYTES)

// recvfrom() 타임아웃(ms)
// 패킷이 오지 않아도 이 시간마다 깨어나서 종료 요청을 확인할 수 있다
#define NET_RECV_TIMEOUT_MS 200

// 순서 번호가 이 값보다 더 크게 뒤로 돌아가면 "상대가 재시작했다"고 보고
// 다시 동기화한다 (100프레임 = 약 3.2초)
#define NET_RESYNC_FRAMES 100

// net_recv_frame() 반환값
#define NET_ERROR -1    // 복구할 수 없는 소켓 오류
#define NET_OK 0        // 정상 프레임 수신 (재생해도 됨)
#define NET_TIMEOUT 1   // 타임아웃 동안 패킷 없음 (또는 시그널로 중단)
#define NET_SKIP 2      // 늦게 왔거나 잘못된 패킷 (버림)

// 송신 측 상태
typedef struct
{
    int sockfd;                 // UDP 소켓 디스크립터
    struct sockaddr_in peer;    // 상대 주소 (IP + 포트)
    uint32_t next_seq;          // 다음 패킷에 붙일 순서 번호
    uint32_t sent;              // 보내기에 성공한 패킷 수
    uint32_t send_errors;       // 보내기에 실패한 횟수
} net_sender_t;

// 수신 측 상태와 패킷 손실 통계
typedef struct
{
    int sockfd;                 // UDP 소켓 디스크립터
    int started;                // 첫 패킷을 받았는지 (0 = 아직)
    uint32_t expected_seq;      // 다음에 올 것으로 기대하는 순서 번호
    uint32_t last_seq;          // 마지막으로 정상 수신한 순서 번호
    uint32_t received;          // 정상 수신한 프레임 수
    uint32_t lost;              // 순서 번호가 건너뛴 만큼 = 손실 프레임 수
    uint32_t late;              // 이미 지난 번호라서 버린 패킷 수
    uint32_t invalid;           // 크기나 매직 넘버가 틀린 패킷 수
} net_receiver_t;

// 네트워크 함수 선언
// 송신: 소켓 열기(0/-1), 1프레임 보내기(0/-1), 소켓 닫기
int net_sender_open(net_sender_t *sender,
                    const char *peer_ip, int peer_port);
int net_send_frame(net_sender_t *sender, const int16_t *frame);
void net_sender_close(net_sender_t *sender);

// 수신: 소켓 열기·바인드(0/-1), 1프레임 받기(NET_* 값),
//       통계 출력, 소켓 닫기
int net_receiver_open(net_receiver_t *receiver, int local_port);
int net_recv_frame(net_receiver_t *receiver, int16_t *frame);
void net_receiver_print_stats(const net_receiver_t *receiver);
void net_receiver_close(net_receiver_t *receiver);

#endif
