/*
 * ipc.c - 파이프(pipe)를 이용한 프로세스 간 통신 구현
 *
 * 파이프의 read()/write()는 요청한 바이트 수보다 적게 처리하고
 * 반환할 수 있다(부분 읽기/쓰기). 오디오 프레임은 1024바이트가
 * 한 덩어리로 맞아야 하므로, 한 프레임이 다 처리될 때까지 반복한다.
 */

#include <stdio.h>
#include <unistd.h>
#include <errno.h>

#include "config.h"
#include "ipc.h"


// 파이프 생성
// pipefd[0]: 읽기 전용 끝, pipefd[1]: 쓰기 전용 끝
// fork() 후 자식 프로세스도 같은 파이프를 물려받는다.
// 반환값: 0 성공, -1 실패
int ipc_create(int pipefd[2])
{
    if (pipe(pipefd) == -1)
    {
        perror("Pipe creation error");
        return -1;
    }

    return 0;
}


// 오디오 1프레임을 파이프에 쓰기
// 반환값: 0 성공, -1 실패 (읽는 쪽이 닫혀 있으면 EPIPE로 실패)
int ipc_write(int fd, const int16_t *buffer)
{
    // 샘플 배열을 바이트 단위로 다루기 위해 char 포인터로 변환
    const char *data = (const char *)buffer;

    int total = 0;          // 지금까지 쓴 바이트 수
    ssize_t result;

    // FRAME_BYTES(1024바이트)를 모두 쓸 때까지 반복 (부분 쓰기 대비)
    while (total < FRAME_BYTES)
    {
        result = write(
            fd,
            data + total,
            FRAME_BYTES - total
        );

        if (result == -1)
        {
            // 시그널 때문에 중단된 경우 다시 시도
            if (errno == EINTR)
                continue;

            perror("IPC Write Error");
            return -1;
        }

        // 아무것도 쓰지 못한 경우: 더 진행할 수 없으므로 실패 처리
        if (result == 0)
            return -1;

        total += result;
    }

    return 0;
}


// 파이프에서 오디오 1프레임 읽기
// 반환값: 0 성공, 1 파이프 종료(쓰는 쪽이 모두 닫힘), -1 실패
int ipc_read(int fd, int16_t *buffer)
{
    char *data = (char *)buffer;

    int total = 0;          // 지금까지 읽은 바이트 수
    ssize_t result;

    // FRAME_BYTES(1024바이트)를 모두 읽을 때까지 반복 (부분 읽기 대비)
    while (total < FRAME_BYTES)
    {
        result = read(
            fd,
            data + total,
            FRAME_BYTES - total
        );

        if (result == -1)
        {
            // 시그널 때문에 중단된 경우 다시 시도
            if (errno == EINTR)
                continue;

            perror("IPC Read Error");
            return -1;
        }

        // read()가 0을 반환 = EOF: 쓰는 쪽 디스크립터가 모두 닫힘
        if (result == 0)
        {
            // 프레임 경계에서 끝났으면 정상 종료
            if (total == 0)
                return 1;

            // 프레임 중간에서 끊겼으면 데이터가 잘린 것이므로 오류
            fprintf(stderr, "Incomplete audio frame\n");
            return -1;
        }

        total += result;
    }

    return 0;
}


// 파이프 디스크립터 닫기
// 사용하지 않는 끝을 닫아 두어야 상대가 EOF를 정상적으로 감지할 수 있다
void ipc_close(int fd)
{
    close(fd);
}
