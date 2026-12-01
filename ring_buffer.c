/*
 * ring_buffer.c - 공유 메모리 + 세마포어 기반 링 버퍼 구현
 *
 * 동작 원리는 ring_buffer.h 상단 설명 참고.
 * 사용한 시스템 호출:
 *   shmget/shmat/shmdt/shmctl : 공유 메모리 생성·연결·분리·삭제
 *   semget/semctl/semop       : 세마포어 생성·초기화·P/V 연산
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>

#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/sem.h>

#include "ring_buffer.h"

// 세마포어 집합 안에서의 번호
#define SEM_EMPTY 0     // 비어 있는 칸 수
#define SEM_FULL 1      // 데이터가 들어 있는 칸 수
#define SEM_COUNT 2     // 세마포어 개수


// semctl()의 네 번째 인자로 쓰는 공용체
// POSIX 규격상 프로그램이 직접 정의해야 한다 (시스템 헤더에 없을 수 있음)
union ring_semun
{
    int val;                    // SETVAL용 값
    struct semid_ds *buf;       // IPC_STAT/IPC_SET용 버퍼
    unsigned short *array;      // GETALL/SETALL용 배열
};


// 공유 메모리와 세마포어 생성
// 반환값: 0 성공, -1 실패 (중간에 실패하면 만든 자원을 모두 정리)
int ring_create(ring_buffer_t *ring)
{
    union ring_semun arg;

    unsigned short values[SEM_COUNT];

    int saved;

    // 실패 시 ring_destroy()가 "만들지 않은 자원"을 구분할 수 있도록
    // 먼저 모두 무효값으로 초기화
    ring->shmid = -1;
    ring->semid = -1;
    ring->data = NULL;


    // System V 공유 메모리 생성
    // IPC_PRIVATE: 이 프로세스와 fork로 만든 자식만 쓰는 새 공유 메모리
    // 0600: 소유자만 읽기/쓰기 가능
    ring->shmid = shmget(
        IPC_PRIVATE,
        sizeof(ring_data_t),
        IPC_CREAT | 0600
    );

    if (ring->shmid == -1)
        return -1;


    // 공유 메모리를 이 프로세스의 주소 공간에 붙임
    // NULL: 커널이 적당한 주소를 고름, 0: 읽기/쓰기 모두 허용
    ring->data = shmat(
        ring->shmid,
        NULL,
        0
    );

    // shmat()은 실패 시 NULL이 아니라 (void *)-1을 반환한다
    if (ring->data == (void *)-1)
    {
        ring->data = NULL;

        goto fail;
    }


    // 공유 메모리 초기화 (read_pos = write_pos = 0, 모든 샘플 0)
    memset(
        ring->data,
        0,
        sizeof(ring_data_t)
    );


    // System V 세마포어 집합 생성 (EMPTY, FULL 두 개)
    ring->semid = semget(
        IPC_PRIVATE,
        SEM_COUNT,
        IPC_CREAT | 0600
    );

    if (ring->semid == -1)
        goto fail;


    // 세마포어 초기값 설정
    // 처음에는 모든 칸이 비어 있으므로 EMPTY = 칸 수, FULL = 0
    values[SEM_EMPTY] = RING_BUFFER_SIZE;
    values[SEM_FULL] = 0;

    arg.array = values;

    // SETALL: 집합 안의 모든 세마포어 값을 한 번에 설정
    if (semctl(
            ring->semid,
            0,
            SETALL,
            arg
        ) == -1)
    {
        goto fail;
    }

    return 0;


fail:

    // ring_destroy() 안의 시스템 호출이 errno를 덮어쓸 수 있으므로
    // 원래 실패 원인을 저장해 두었다가 되돌린다
    saved = errno;

    ring_destroy(ring);

    errno = saved;

    return -1;
}


// 공유 메모리와 세마포어 해제
// 만들어진 자원만 골라서 정리하므로 생성 도중 실패한 경우에도 호출 가능
void ring_destroy(ring_buffer_t *ring)
{
    // 세마포어 집합 제거 (IPC_RMID는 즉시 삭제됨)
    if (ring->semid != -1)
    {
        if (semctl(
                ring->semid,
                0,
                IPC_RMID
            ) == -1)
        {
            perror("Semaphore removal error");
        }

        ring->semid = -1;
    }


    // 공유 메모리 삭제 예약
    // IPC_RMID를 해도 아직 붙어 있는 프로세스가 있으면 즉시 사라지지 않고,
    // 마지막 프로세스가 분리(shmdt)될 때 실제로 삭제된다.
    if (ring->shmid != -1)
    {
        if (shmctl(
                ring->shmid,
                IPC_RMID,
                NULL
            ) == -1)
        {
            perror("Shared memory removal error");
        }

        ring->shmid = -1;
    }


    // 이 프로세스에서 공유 메모리 분리
    if (ring->data != NULL)
    {
        if (shmdt(ring->data) == -1)
            perror("Shared memory detach error");

        ring->data = NULL;
    }
}


// 세마포어 V 연산 (값을 1 증가 = 칸 하나 반납)
// 반환값: 0 성공, -1 실패
static int signal_slot(
    int semid,
    unsigned short number
)
{
    struct sembuf operation;

    operation.sem_num = number;     // 대상 세마포어 번호
    operation.sem_op = 1;           // +1
    operation.sem_flg = 0;

    // 시그널로 중단(EINTR)되면 성공할 때까지 다시 시도
    while (semop(
               semid,
               &operation,
               1
           ) == -1)
    {
        if (errno != EINTR)
            return -1;
    }

    return 0;
}


// 세마포어 P 연산 (값을 1 감소 = 칸 하나 확보, 0이면 기다림)
//
// 일반적인 블로킹 semop()을 쓰면, 종료 요청(*running = 0)이 와도
// 상대 프로세스가 V 연산을 해 주기 전까지 영원히 멈춰 있을 수 있다.
// 그래서 IPC_NOWAIT로 "바로 확보할 수 있으면 확보, 아니면 즉시 실패"하게
// 하고, 실패하면 2ms 쉬었다가 *running을 확인한 뒤 다시 시도한다.
//
// 반환값: 0 확보 성공, 1 종료 요청으로 중단, -1 오류
static int wait_slot(
    int semid,
    unsigned short number,
    const volatile sig_atomic_t *running
)
{
    struct sembuf operation;

    // 재시도 간격 2ms (1프레임 32ms보다 충분히 짧음)
    const struct timespec delay = {
        0,
        2000000L
    };

    operation.sem_num = number;
    operation.sem_op = -1;              // -1
    operation.sem_flg = IPC_NOWAIT;     // 기다리지 않고 즉시 반환


    while (*running)
    {
        if (semop(
                semid,
                &operation,
                1
            ) == 0)
        {
            // 칸을 확보한 직후 종료 요청이 들어온 경우:
            // 사용하지 않을 칸이므로 V 연산으로 되돌려 놓고 중단
            if (!*running)
            {
                if (signal_slot(
                        semid,
                        number
                    ) == -1)
                {
                    return -1;
                }

                return 1;
            }

            return 0;
        }


        // 시그널로 중단된 경우 바로 다시 시도
        if (errno == EINTR)
            continue;

        // EAGAIN(지금은 칸이 없음)이 아닌 오류는 진짜 실패
        if (errno != EAGAIN)
            return -1;

        // 칸이 없으면 잠깐 쉬었다가 다시 확인
        nanosleep(&delay, NULL);
    }

    // 기다리는 동안 종료 요청이 들어옴
    return 1;
}


// 오디오 1프레임 쓰기 (생산자)
int ring_push(
    ring_buffer_t *ring,
    const int16_t *frame,
    const volatile sig_atomic_t *running
)
{
    int result;

    // EMPTY 세마포어 P 연산: 빈 칸 하나 확보 (없으면 기다림)
    result = wait_slot(
        ring->semid,
        SEM_EMPTY,
        running
    );

    if (result != 0)
        return result;


    // PCM 데이터를 공유 메모리의 쓰기 위치 칸에 복사
    memcpy(
        ring->data->frames[ring->data->write_pos],
        frame,
        FRAME_BYTES
    );


    // 쓰기 위치를 다음 칸으로 이동 (끝에 닿으면 0번 칸으로 돌아감 = 원형)
    ring->data->write_pos =
        (ring->data->write_pos + 1)
        % RING_BUFFER_SIZE;


    // FULL 세마포어 V 연산: 데이터가 한 칸 늘었다고 소비자에게 알림
    if (signal_slot(
            ring->semid,
            SEM_FULL
        ) == -1)
    {
        return -1;
    }

    return 0;
}


// 오디오 1프레임 읽기 (소비자)
int ring_pop(
    ring_buffer_t *ring,
    int16_t *frame,
    const volatile sig_atomic_t *running
)
{
    int result;

    // FULL 세마포어 P 연산: 데이터가 든 칸 하나 확보 (없으면 기다림)
    result = wait_slot(
        ring->semid,
        SEM_FULL,
        running
    );

    if (result != 0)
        return result;


    // 공유 메모리의 읽기 위치 칸에서 PCM 데이터를 복사해 옴
    memcpy(
        frame,
        ring->data->frames[ring->data->read_pos],
        FRAME_BYTES
    );


    // 읽기 위치를 다음 칸으로 이동 (원형)
    ring->data->read_pos =
        (ring->data->read_pos + 1)
        % RING_BUFFER_SIZE;


    // EMPTY 세마포어 V 연산: 빈 칸이 하나 늘었다고 생산자에게 알림
    if (signal_slot(
            ring->semid,
            SEM_EMPTY
        ) == -1)
    {
        return -1;
    }

    return 0;
}
