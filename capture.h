/*
 * capture.h - 마이크 입력(캡처) 모듈
 *
 * PortAudio를 이용해 기본 입력 장치(마이크)에서 소리를 읽어 온다.
 * 한 번 읽을 때마다 FRAME_SIZE개의 16비트 샘플(1프레임, 32ms)을 받는다.
 */

#ifndef CAPTURE_H
#define CAPTURE_H

#include <stdint.h>
#include "config.h"

// 캡처 함수 선언
// capture_init  : PortAudio 초기화 후 마이크 스트림을 열고 시작 (실패 시 -1)
// capture_read  : 1프레임을 buffer에 읽음 (0 정상, 1 입력 오버플로, -1 오류)
// capture_close : 스트림을 멈추고 닫은 뒤 PortAudio 종료
int capture_init(void);
int capture_read(int16_t *buffer);
void capture_close(void);

#endif
