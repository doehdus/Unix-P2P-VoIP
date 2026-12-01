/*
 * processing.c - 오디오 처리 프로세스 구현
 *
 * 캡처 → (input 링 버퍼) → 처리 → (output 링 버퍼) → 송신
 * 구조에서 가운데 "처리" 단계를 담당한다.
 */

#include <stdio.h>
#include <unistd.h>

#include "processing.h"


// 오디오 1프레임 가공
// 현재는 아무 처리도 하지 않고 그대로 통과시킨다(pass-through).
// 볼륨 증폭, 노이즈 게이트 등의 처리를 넣을 자리이다.
void processing_apply(int16_t *frame)
{
    // 사용하지 않는 매개변수 경고(-Wunused-parameter) 방지
    (void)frame;
}


// 처리 자식 프로세스
int processing_run(
    ring_buffer_t *input,
    ring_buffer_t *output,
    const volatile sig_atomic_t *running
)
{
    int16_t frame[FRAME_SIZE * CHANNELS];

    int result;

    printf("[PROCESSING] PID: %d\n",
           (int)getpid());

    while (*running)
    {
        // 입력 링 버퍼에서 캡처된 프레임 꺼내기 (없으면 기다림)
        result = ring_pop(input, frame, running);

        // 1 = 기다리는 중에 종료 요청이 들어옴 → 정상 종료
        if (result == 1)
            return 0;

        // -1 = 세마포어 오류 → 비정상 종료
        if (result == -1)
            return 1;


        // 프레임 가공
        processing_apply(frame);


        // 가공한 프레임을 출력 링 버퍼에 넣기 (송신 프로세스가 꺼내 감)
        result = ring_push(output, frame, running);

        if (result == 1)
            return 0;

        if (result == -1)
            return 1;
    }

    return 0;
}
