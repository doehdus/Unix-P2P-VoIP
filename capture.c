/*
 * capture.c - 마이크 입력(캡처) 모듈 구현
 *
 * PortAudio의 "블로킹 읽기" 방식을 사용한다. 콜백 함수 대신
 * Pa_ReadStream()을 호출하면, 1프레임(512샘플)이 모일 때까지(약 32ms)
 * 함수가 기다렸다가 반환한다. 그래서 호출하는 쪽 루프가 자연스럽게
 * 실제 시간 속도(초당 약 31프레임)로 돌아간다.
 */

#include <stdio.h>
#include <portaudio.h>

#include "config.h"
#include "capture.h"

// 마이크 입력 스트림
// 프로세스마다 하나만 쓰므로 전역(static) 변수로 둔다.
// NULL이면 아직 열리지 않았거나 이미 닫힌 상태.
static PaStream *capture_stream = NULL;


// 마이크 입력 초기화
// 반환값: 0 성공, -1 실패
int capture_init(void)
{
    PaError err;

    // PortAudio 라이브러리 초기화 (오디오 장치 목록을 읽어 옴)
    err = Pa_Initialize();

    if (err != paNoError)
    {
        fprintf(stderr, "PortAudio Init Error: %s\n",
                Pa_GetErrorText(err));
        return -1;
    }

    // 기본 입력 장치(마이크) 스트림 열기
    // 인자 순서: 입력 채널 수, 출력 채널 수(0 = 출력 없음), 샘플 형식,
    //           샘플링 속도, 버퍼당 프레임 수, 콜백(NULL = 블로킹 방식),
    //           콜백에 넘길 사용자 데이터
    err = Pa_OpenDefaultStream(
        &capture_stream,
        CHANNELS,
        0,
        paInt16,
        SAMPLE_RATE,
        FRAME_SIZE,
        NULL,
        NULL
    );

    if (err != paNoError)
    {
        fprintf(stderr, "Capture Open Error: %s\n",
                Pa_GetErrorText(err));
        Pa_Terminate();
        return -1;
    }

    // 마이크 스트림 시작 (이때부터 장치가 소리를 버퍼에 모으기 시작함)
    err = Pa_StartStream(capture_stream);

    if (err != paNoError)
    {
        fprintf(stderr, "Capture Start Error: %s\n",
                Pa_GetErrorText(err));

        // 이미 연 스트림과 라이브러리를 정리한 뒤 실패를 알림
        Pa_CloseStream(capture_stream);
        capture_stream = NULL;
        Pa_Terminate();

        return -1;
    }

    printf("[CAPTURE] Microphone initialized.\n");

    return 0;
}


// 오디오 1프레임 읽기
// buffer에는 FRAME_SIZE개의 int16_t 샘플이 들어갈 공간이 있어야 함
// 반환값: 0 정상, 1 입력 오버플로(데이터는 유효함), -1 오류
int capture_read(int16_t *buffer)
{
    PaError err;

    // capture_init()을 하지 않았거나 이미 닫힌 경우
    if (capture_stream == NULL)
        return -1;

    // 1프레임이 모일 때까지 기다렸다가 buffer에 복사 (블로킹)
    err = Pa_ReadStream(
        capture_stream,
        buffer,
        FRAME_SIZE
    );

    // 입력 오버플로 처리
    // 프로그램이 제때 읽지 못해 장치 버퍼가 넘쳐서 일부 소리가 버려졌다는 뜻.
    // 이번에 읽은 데이터 자체는 쓸 수 있으므로 오류가 아닌 1을 돌려주고,
    // 호출한 쪽에서 횟수만 센다.
    if (err == paInputOverflowed)
    {
        return 1;
    }

    if (err != paNoError)
    {
        fprintf(stderr, "Capture Read Error: %s\n",
                Pa_GetErrorText(err));
        return -1;
    }

    return 0;
}


// 마이크 자원 해제
// 열려 있을 때만 정리하므로 여러 번 호출해도 안전함
void capture_close(void)
{
    if (capture_stream != NULL)
    {
        // 스트림 정지 → 닫기 → 라이브러리 종료 순서로 정리
        Pa_StopStream(capture_stream);
        Pa_CloseStream(capture_stream);

        capture_stream = NULL;

        Pa_Terminate();

        printf("[CAPTURE] Microphone closed.\n");
    }
}
