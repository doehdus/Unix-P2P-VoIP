/*
 * processing.h - 오디오 처리 프로세스
 *
 * 캡처 프로세스와 송신 프로세스 사이에 끼어 있는 중간 단계이다.
 *
 *   [캡처] --input 링 버퍼--> [처리] --output 링 버퍼--> [송신]
 *
 * 입력 링 버퍼에서 프레임을 꺼내 가공한 뒤 출력 링 버퍼에 넣는다.
 * 볼륨 조절, 잡음 제거 같은 처리를 processing_apply()에 추가하면
 * 다른 프로세스를 고치지 않고 기능을 넣을 수 있다.
 */

#ifndef PROCESSING_H
#define PROCESSING_H

#include "ring_buffer.h"

// 오디오 1프레임(FRAME_SIZE 샘플)을 제자리에서 가공
void processing_apply(int16_t *frame);

// 처리 프로세스의 메인 루프
// input에서 꺼내 processing_apply()를 거친 뒤 output에 넣기를 반복한다.
// *running이 0이 되면(종료 요청) 루프를 끝낸다.
// 반환값: 0 정상 종료, 1 오류 (자식 프로세스의 종료 코드로 사용)
int processing_run(
        ring_buffer_t *input,
        ring_buffer_t *output,
        const volatile sig_atomic_t *running
);

#endif
