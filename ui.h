/*
 * ui.h - 통화 중 터미널 화면 (실험 기능, feature/call-ui)
 *
 * 부모가 fork() 전에 shmget()과 shmat()으로 System V 공유 메모리를 만든다.
 * 송신·수신 자식은 여기에 음량과 패킷 수를 쓰고, 부모는 초당 약 10번
 * 읽어서 화면을 다시 그린다. 음소거 여부는 부모가 쓰고 송신 자식이 읽는다.
 *
 * 잠금(세마포어)이 필요 없는 이유
 *   각 필드는 int 하나이고, 한 프로세스만 쓴다. 읽는 쪽이 한 프레임 전의
 *   값을 볼 수는 있지만 화면 표시용으로는 문제가 없다.
 */

#ifndef UI_H
#define UI_H

#include <stdint.h>
#include <signal.h>
#include <sys/types.h>

// 부모(화면)와 두 통화 자식이 공유하는 상태
// volatile: 다른 프로세스가 바꾸는 값이므로 컴파일러가 캐시하지 않고
//           매번 메모리에서 읽도록 함
typedef struct
{
    // 부모가 씀('m' 키), 송신 자식이 읽음
    volatile int muted;

    // 송신 자식이 씀
    volatile int tx_level;      // 마이크 음량, 0..UI_LEVEL_MAX
    volatile uint32_t sent;     // 보낸 프레임 수

    // 수신 자식이 씀
    volatile int rx_level;      // 상대 음량, 0..UI_LEVEL_MAX
    volatile uint32_t received; // 받은 프레임 수
    volatile uint32_t lost;     // 손실 프레임 수 (순서 번호 공백)
    volatile uint32_t late;     // 늦게 와서 버린 패킷 수

    // 부모가 씀
    volatile int recording;     // 통화를 녹음하는 중이면 1
} ui_shared_t;

// 음량 눈금: -60 dBFS .. 0 dBFS를 0 .. UI_LEVEL_MAX로 대응
#define UI_LEVEL_MAX 600

// 표준 입력과 표준 출력이 모두 터미널일 때만 화면 사용 (1 = 사용)
// (출력을 파일로 돌리거나 파이프로 넘기면 기존 텍스트 출력 사용)
int ui_enabled(void);

// 공유 상태 생성 / 해제 (fork 전에 생성, 자식이 모두 끝난 뒤 해제)
ui_shared_t *ui_shared_create(void);
void ui_shared_destroy(ui_shared_t *ui);

// 프레임 하나의 RMS 음량 (dB 눈금으로 0..UI_LEVEL_MAX)
int ui_frame_level(const int16_t *frame, int samples);

// 자식에서 호출: printf() 출력을 /dev/null로 보내 화면이 깨지지 않게 함
// (stderr의 오류 메시지는 그대로 보임)
void ui_child_quiet(void);

// 부모: 모든 통화 자식이 끝날 때까지 화면을 그리고 키(m = 음소거,
// q = 종료)를 처리한다. 통화 중 waitpid() 대기를 대신한다.
// 자식 하나가 끝나거나 사용자가 종료하면 나머지에게 SIGTERM을 보내고,
// 5초 뒤에도 남아 있으면 SIGKILL을 보낸다.
// *running은 SIGINT 핸들러가 0으로 바꾼다.
// 반환값: 모든 자식이 정상 종료하면 0, 아니면 1
int ui_run(ui_shared_t *ui, pid_t children[], int count,
           volatile sig_atomic_t *running,
           const char *peer_ip, int peer_port, const char *rec_dir);

// 통화 종료 요약 출력 (ui_run 이후, 원래 화면에서)
void ui_print_summary(const ui_shared_t *ui, const char *rec_dir);

#endif
