/*
 * network.c - UDP 오디오 송수신 모듈 구현
 *
 * 송신: socket() → sendto()  (connect 없이 매번 상대 주소를 지정)
 * 수신: socket() → setsockopt() → bind() → recvfrom()
 *
 * 바이트 오더
 *   CPU마다 여러 바이트 정수를 메모리에 놓는 순서(엔디언)가 다를 수 있다.
 *   그래서 패킷에 넣을 때는 htonl/htons로 네트워크 바이트 오더(빅엔디언)로
 *   바꾸고, 꺼낼 때는 ntohl/ntohs로 다시 내 컴퓨터 순서로 바꾼다.
 *   이렇게 하면 서로 다른 CPU(예: Intel Mac ↔ ARM Mac ↔ Ubuntu PC)끼리도
 *   같은 값을 주고받을 수 있다.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>

#include "config.h"
#include "network.h"


// 32비트 값을 네트워크 바이트 오더로 바꿔 버퍼에 저장
// memcpy를 쓰는 이유: dst가 4바이트 정렬되지 않은 주소일 수 있어서
// *(uint32_t *)dst = ... 처럼 직접 쓰면 일부 CPU에서 문제가 될 수 있다
static void put_u32(uint8_t *dst, uint32_t value)
{
    value = htonl(value);
    memcpy(dst, &value, sizeof(value));
}


// 버퍼에서 네트워크 바이트 오더 32비트 값을 읽어 호스트 순서로 변환
static uint32_t get_u32(const uint8_t *src)
{
    uint32_t value;

    memcpy(&value, src, sizeof(value));

    return ntohl(value);
}


// peer_ip:peer_port로 보내는 UDP 소켓 열기
// 반환값: 0 성공, -1 실패
int net_sender_open(net_sender_t *sender,
                    const char *peer_ip, int peer_port)
{
    // 순서 번호·통계를 모두 0으로 초기화
    memset(sender, 0, sizeof(*sender));

    // AF_INET = IPv4, SOCK_DGRAM = UDP
    sender->sockfd = socket(AF_INET, SOCK_DGRAM, 0);

    if (sender->sockfd == -1)
    {
        perror("Sender socket error");
        return -1;
    }

    // 상대 주소 구조체 채우기 (포트는 네트워크 바이트 오더로)
    sender->peer.sin_family = AF_INET;
    sender->peer.sin_port = htons((uint16_t)peer_port);

    // 문자열 IP("192.168.0.10")를 32비트 이진 주소로 변환
    if (inet_pton(AF_INET, peer_ip, &sender->peer.sin_addr) != 1)
    {
        fprintf(stderr, "Invalid peer IP address: %s\n", peer_ip);
        close(sender->sockfd);
        sender->sockfd = -1;
        return -1;
    }

    return 0;
}


// 오디오 1프레임을 순서 번호와 함께 전송
// 반환값: 0 성공 또는 일시적 오류(통화 유지), -1 치명적 오류
int net_send_frame(net_sender_t *sender, const int16_t *frame)
{
    uint8_t packet[NET_PACKET_BYTES];
    ssize_t result;

    // 헤더: 매직 넘버 + 순서 번호
    put_u32(packet, NET_MAGIC);
    put_u32(packet + 4, sender->next_seq);

    // 샘플을 빅엔디언으로 바꿔 넣는다 (호스트 CPU와 무관하게 같은 형식)
    for (int i = 0; i < FRAME_SIZE; i++)
    {
        uint16_t sample = htons((uint16_t)frame[i]);
        memcpy(packet + NET_HEADER_BYTES + i * 2, &sample, 2);
    }

    // 전송이 실패해도 순서 번호는 증가시킨다.
    // 그래야 받는 쪽이 번호가 빈 것을 보고 손실로 집계할 수 있다.
    sender->next_seq++;

    // UDP 데이터그램 1개 전송 (패킷 경계가 그대로 유지됨)
    result = sendto(sender->sockfd, packet, sizeof(packet), 0,
                    (struct sockaddr *)&sender->peer,
                    sizeof(sender->peer));

    if (result == (ssize_t)sizeof(packet))
    {
        sender->sent++;
        return 0;
    }

    sender->send_errors++;

    // 일시적인 오류는 통화를 끊지 않는다
    //   ENOBUFS/EAGAIN          : 내 컴퓨터의 송신 버퍼가 잠깐 가득 참
    //   EHOSTUNREACH/ENETUNREACH/EHOSTDOWN : 상대에게 아직 경로가 없음
    //   ECONNREFUSED            : 상대 프로그램이 아직 실행 전 (ICMP 응답)
    //   EINTR                   : 시그널로 중단
    // 경고는 첫 번째 오류 때 한 번만 출력해 화면이 넘치지 않게 한다.
    if (result == -1 &&
        (errno == EINTR || errno == ENOBUFS || errno == EAGAIN ||
         errno == EHOSTUNREACH || errno == ENETUNREACH ||
         errno == EHOSTDOWN || errno == ECONNREFUSED))
    {
        if (sender->send_errors == 1)
            perror("Send warning");

        return 0;
    }

    perror("Send error");
    return -1;
}


// 송신 소켓 닫기 (여러 번 호출해도 안전)
void net_sender_close(net_sender_t *sender)
{
    if (sender->sockfd != -1)
    {
        close(sender->sockfd);
        sender->sockfd = -1;
    }
}


// local_port로 들어오는 패킷을 받는 UDP 소켓 열기
// 반환값: 0 성공, -1 실패 (예: 포트를 이미 다른 프로그램이 사용 중)
int net_receiver_open(net_receiver_t *receiver, int local_port)
{
    struct sockaddr_in addr;
    struct timeval timeout;
    int reuse = 1;

    // 통계를 모두 0으로 초기화
    memset(receiver, 0, sizeof(*receiver));

    receiver->sockfd = socket(AF_INET, SOCK_DGRAM, 0);

    if (receiver->sockfd == -1)
    {
        perror("Receiver socket error");
        return -1;
    }

    // SO_REUSEADDR: 프로그램을 끄고 바로 다시 켜도 같은 포트를 쓸 수 있게 함
    setsockopt(receiver->sockfd, SOL_SOCKET, SO_REUSEADDR,
               &reuse, sizeof(reuse));

    // SO_RCVTIMEO: recvfrom()이 최대 NET_RECV_TIMEOUT_MS만 기다리게 함
    // 패킷이 전혀 오지 않아도 주기적으로 깨어나 종료 요청을 확인할 수 있다
    timeout.tv_sec = 0;
    timeout.tv_usec = NET_RECV_TIMEOUT_MS * 1000;

    if (setsockopt(receiver->sockfd, SOL_SOCKET, SO_RCVTIMEO,
                   &timeout, sizeof(timeout)) == -1)
    {
        perror("Receiver timeout error");
        close(receiver->sockfd);
        receiver->sockfd = -1;
        return -1;
    }

    // 내 주소 설정
    // INADDR_ANY: 이 컴퓨터의 모든 네트워크 인터페이스(Wi-Fi, 유선,
    // 127.0.0.1 등)로 들어오는 패킷을 받음
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)local_port);

    // 소켓을 내 포트에 연결 (이후 이 포트로 온 패킷이 이 소켓으로 들어옴)
    if (bind(receiver->sockfd, (struct sockaddr *)&addr,
             sizeof(addr)) == -1)
    {
        perror("Receiver bind error");
        close(receiver->sockfd);
        receiver->sockfd = -1;
        return -1;
    }

    return 0;
}


// 오디오 1프레임 수신 및 손실 통계 갱신
// 반환값: NET_OK(정상), NET_TIMEOUT(패킷 없음),
//         NET_SKIP(늦게 왔거나 잘못된 패킷), NET_ERROR(오류)
int net_recv_frame(net_receiver_t *receiver, int16_t *frame)
{
    // 1바이트 더 크게 잡아서, 정해진 크기보다 큰 패킷을 구분해 낸다
    // (버퍼가 딱 맞으면 큰 패킷이 잘려서 정상 크기처럼 보이기 때문)
    uint8_t packet[NET_PACKET_BYTES + 1];
    ssize_t result;
    uint32_t seq;
    int32_t diff;

    // 패킷 1개 수신 (보낸 쪽 주소는 필요 없으므로 NULL)
    result = recvfrom(receiver->sockfd, packet, sizeof(packet), 0,
                      NULL, NULL);

    if (result == -1)
    {
        // EAGAIN/EWOULDBLOCK: SO_RCVTIMEO 시간 동안 패킷이 없었음
        // EINTR: 시그널(Ctrl+C 등)로 중단됨
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return NET_TIMEOUT;

        perror("Receive error");
        return NET_ERROR;
    }

    // 크기가 다르거나 매직 넘버가 틀리면 우리 프로그램의 패킷이 아님
    if (result != NET_PACKET_BYTES ||
        get_u32(packet) != NET_MAGIC)
    {
        receiver->invalid++;
        return NET_SKIP;
    }

    seq = get_u32(packet + 4);

    // 첫 패킷: 상대가 먼저 켜져 있었을 수 있으므로 0이 아니라
    // 처음 받은 번호를 기준으로 삼는다
    if (!receiver->started)
    {
        receiver->started = 1;
        receiver->expected_seq = seq;
    }

    // 기대한 번호와의 차이
    //   diff == 0 : 정상 (기대한 번호가 옴)
    //   diff >  0 : 중간 번호들이 빠짐 → 그만큼 손실
    //   diff <  0 : 이미 지난 번호 → 늦게 도착
    // 부호 없는 뺄셈 결과를 부호 있는 정수로 바꾸면, 번호가 최댓값에서
    // 0으로 넘어가는 경우(wrap-around)에도 차이가 올바르게 계산된다
    diff = (int32_t)(seq - receiver->expected_seq);

    if (diff < -NET_RESYNC_FRAMES)
    {
        // 너무 크게 뒤로 돌아감: 상대가 프로그램을 다시 시작해서
        // 번호가 처음부터 시작된 것으로 보고 새 번호에 맞춘다
        printf("[RECEIVER] Sequence reset (%u -> %u), resyncing\n",
               receiver->expected_seq, seq);
        diff = 0;
    }
    else if (diff < 0)
    {
        // 더 새로운 프레임을 이미 재생한 뒤에 도착함 → 재생하지 않고 버림
        receiver->late++;
        return NET_SKIP;
    }

    // 건너뛴 번호 수만큼 손실로 집계
    if (diff > 0)
        receiver->lost += (uint32_t)diff;

    receiver->expected_seq = seq + 1;
    receiver->last_seq = seq;
    receiver->received++;

    // PCM 샘플을 빅엔디언에서 내 컴퓨터 순서로 변환해 frame에 복사
    for (int i = 0; i < FRAME_SIZE; i++)
    {
        uint16_t sample;
        memcpy(&sample, packet + NET_HEADER_BYTES + i * 2, 2);
        frame[i] = (int16_t)ntohs(sample);
    }

    return NET_OK;
}


// 마지막 프레임 번호와 패킷 손실 통계 출력
// 손실률 = 손실 / (수신 + 손실) * 100
void net_receiver_print_stats(const net_receiver_t *receiver)
{
    uint32_t total = receiver->received + receiver->lost;
    double loss_rate = 0.0;

    // 아직 아무것도 받지 않았으면 0으로 나누지 않도록 0% 유지
    if (total > 0)
        loss_rate = 100.0 * receiver->lost / total;

    printf("[RECEIVER] Last frame: %u, Received: %u, Lost: %u "
           "(%.2f%%), Late: %u, Invalid: %u\n",
           receiver->last_seq, receiver->received, receiver->lost,
           loss_rate, receiver->late, receiver->invalid);
}


// 수신 소켓 닫기 (여러 번 호출해도 안전)
void net_receiver_close(net_receiver_t *receiver)
{
    if (receiver->sockfd != -1)
    {
        close(receiver->sockfd);
        receiver->sockfd = -1;
    }
}
