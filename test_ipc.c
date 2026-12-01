/*
 * test_ipc.c - 공유 메모리 링 버퍼 + 처리 프로세스 단독 테스트
 *
 * 마이크·스피커 없이 System V IPC 경로만 시험한다.
 *
 *   [부모] --input 링 버퍼--> [처리 자식] --output 링 버퍼--> [부모]
 *
 * 부모가 번호가 매겨진 테스트 프레임을 input에 넣고, 처리 프로세스를
 * 거쳐 output에서 꺼낸 값이 그대로인지 확인한다.
 * 프레임 수(128)가 링 버퍼 칸 수(16)보다 많으므로, 쓰기·읽기 위치가
 * 끝에서 0번 칸으로 돌아가는 경우(wrap-around)도 함께 검사된다.
 */

#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "config.h"
#include "ring_buffer.h"
#include "processing.h"

// 주고받을 테스트 프레임 수
#define TEST_FRAMES 128

// 1 = 계속, 0 = 종료 요청 (시그널 핸들러에서 변경)
static volatile sig_atomic_t running = 1;


// 종료 시그널 핸들러
static void handle_stop(int sig)
{
    (void)sig;

    running = 0;
}


// 테스트용 오디오 데이터 만들기
// number번 프레임의 i번째 샘플 = number + i (프레임마다 다른 값이 되도록)
static void make_frame(int16_t *frame, int number)
{
    for (int i = 0; i < FRAME_SIZE * CHANNELS; i++)
    {
        frame[i] = number + i;
    }
}


// 받은 오디오 데이터가 make_frame()으로 만든 값과 같은지 확인
// 반환값: 0 일치, -1 불일치
static int check_frame(int16_t *frame, int number)
{
    for (int i = 0; i < FRAME_SIZE * CHANNELS; i++)
    {
        if (frame[i] != number + i)
            return -1;
    }

    return 0;
}


int main(void)
{
    ring_buffer_t input;
    ring_buffer_t output;

    int16_t frame[FRAME_SIZE * CHANNELS];

    pid_t pid;
    int status;
    int failed = 0;

    // SIGTERM/SIGINT: 종료 요청, SIGALRM: 제한 시간 초과
    signal(SIGTERM, handle_stop);
    signal(SIGINT, handle_stop);
    signal(SIGALRM, handle_stop);

    printf("=== IPC Test ===\n");


    // input 링 버퍼 생성
    if (ring_create(&input) == -1)
    {
        perror("Input ring creation error");

        return 1;
    }

    printf("[PASS] Input shared memory created\n");


    // output 링 버퍼 생성
    if (ring_create(&output) == -1)
    {
        perror("Output ring creation error");

        ring_destroy(&input);

        return 1;
    }

    printf("[PASS] Output shared memory created\n");


    // 처리 프로세스 생성
    // fork 전에 만든 공유 메모리와 세마포어는 자식도 그대로 사용할 수 있다
    pid = fork();

    if (pid == -1)
    {
        perror("Fork error");

        ring_destroy(&input);
        ring_destroy(&output);

        return 1;
    }


    // 자식 프로세스: input → output으로 프레임을 옮기는 처리 루프 실행
    if (pid == 0)
    {
        int result;

        result = processing_run(
            &input,
            &output,
            &running
        );

        _exit(result);
    }


    printf("[PASS] Processing process created\n");

    // 테스트가 너무 오래 걸리면(교착 상태 등) 10초 뒤 SIGALRM으로 중단
    alarm(10);


    // 테스트 프레임을 하나씩 보내고 받아서 비교
    for (int i = 0; i < TEST_FRAMES; i++)
    {
        make_frame(frame, i);

        if (ring_push(&input, frame, &running) != 0)
        {
            printf("[FAIL] Ring push error\n");

            failed = 1;
            break;
        }


        if (ring_pop(&output, frame, &running) != 0)
        {
            printf("[FAIL] Ring pop error\n");

            failed = 1;
            break;
        }


        if (check_frame(frame, i) == -1)
        {
            printf("[FAIL] Frame %d mismatch\n", i);

            failed = 1;
            break;
        }
    }

    // 제한 시간 타이머 해제
    alarm(0);


    if (!failed)
    {
        printf("[PASS] %d PCM frames transferred\n",
               TEST_FRAMES);

        printf("[PASS] Audio data integrity\n");

        printf("[PASS] Ring buffer wrap-around\n");
    }


    // 처리 프로세스에 종료 시그널을 보내고 회수
    kill(pid, SIGTERM);

    if (waitpid(pid, &status, 0) == -1)
    {
        perror("Wait error");

        return 1;
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        printf("[FAIL] Processing termination\n");

        failed = 1;
    }
    else
    {
        printf("[PASS] Processing process terminated\n");
    }


    // 공유 자원(공유 메모리, 세마포어) 해제
    // 해제하지 않으면 프로세스가 끝나도 시스템에 남는다 (ipcs 명령으로 확인 가능)
    ring_destroy(&input);
    ring_destroy(&output);

    printf("[PASS] Shared resources cleanup called\n");


    if (failed)
    {
        printf("=== TEST FAILED ===\n");

        return 1;
    }

    printf("=== ALL TESTS PASSED ===\n");

    return 0;
}
