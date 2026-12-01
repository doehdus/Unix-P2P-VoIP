/*
 * playback.c - 스피커 출력(재생) 모듈 구현
 *
 * PortAudio의 "블로킹 쓰기" 방식을 사용한다. Pa_WriteStream()은
 * 장치 버퍼에 빈자리가 생길 때까지 기다렸다가 데이터를 넘기므로,
 * 재생 루프도 실제 시간 속도에 맞춰 돌아간다.
 */

#include <stdio.h>
#include <portaudio.h>

#include "config.h"
#include "playback.h"

// 스피커 출력 스트림
// 프로세스마다 하나만 쓰므로 전역(static) 변수로 둔다.
// NULL이면 아직 열리지 않았거나 이미 닫힌 상태.
static PaStream *playback_stream = NULL;


// 스피커 출력 초기화
// 반환값: 0 성공, -1 실패
int playback_init(void)
{
    PaError err;

    // PortAudio 라이브러리 초기화
    // fork()로 나뉜 프로세스마다 따로 초기화해야 한다
    // (라이브러리 내부 상태는 프로세스 사이에서 공유되지 않음)
    err = Pa_Initialize();

    if (err != paNoError)
    {
        fprintf(stderr, "PortAudio Init Error: %s\n",
                Pa_GetErrorText(err));
        return -1;
    }

    // 기본 출력 장치(스피커/이어폰) 스트림 열기
    // 입력 채널 0, 출력 채널 CHANNELS개, 16비트 정수 샘플,
    // 콜백 없이(NULL) 블로킹 쓰기 방식으로 사용
    err = Pa_OpenDefaultStream(
        &playback_stream,
        0,
        CHANNELS,
        paInt16,
        SAMPLE_RATE,
        FRAME_SIZE,
        NULL,
        NULL
    );

    if (err != paNoError)
    {
        fprintf(stderr, "Playback Open Error: %s\n",
                Pa_GetErrorText(err));

        Pa_Terminate();
        return -1;
    }

    // 출력 스트림 시작
    err = Pa_StartStream(playback_stream);

    if (err != paNoError)
    {
        fprintf(stderr, "Playback Start Error: %s\n",
                Pa_GetErrorText(err));

        // 이미 연 스트림과 라이브러리를 정리한 뒤 실패를 알림
        Pa_CloseStream(playback_stream);
        playback_stream = NULL;
        Pa_Terminate();

        return -1;
    }

    printf("[PLAYBACK] Audio output initialized.\n");

    return 0;
}


// 오디오 1프레임 재생
// buffer에는 FRAME_SIZE개의 int16_t 샘플이 들어 있어야 함
// 반환값: 0 정상, 1 출력 언더플로(데이터는 재생됨), -1 오류
int playback_write(const int16_t *buffer)
{
    PaError err;

    // playback_init()을 하지 않았거나 이미 닫힌 경우
    if (playback_stream == NULL)
        return -1;

    // 장치 버퍼에 빈자리가 생길 때까지 기다렸다가 1프레임을 넘김 (블로킹)
    err = Pa_WriteStream(
        playback_stream,
        buffer,
        FRAME_SIZE
    );

    // 출력 언더플로 처리
    // 다음 데이터가 늦게 와서 장치가 재생할 소리가 잠깐 비었다는 뜻
    // (네트워크 통화에서는 패킷 손실·지연 직후에 주로 발생, "툭" 끊김).
    // 이번 프레임은 정상적으로 넘어갔으므로 1만 돌려주고 호출한 쪽에서 센다.
    if (err == paOutputUnderflowed)
    {
        return 1;
    }

    if (err != paNoError)
    {
        fprintf(stderr, "Playback Write Error: %s\n",
                Pa_GetErrorText(err));

        return -1;
    }

    return 0;
}


// 스피커 자원 해제
// 열려 있을 때만 정리하므로 여러 번 호출해도 안전함
void playback_close(void)
{
    if (playback_stream != NULL)
    {
        // Pa_StopStream()은 버퍼에 남은 소리를 끝까지 재생한 뒤 멈춘다
        Pa_StopStream(playback_stream);
        Pa_CloseStream(playback_stream);

        playback_stream = NULL;

        Pa_Terminate();

        printf("[PLAYBACK] Audio output closed.\n");
    }
}
