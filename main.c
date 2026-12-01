/*
 * main.c - UNIX P2P 음성 통화 프로그램의 진입점
 *
 * 실행 방법
 *   ./voicechat                                   로컬 루프백 테스트 (10초)
 *   ./voicechat <상대IP> [상대포트] [내포트]      UDP 음성 통화
 *
 * 1) 로컬 루프백 테스트: 파이프(pipe) 사용
 *
 *      [캡처 프로세스] 마이크 --pipe--> [재생 프로세스] 스피커
 *
 * 2) UDP 음성 통화: 공유 메모리 링 버퍼 + UDP 소켓 사용
 *    부모 프로세스가 fork()로 자식 4개를 만든다.
 *
 *      [캡처] 마이크 --input 링 버퍼--> [처리] --output 링 버퍼--> [송신] --UDP--> 상대
 *      상대 --UDP--> [수신] --> 스피커
 *
 *    부모는 자식들을 감시하다가(waitpid) 하나라도 끝나거나 Ctrl+C가
 *    들어오면 나머지 자식에게 SIGTERM을 보내 통화를 끝낸다.
 *    통화가 끝나면 링 버퍼(공유 메모리·세마포어)를 정리하고,
 *    송신·수신 프로세스가 각자 저장한 녹음 파일을 하나로 합친다.
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <arpa/inet.h>

#include "config.h"
#include "capture.h"
#include "playback.h"
#include "ipc.h"
#include "network.h"
#include "recording.h"
#include "file_manager.h"
#include "logger.h"
#include "ring_buffer.h"
#include "processing.h"
#include "ui.h"   // [call-ui] 통화 중 터미널 화면 (실험 기능)

// 로컬 루프백 테스트 시간(초)
#define TEST_SECONDS 10

// 수신 통계를 출력하는 간격: 약 5초에 해당하는 프레임 수
// (16000 * 5 / 512 = 156프레임)
#define STATS_INTERVAL_FRAMES (SAMPLE_RATE * 5 / FRAME_SIZE)

// 통화 계속 여부 (1 = 진행 중, 0 = 종료 요청)
// 시그널 핸들러에서 값을 바꾸므로 sig_atomic_t + volatile로 선언한다.
//   - sig_atomic_t: 시그널이 끼어들어도 한 번에(원자적으로) 읽고 쓸 수 있는 정수형
//   - volatile    : 컴파일러가 값을 레지스터에 캐시하지 않고 매번 메모리에서 읽게 함
// fork() 후에는 프로세스마다 별도의 복사본을 가진다(공유되지 않음).
static volatile sig_atomic_t running = 1;

// [call-ui] 통화 화면용 System V 공유 메모리 (fork 전에 생성)
// 표준 입력/출력이 터미널이 아니면 NULL이고, 기존 텍스트 출력을 사용한다.
static ui_shared_t *g_ui = NULL;


// 시그널 핸들러: 종료 요청 표시만 한다
// 핸들러 안에서는 printf 같은 비동기-시그널-안전하지 않은 함수를 쓰면
// 안 되므로, 플래그만 바꾸고 실제 정리는 각 루프가 플래그를 보고 처리한다.
static void handle_stop(int sig)
{
    (void)sig;

    running = 0;
}


// SIGINT(Ctrl+C), SIGTERM 핸들러 등록
// fork() 전에 등록하므로 자식 프로세스들도 같은 핸들러를 물려받는다.
static void install_stop_handler(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));

    sa.sa_handler = handle_stop;

    // 핸들러 실행 중에 추가로 막을 시그널 없음
    sigemptyset(&sa.sa_mask);

    // SA_RESTART를 쓰지 않음: 시그널이 오면 블로킹 중이던 시스템 호출이
    // EINTR로 바로 반환되어, 루프가 running 값을 확인하고 빠져나올 수 있다
    sa.sa_flags = 0;

    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}


// 녹음 시작
// rec_dir이 NULL이면(세션 폴더 생성 실패) 녹음하지 않는다.
// 파일을 열지 못해도 통화는 계속하고 녹음만 건너뛴다.
// who: 메시지에 붙일 프로세스 이름 ("SENDER" / "RECEIVER")
static void call_recording_start(
    rec_stream_t stream,
    const char *rec_dir,
    const char *who
)
{
    if (rec_dir == NULL)
        return;

    if (recording_start(stream, rec_dir) == -1)
    {
        printf("[%s] Recording disabled: cannot open file in %s\n",
               who, rec_dir);
    }
}


// 녹음 파일에 1프레임 쓰기
// 쓰기 오류(예: 디스크 가득 참)가 나면 이 스트림의 녹음만 멈추고
// 통화는 끊지 않는다. 멈춘 뒤의 recording_write()는 아무 일도 하지 않는다.
static void call_recording_write(
    rec_stream_t stream,
    const int16_t *frame,
    const char *who
)
{
    if (recording_write(stream, frame) == -1)
    {
        printf("[%s] Recording write error, recording stopped\n",
               who);

        recording_stop(stream);
    }
}


// 파이프 테스트용 캡처 프로세스
// 마이크에서 TEST_SECONDS초 동안 읽은 프레임을 파이프에 쓴다.
// 반환값은 자식 프로세스의 종료 코드로 쓰인다 (0 성공, 1 실패).
int run_capture(int fd)
{
    int16_t buffer[FRAME_SIZE];

    int overflow = 0;       // 입력 오버플로 횟수
    int result;
    int status = 0;

    printf("[CAPTURE] PID: %d\n",
           (int)getpid());

    if (capture_init() == -1)
        return 1;

    // 10초 분량 = 16000 * 10 / 512 = 312프레임
    for (int i = 0;
         i < SAMPLE_RATE * TEST_SECONDS / FRAME_SIZE;
         i++)
    {
        // 1프레임(32ms)이 모일 때까지 기다렸다가 읽음
        result = capture_read(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            overflow++;

        // 읽은 프레임을 파이프로 재생 프로세스에 전달
        if (ipc_write(fd, buffer) == -1)
        {
            status = 1;
            break;
        }
    }

    capture_close();

    printf("[CAPTURE] Overflow: %d\n", overflow);

    return status;
}


// 파이프 테스트용 재생 프로세스
// 파이프에서 프레임을 읽어 스피커로 재생한다.
// 캡처 프로세스가 파이프를 닫으면(EOF) 종료한다.
int run_playback(int fd)
{
    int16_t buffer[FRAME_SIZE];

    int underflow = 0;      // 출력 언더플로 횟수
    int result;
    int status = 0;

    printf("[PLAYBACK] PID: %d\n",
           (int)getpid());

    if (playback_init() == -1)
        return 1;

    while (1)
    {
        result = ipc_read(fd, buffer);

        // 1 = EOF: 캡처 프로세스가 끝나서 쓰는 쪽이 닫힘 → 정상 종료
        if (result == 1)
            break;

        if (result == -1)
        {
            status = 1;
            break;
        }

        result = playback_write(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            underflow++;
    }

    playback_close();

    printf("[PLAYBACK] Underflow: %d\n",
           underflow);

    return status;
}


// 공유 메모리를 쓰는 캡처 프로세스 (UDP 통화용)
// 마이크에서 읽은 프레임을 input 링 버퍼에 넣는다.
// 처리 프로세스가 이 링 버퍼에서 꺼내 간다.
int run_capture_shared(ring_buffer_t *ring)
{
    int16_t buffer[FRAME_SIZE * CHANNELS];

    int overflow = 0;
    int result;
    int status = 0;

    printf("[CAPTURE] PID: %d\n",
           (int)getpid());

    if (capture_init() == -1)
        return 1;

    while (running)
    {
        result = capture_read(buffer);

        if (result == -1)
        {
            // 종료 시그널 때문에 읽기가 실패한 경우는 정상 종료로 본다
            if (running)
                status = 1;

            break;
        }

        if (result == 1)
            overflow++;

        // input 링 버퍼에 오디오 쓰기 (빈 칸이 없으면 기다림)
        result = ring_push(
            ring,
            buffer,
            &running
        );

        if (result == -1)
        {
            status = 1;
            break;
        }

        // 1 = 기다리는 중에 종료 요청이 들어옴
        if (result == 1)
            break;
    }

    capture_close();

    printf("[CAPTURE] Overflow: %d\n",
           overflow);

    return status;
}


// 송신 프로세스: output 링 버퍼 → UDP
// 처리 프로세스가 넣어 둔 프레임을 꺼내 상대에게 UDP로 보내고,
// 보낸 소리를 tx.wav에 녹음한다.
int run_sender(
    const char *peer_ip,
    int peer_port,
    const char *rec_dir,
    ring_buffer_t *ring
)
{
    int16_t buffer[FRAME_SIZE * CHANNELS];

    net_sender_t sender;

    int result;
    int status = 0;

    printf("[SENDER] PID: %d, Sending to %s:%d\n",
           (int)getpid(), peer_ip, peer_port);

    // UDP 송신 소켓 생성 및 상대 주소 설정
    if (net_sender_open(
            &sender,
            peer_ip,
            peer_port
        ) == -1)
    {
        return 1;
    }

    // tx.wav 녹음 시작 (내 목소리)
    call_recording_start(
        REC_TX,
        rec_dir,
        "SENDER"
    );

    while (running)
    {
        // output 링 버퍼에서 처리된 오디오 읽기 (없으면 기다림)
        result = ring_pop(
            ring,
            buffer,
            &running
        );

        if (result == 1)
            break;

        if (result == -1)
        {
            status = 1;
            break;
        }

        // [call-ui] 음소거면 무음을 보내고(녹음도 무음), 마이크 레벨을 화면에 공유
        if (g_ui != NULL)
        {
            if (g_ui->muted)
                memset(buffer, 0, sizeof(buffer));
            g_ui->tx_level = ui_frame_level(buffer, FRAME_SIZE);
        }

        // UDP로 오디오 전송 (헤더 + PCM 1프레임 = 패킷 1개)
        if (net_send_frame(&sender, buffer) == -1)
        {
            status = 1;
            break;
        }

        if (g_ui != NULL)                       // [call-ui]
            g_ui->sent = sender.sent;

        // 보낸 오디오를 tx.wav에 녹음
        call_recording_write(
            REC_TX,
            buffer,
            "SENDER"
        );
    }

    // WAV 헤더를 최종 크기로 갱신하고 파일 닫기
    recording_stop(REC_TX);

    net_sender_close(&sender);

    printf("[SENDER] Sent: %u, Send errors: %u\n",
           sender.sent,
           sender.send_errors);

    return status;
}


// 수신 프로세스: UDP → 스피커
// 상대가 보낸 패킷을 받아 재생하고, 받은 소리를 rx.wav에 녹음한다.
int run_receiver(
    int local_port,
    const char *rec_dir
)
{
    int16_t buffer[FRAME_SIZE];

    net_receiver_t receiver;

    // rx.wav에 이미 무음으로 채워 넣은 손실 프레임 수
    // receiver.lost와 비교해 새로 늘어난 손실만큼만 무음을 쓴다.
    uint32_t recorded_lost = 0;

    int underflow = 0;
    int result;
    int status = 0;

    printf("[RECEIVER] PID: %d, Listening on UDP port %d\n",
           (int)getpid(), local_port);

    // UDP 수신 소켓 생성 및 내 포트에 바인드
    if (net_receiver_open(
            &receiver,
            local_port
        ) == -1)
    {
        return 1;
    }

    if (playback_init() == -1)
    {
        net_receiver_close(&receiver);

        return 1;
    }

    // rx.wav 녹음 시작 (상대 목소리)
    call_recording_start(
        REC_RX,
        rec_dir,
        "RECEIVER"
    );

    while (running)
    {
        // 패킷 1개 수신 (최대 NET_RECV_TIMEOUT_MS 동안 기다림)
        result = net_recv_frame(
            &receiver,
            buffer
        );

        if (result == NET_ERROR)
        {
            status = 1;
            break;
        }

        // [call-ui] 수신 통계를 화면에 공유
        if (g_ui != NULL)
        {
            g_ui->lost = receiver.lost;
            g_ui->late = receiver.late;
            g_ui->received = receiver.received;
            g_ui->rx_level = (result == NET_OK)
                ? ui_frame_level(buffer, FRAME_SIZE) : 0;
        }

        // 타임아웃(패킷 없음) 또는 늦게 온/잘못된 패킷은 재생하지 않음
        // 타임아웃 덕분에 패킷이 안 와도 주기적으로 running을 확인할 수 있다
        if (result != NET_OK)
            continue;

        // 손실된 프레임만큼 녹음에 무음 채우기
        // 이렇게 해야 rx.wav가 짧아지지 않고 tx.wav와 시간이 맞는다.
        if (receiver.lost != recorded_lost)
        {
            uint32_t gap;

            gap = receiver.lost - recorded_lost;

            // 순서 번호가 비정상적으로 크게 뛴 경우 무음이 너무 길어지지
            // 않도록 제한 (긴 공백은 recording_write()가 시간 기준으로 채움)
            if (gap > NET_RESYNC_FRAMES)
                gap = NET_RESYNC_FRAMES;

            recording_write_silence(
                REC_RX,
                gap
            );

            recorded_lost = receiver.lost;
        }

        // 받은 오디오를 rx.wav에 녹음
        call_recording_write(
            REC_RX,
            buffer,
            "RECEIVER"
        );

        // 받은 오디오를 스피커로 재생
        result = playback_write(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            underflow++;

        // 약 5초마다 손실률 등 수신 통계 출력
        if (receiver.received %
            STATS_INTERVAL_FRAMES == 0)
        {
            net_receiver_print_stats(&receiver);
        }
    }

    recording_stop(REC_RX);

    playback_close();

    net_receiver_close(&receiver);

    // 통화 종료 시점의 최종 통계
    net_receiver_print_stats(&receiver);

    printf("[RECEIVER] Underflow: %d\n",
           underflow);

    return status;
}


// 모든 자식 프로세스가 끝날 때까지 기다림 (UI를 쓰지 않을 때)
//
// waitpid(..., WNOHANG)으로 20ms마다 각 자식을 확인한다.
//   - 자식 하나가 끝나면(또는 Ctrl+C로 running = 0이 되면)
//     나머지 자식에게 SIGTERM을 보내 통화 전체를 끝낸다.
//     예: 상대와 연결이 끊겨 수신 프로세스가 오류로 끝나면 송신도 멈춰야 함
//   - SIGTERM 후 약 5초(20ms * 250번)가 지나도 남은 자식은 SIGKILL로 강제 종료
//
// 반환값: 0 모든 자식이 정상 종료, 1 하나라도 실패하거나 강제 종료됨
static int wait_call_children(
    pid_t children[],
    int count
)
{
    int remaining = count;      // 아직 끝나지 않은 자식 수

    int failed = 0;
    int stopping = 0;           // SIGTERM을 이미 보냈는지

    int status;
    int stop_checks = 0;        // SIGTERM 이후 확인 횟수 (강제 종료 시점 계산용)

    pid_t pid;

    // 확인 간격 20ms
    struct timespec delay = {
        0,
        20000000L
    };

    while (remaining > 0)
    {
        // 각 자식 프로세스 상태 확인
        for (int i = 0; i < count; i++)
        {
            // 0 이하 = 이미 회수한 자식
            if (children[i] <= 0)
                continue;

            // WNOHANG: 자식이 아직 실행 중이면 기다리지 않고 0을 반환
            pid = waitpid(
                children[i],
                &status,
                WNOHANG
            );

            // 아직 실행 중
            if (pid == 0)
                continue;

            if (pid == -1)
            {
                if (errno == EINTR)
                    continue;

                perror("Wait error");

                failed = 1;
            }
            else
            {
                // 정상 종료(exit)가 아니거나 종료 코드가 0이 아니면 실패
                if (!WIFEXITED(status) ||
                    WEXITSTATUS(status) != 0)
                {
                    failed = 1;
                }
            }

            // 회수 완료 표시 (좀비 프로세스가 남지 않음)
            children[i] = 0;

            remaining--;

            // 자식 하나가 끝났으므로 나머지도 멈추게 함
            running = 0;
        }

        // 남은 자식들에게 종료 시그널 전달 (한 번만)
        if (!running && !stopping)
        {
            stopping = 1;

            for (int i = 0; i < count; i++)
            {
                if (children[i] > 0)
                {
                    kill(
                        children[i],
                        SIGTERM
                    );
                }
            }
        }

        // 약 5초 뒤에도 안 끝난 자식은 강제 종료
        // (SIGKILL은 잡거나 무시할 수 없으므로 반드시 종료됨)
        if (stopping)
        {
            stop_checks++;

            if (stop_checks == 250)
            {
                for (int i = 0; i < count; i++)
                {
                    if (children[i] > 0)
                    {
                        kill(
                            children[i],
                            SIGKILL
                        );

                        failed = 1;
                    }
                }
            }
        }

        if (remaining > 0)
            nanosleep(&delay, NULL);
    }

    return failed;
}


// 공유 메모리를 사용하는 UDP 네트워크 통화
// 반환값: 0 정상 종료, 1 오류
static int run_network_call(
    const char *peer_ip,
    int peer_port,
    int local_port
)
{
    ring_buffer_t input;        // 캡처 → 처리
    ring_buffer_t output;       // 처리 → 송신

    pid_t children[4];          // 자식 프로세스 PID 목록

    int count = 0;              // 실제로 만든 자식 수
    int failed = 0;

    char session_dir[FM_PATH_MAX];

    // 녹음 세션 폴더 경로 (NULL이면 녹음하지 않음)
    const char *rec_dir = NULL;

    install_stop_handler();


    // input 링 버퍼 생성 (공유 메모리 + 세마포어)
    if (ring_create(&input) == -1)
    {
        perror("Input ring creation error");

        return 1;
    }


    // output 링 버퍼 생성
    if (ring_create(&output) == -1)
    {
        perror("Output ring creation error");

        ring_destroy(&input);

        return 1;
    }

    printf("[MAIN] Shared memory created\n");

    printf("[MAIN] Peer: %s:%d, Local port: %d\n",
           peer_ip,
           peer_port,
           local_port);


    // 시스템 로그 열기
    // fork 전에 열어야 자식들이 같은 로그 파일 디스크립터를 물려받는다
    log_open(NULL);

    LOG_INFO(
        "MAIN",
        "Call to %s:%d (local port %d)",
        peer_ip,
        peer_port,
        local_port
    );


    // 녹음 세션 폴더 생성: recordings/YYYY-MM-DD/session_HHMMSS
    if (fm_create_session_dir(
            NULL,
            session_dir,
            sizeof(session_dir)
        ) == 0)
    {
        rec_dir = session_dir;

        printf("[MAIN] Recording to %s/\n",
               rec_dir);
    }
    else
    {
        printf("[MAIN] Recording disabled\n");
    }

    // 통화 시작 시각 기록 (tx.wav, rx.wav의 공통 시간 기준)
    // fork 전에 기록해야 송신·수신 프로세스가 같은 값을 물려받는다
    recording_set_call_start();

    // [call-ui] 자식과 공유할 화면 상태 생성 (fork 전)
    if (ui_enabled() && (g_ui = ui_shared_create()) != NULL)
        g_ui->recording = (rec_dir != NULL);


    // 자식 프로세스 4개 생성
    // 수신 프로세스를 먼저 만들어 포트를 일찍 열어 둔다
    // (상대가 먼저 보내기 시작해도 패킷을 받을 수 있도록)
    for (int i = 0; i < 4; i++)
    {
        // 생성 도중 Ctrl+C가 들어오면 더 만들지 않음
        if (!running)
            break;

        pid_t pid = fork();

        if (pid == -1)
        {
            perror("Fork error");

            failed = 1;

            // 이미 만든 자식들도 종료되도록 함
            running = 0;

            break;
        }


        // 자식 프로세스: 맡은 역할의 함수를 실행하고 그 결과로 exit
        if (pid == 0)
        {
            int result = 1;

            // [call-ui] 자식의 printf 출력이 화면을 깨뜨리지 않게 숨김
            if (g_ui != NULL)                   // [call-ui]
                ui_child_quiet();

            switch (i)
            {
                case 0:

                    // 수신 프로세스: UDP → 스피커
                    result = run_receiver(
                        local_port,
                        rec_dir
                    );

                    break;


                case 1:

                    // 송신 프로세스: output 링 버퍼 → UDP
                    result = run_sender(
                        peer_ip,
                        peer_port,
                        rec_dir,
                        &output
                    );

                    break;


                case 2:

                    // 처리 프로세스: input 링 버퍼 → output 링 버퍼
                    result = processing_run(
                        &input,
                        &output,
                        &running
                    );

                    break;


                case 3:

                    // 캡처 프로세스: 마이크 → input 링 버퍼
                    result = run_capture_shared(
                        &input
                    );

                    break;
            }

            // 자식은 여기서 끝남 (부모의 for 루프로 돌아가지 않음)
            exit(result);
        }


        // 부모 프로세스: 자식 PID 저장
        children[count] = pid;

        count++;

        printf("[MAIN] Child %d PID: %d\n",
               count,
               (int)pid);
    }


    printf("[MAIN] Press Ctrl+C to end the call.\n");


    // [call-ui] 터미널이면 화면 루프가 waitpid 대기를 대신함
    if (g_ui != NULL)
    {
        if (ui_run(g_ui, children, count, &running,
                   peer_ip, peer_port, rec_dir) != 0)
            failed = 1;

        ui_print_summary(g_ui, rec_dir);
        ui_shared_destroy(g_ui);
        g_ui = NULL;
    }
    // 터미널이 아니면 자식 프로세스 종료를 기다림
    else if (wait_call_children(
            children,
            count
        ) != 0)
    {
        failed = 1;
    }

    printf("[MAIN] All processes terminated.\n");


    // 공유 메모리와 세마포어 해제
    // 모든 자식이 끝난 뒤에 해야 사용 중인 자원을 지우지 않는다
    ring_destroy(&input);

    ring_destroy(&output);

    printf("[MAIN] Shared memory released.\n");


    // 녹음 마무리: tx.wav + rx.wav → mix.wav, info.txt 작성
    // 오류로 끝난 통화라도 녹음된 부분은 남긴다
    if (rec_dir != NULL)
    {
        if (recording_finalize(
                rec_dir,
                peer_ip
            ) == 0)
        {
            printf("[MAIN] Recording saved: %s/%s\n",
                   rec_dir,
                   REC_MIX_FILE);
        }
        else
        {
            printf("[MAIN] Recording finalize error\n");
        }
    }


    // 시스템 로그 닫기
    LOG_INFO(
        "MAIN",
        "Call ended%s",
        failed ? " with an error" : ""
    );

    log_close();


    if (failed)
    {
        printf("[MAIN] Call ended with an error.\n");

        return 1;
    }

    printf("[MAIN] Call ended.\n");

    return 0;
}


// 포트 번호 문자열을 정수로 변환
// 숫자가 아닌 문자가 섞였거나 범위(1~65535)를 벗어나면 -1
static int parse_port(const char *text)
{
    char *end;

    long port;

    // strtol은 범위 초과를 errno로만 알려 주므로 미리 0으로 초기화
    errno = 0;

    port = strtol(text, &end, 10);

    // *end != '\0' : "50a"처럼 숫자 뒤에 다른 문자가 남은 경우
    if (errno != 0 ||
        *end != '\0' ||
        port < 1 ||
        port > 65535)
    {
        return -1;
    }

    return (int)port;
}


// 프로그램 사용법 출력
static void print_usage(const char *prog)
{
    fprintf(
        stderr,
        "Usage:\n"
        "  %s                                   "
        "local loopback test (%d s)\n"
        "  %s <peer_ip> [peer_port] [local_port] "
        "UDP voice call (default port %d)\n",
        prog,
        TEST_SECONDS,
        prog,
        DEFAULT_PORT
    );
}


// 파이프를 사용하는 로컬 루프백 테스트
// 마이크 → 파이프 → 스피커 경로가 동작하는지 혼자서 확인할 수 있다.
static int run_loopback_test(void)
{
    int pipefd[2];

    pid_t capture_pid;
    pid_t playback_pid;

    int capture_status;
    int playback_status;


    // 파이프 생성 (pipefd[0] 읽기, pipefd[1] 쓰기)
    if (ipc_create(pipefd) == -1)
        return 1;


    // 캡처 프로세스 생성
    capture_pid = fork();

    if (capture_pid == -1)
    {
        perror("Capture fork error");

        ipc_close(pipefd[0]);
        ipc_close(pipefd[1]);

        return 1;
    }


    // 캡처 자식: 쓰기 끝만 사용하므로 읽기 끝은 닫는다
    if (capture_pid == 0)
    {
        ipc_close(pipefd[0]);

        int result = run_capture(pipefd[1]);

        ipc_close(pipefd[1]);

        exit(result);
    }


    // 재생 프로세스 생성
    playback_pid = fork();

    if (playback_pid == -1)
    {
        perror("Playback fork error");

        ipc_close(pipefd[0]);
        ipc_close(pipefd[1]);

        // 이미 만든 캡처 프로세스를 끝내고 회수
        kill(capture_pid, SIGTERM);

        waitpid(capture_pid, NULL, 0);

        return 1;
    }


    // 재생 자식: 읽기 끝만 사용하므로 쓰기 끝은 닫는다
    // (쓰기 끝을 열어 두면 캡처가 끝나도 EOF를 받지 못해 영원히 기다림)
    if (playback_pid == 0)
    {
        ipc_close(pipefd[1]);

        int result = run_playback(pipefd[0]);

        ipc_close(pipefd[0]);

        exit(result);
    }


    // 부모는 파이프를 쓰지 않으므로 양쪽 끝을 모두 닫는다
    // 그래야 캡처 자식이 끝났을 때 쓰는 쪽이 모두 닫혀 재생 자식이 EOF를 받는다
    ipc_close(pipefd[0]);
    ipc_close(pipefd[1]);

    printf("[MAIN] Capture PID: %d\n",
           (int)capture_pid);

    printf("[MAIN] Playback PID: %d\n",
           (int)playback_pid);


    // 두 자식 프로세스가 끝날 때까지 기다림
    if (waitpid(capture_pid, &capture_status, 0) == -1)
    {
        perror("Capture wait error");

        kill(playback_pid, SIGTERM);
        waitpid(playback_pid, NULL, 0);

        return 1;
    }

    if (waitpid(playback_pid, &playback_status, 0) == -1)
    {
        perror("Playback wait error");

        return 1;
    }


    // 두 자식 모두 정상 종료(exit 코드 0)했는지 확인
    if (!WIFEXITED(capture_status) ||
        WEXITSTATUS(capture_status) != 0 ||
        !WIFEXITED(playback_status) ||
        WEXITSTATUS(playback_status) != 0)
    {
        printf("[MAIN] Audio test failed.\n");

        return 1;
    }

    printf("[MAIN] All processes terminated.\n");

    printf("[MAIN] Audio test completed.\n");

    return 0;
}


// 메인 프로세스
int main(int argc, char *argv[])
{
    int peer_port = DEFAULT_PORT;
    int local_port = DEFAULT_PORT;


    // 표준 출력 버퍼링 끄기
    // 버퍼에 남은 내용이 fork() 때 자식에게 복사되어 두 번 출력되는 것을
    // 막고, 여러 프로세스의 출력이 일어난 순서대로 바로 보이게 한다.
    setvbuf(stdout, NULL, _IONBF, 0);


    // SIGPIPE 무시
    // 읽는 쪽이 닫힌 파이프에 쓰면 기본 동작은 프로세스 강제 종료인데,
    // 무시하면 write()가 EPIPE 오류를 반환해 코드에서 처리할 수 있다.
    signal(SIGPIPE, SIG_IGN);


    // 인자 개수 확인 (프로그램 이름 포함 최대 4개)
    if (argc > 4)
    {
        print_usage(argv[0]);

        return 1;
    }


    // 상대 IP 주소 형식 확인 (IPv4 점 표기, 예: 192.168.0.10)
    if (argc >= 2)
    {
        struct in_addr addr;

        if (inet_pton(
                AF_INET,
                argv[1],
                &addr
            ) != 1)
        {
            fprintf(
                stderr,
                "Invalid peer IP address: %s\n",
                argv[1]
            );

            print_usage(argv[0]);

            return 1;
        }
    }


    // 상대 포트 확인
    if (argc >= 3 &&
        (peer_port = parse_port(argv[2])) == -1)
    {
        fprintf(
            stderr,
            "Invalid peer port: %s\n",
            argv[2]
        );

        return 1;
    }


    // 내 포트는 따로 지정하지 않으면 상대 포트와 같게 설정
    local_port = peer_port;


    // 내 포트 확인
    // 한 컴퓨터에서 두 프로그램을 띄울 때는 포트를 서로 다르게 지정해야 함
    // 예: ./voicechat 127.0.0.1 5001 5000  /  ./voicechat 127.0.0.1 5000 5001
    if (argc == 4 &&
        (local_port = parse_port(argv[3])) == -1)
    {
        fprintf(
            stderr,
            "Invalid local port: %s\n",
            argv[3]
        );

        return 1;
    }


    printf("=== UNIX Voice Communication ===\n");

    printf("[MAIN] PID: %d\n",
           (int)getpid());


    // 인자가 없으면 로컬 파이프 테스트 실행
    if (argc == 1)
        return run_loopback_test();


    // 인자가 있으면 공유 메모리 + UDP 네트워크 통화 실행
    return run_network_call(
        argv[1],
        peer_port,
        local_port
    );
}
