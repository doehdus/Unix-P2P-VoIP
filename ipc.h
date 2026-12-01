/*
 * ipc.h - 파이프(pipe)를 이용한 프로세스 간 통신 모듈
 *
 * 로컬 루프백 테스트에서 캡처 프로세스가 읽은 오디오 프레임을
 * 재생 프로세스로 넘길 때 사용한다. 파이프는 커널이 관리하는
 * 단방향 바이트 통로로, fork() 후 부모·자식이 양 끝을 나눠 갖는다.
 */

#ifndef IPC_H
#define IPC_H

#include <stdint.h>
#include "config.h"

// IPC 함수 선언
// ipc_create : pipe()로 파이프 생성 (pipefd[0] 읽기 끝, pipefd[1] 쓰기 끝)
// ipc_write  : 1프레임(FRAME_BYTES 바이트)을 끝까지 씀 (0 정상, -1 오류)
// ipc_read   : 1프레임을 끝까지 읽음 (0 정상, 1 파이프 종료(EOF), -1 오류)
// ipc_close  : 파이프의 한쪽 끝(파일 디스크립터)을 닫음
int ipc_create(int pipefd[2]);
int ipc_write(int fd, const int16_t *buffer);
int ipc_read(int fd, int16_t *buffer);
void ipc_close(int fd);

#endif
