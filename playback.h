/*
 * playback.h - 스피커 출력(재생) 모듈
 *
 * PortAudio를 이용해 기본 출력 장치(스피커/이어폰)로 소리를 내보낸다.
 * 한 번 쓸 때마다 FRAME_SIZE개의 16비트 샘플(1프레임, 32ms)을 재생한다.
 */

#ifndef PLAYBACK_H
#define PLAYBACK_H

#include <stdint.h>
#include "config.h"

// 재생 함수 선언
// playback_init  : PortAudio 초기화 후 출력 스트림을 열고 시작 (실패 시 -1)
// playback_write : 1프레임을 재생 (0 정상, 1 출력 언더플로, -1 오류)
// playback_close : 스트림을 멈추고 닫은 뒤 PortAudio 종료
int playback_init(void);
int playback_write(const int16_t *buffer);
void playback_close(void);

#endif
