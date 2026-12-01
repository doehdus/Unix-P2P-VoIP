/*
 * ring_buffer.h - 공유 메모리 + 세마포어 기반 링 버퍼
 *
 * 서로 다른 프로세스(fork로 만든 부모·자식) 사이에서 오디오 프레임을
 * 주고받기 위한 원형 큐이다.
 *   - 프레임 데이터: System V 공유 메모리(shmget/shmat)에 저장
 *   - 동기화      : System V 세마포어(semget/semop) 2개
 *       EMPTY = 비어 있는 칸 수 (처음 RING_BUFFER_SIZE)
 *       FULL  = 데이터가 찬 칸 수 (처음 0)
 * 고전적인 생산자-소비자 문제의 해법과 같다. 생산자는 EMPTY를 하나
 * 줄이고(P) 쓴 뒤 FULL을 하나 늘리고(V), 소비자는 그 반대로 한다.
 * 링 버퍼 하나에는 쓰는 프로세스 1개, 읽는 프로세스 1개만 붙는다고
 * 가정한다(그래서 read_pos/write_pos에 별도 잠금이 필요 없다).
 */

#ifndef RING_BUFFER_H
#define RING_BUFFER_H

#include <stdint.h>
#include <signal.h>

#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/sem.h>

#include "config.h"


// 공유 메모리에 실제로 올라가는 데이터
// 이 구조체 전체가 shmget()으로 만든 한 덩어리 메모리에 들어간다.
typedef struct
{
    unsigned int read_pos;      // 다음에 읽을 칸 번호 (소비자만 변경)
    unsigned int write_pos;     // 다음에 쓸 칸 번호 (생산자만 변경)

    // RING_BUFFER_SIZE개의 칸, 칸마다 오디오 1프레임
    int16_t frames[RING_BUFFER_SIZE]
                  [FRAME_SIZE * CHANNELS];

} ring_data_t;


// 각 프로세스가 링 버퍼를 다루기 위해 들고 있는 핸들
// fork() 후에도 shmid/semid와 붙여 둔 주소(data)가 그대로 유효하다.
typedef struct
{
    int shmid;                  // 공유 메모리 ID (shmget 반환값)
    int semid;                  // 세마포어 집합 ID (semget 반환값)

    ring_data_t *data;          // shmat()으로 붙인 공유 메모리 주소

} ring_buffer_t;


// 공유 메모리와 세마포어를 만들고 초기화 (fork 전에 부모가 호출)
// 반환값: 0 성공, -1 실패 (errno 유지)
int ring_create(ring_buffer_t *ring);

// 세마포어와 공유 메모리를 시스템에서 제거 (모든 자식 종료 후 부모가 호출)
void ring_destroy(ring_buffer_t *ring);

// 프레임 하나를 넣음. 빈 칸이 없으면 생길 때까지 기다린다.
// *running이 0이 되면 기다림을 멈춘다.
// 반환값: 0 성공, 1 종료 요청으로 중단, -1 오류
int ring_push(
    ring_buffer_t *ring,
    const int16_t *frame,
    const volatile sig_atomic_t *running
);

// 프레임 하나를 꺼냄. 데이터가 없으면 들어올 때까지 기다린다.
// 반환값: 0 성공, 1 종료 요청으로 중단, -1 오류
int ring_pop(
    ring_buffer_t *ring,
    int16_t *frame,
    const volatile sig_atomic_t *running
);

#endif
