// ui.c - 통화 중 터미널 화면 구현 (실험 기능, feature/call-ui)
//
// UDP 통화 중에 ANSI 이스케이프 코드로 작은 상태 화면을 그린다:
// 통화 시간, REC 표시, 나/상대 음량 막대, 수신·손실 통계.
// termios로 터미널을 비정규(non-canonical) 모드로 바꿔서, Enter 없이
// 키 하나(m = 음소거, q = 종료)를 바로 읽는다. ISIG는 켜 둔 채로
// 두므로 Ctrl+C는 그대로 동작한다.

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <math.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include <termios.h>
#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>

#include "ui.h"

#define UI_REFRESH_MS 100   // 화면을 다시 그리는 주기 (ms)
#define UI_BAR_WIDTH 30     // 음량 막대 너비 (칸)
#define UI_PEER_IDLE_MS 1000 // 이 시간 동안 패킷이 없으면 "상대 응답 없음"

// ANSI 이스케이프 시퀀스 (터미널에 보내는 제어 문자열)
#define ESC_ALT_ON    "\033[?1049h"  // 보조 화면 버퍼로 전환 (종료 후 원래 화면 복원)
#define ESC_ALT_OFF   "\033[?1049l"  // 원래 화면 버퍼로 복귀
#define ESC_CUR_HIDE  "\033[?25l"    // 커서 숨기기
#define ESC_CUR_SHOW  "\033[?25h"    // 커서 보이기
#define ESC_HOME      "\033[H"       // 커서를 왼쪽 위로 이동
#define ESC_CLR_EOL   "\033[K"       // 커서부터 줄 끝까지 지우기
#define ESC_CLR_EOS   "\033[J"       // 커서부터 화면 끝까지 지우기
#define ESC_RESET     "\033[0m"      // 색·스타일 초기화
#define ESC_BOLD      "\033[1m"      // 굵게
#define ESC_DIM       "\033[2m"      // 흐리게
#define ESC_RED       "\033[31m"
#define ESC_GREEN     "\033[32m"
#define ESC_YELLOW    "\033[33m"
#define ESC_CYAN      "\033[36m"
#define ESC_INVERSE   "\033[7m"      // 글자/배경색 반전

// 원래 터미널 설정 (종료할 때 되돌리기 위해 저장)
static struct termios saved_termios;
static int termios_saved = 0;
// 통화 시간(초), ui_run()이 끝날 때 기록하고 요약에서 사용
static double call_seconds = 0.0;


// 단조 증가 시계(CLOCK_MONOTONIC) 기준 현재 시각(초)
static double now_seconds(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}


// isatty(): 파일 디스크립터가 터미널에 연결되어 있는지 확인
int ui_enabled(void)
{
    return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
}

// 화면 상태용 공유 메모리 생성
ui_shared_t *ui_shared_create(void)
{
    ui_shared_t *ui;

    int shmid;

    // System V 공유 메모리 생성 (IPC_PRIVATE: 이 프로세스와 자식 전용)
    shmid = shmget(
        IPC_PRIVATE,
        sizeof(ui_shared_t),
        IPC_CREAT | 0600
    );

    if (shmid == -1)
    {
        perror("UI shmget error");

        return NULL;
    }

    // 공유 메모리를 주소 공간에 붙이기
    ui = shmat(shmid, NULL, 0);

    if (ui == (void *)-1)
    {
        perror("UI shmat error");

        shmctl(shmid, IPC_RMID, NULL);

        return NULL;
    }

    // 미리 삭제 예약: 붙어 있는 모든 프로세스가 분리(또는 종료)되면
    // 자동으로 사라진다. 프로그램이 비정상 종료해도 시스템에 남지 않음.
    // 이미 붙인 주소는 계속 쓸 수 있고, fork한 자식도 그대로 물려받는다.
    if (shmctl(shmid, IPC_RMID, NULL) == -1)
    {
        perror("UI shmctl error");

        shmdt(ui);

        return NULL;
    }

    // 공유 메모리 0으로 초기화
    memset(ui, 0, sizeof(*ui));

    return ui;
}


// 공유 메모리 분리 (삭제는 생성 때 이미 예약됨)
void ui_shared_destroy(ui_shared_t *ui)
{
    if (ui != NULL)
    {
        if (shmdt(ui) == -1)
            perror("UI shmdt error");
    }
}



// 프레임 음량 계산
// RMS(제곱 평균의 제곱근)로 평균 크기를 구하고 dB로 바꾼 뒤
// -60..0 dB 구간을 0..UI_LEVEL_MAX로 옮긴다.
int ui_frame_level(const int16_t *frame, int samples)
{
    double sum = 0.0;
    double rms;
    double db;

    for (int i = 0; i < samples; i++)
        sum += (double)frame[i] * frame[i];

    rms = sqrt(sum / samples);

    // 사실상 무음 (log10(0) 방지)
    if (rms < 1.0)
        return 0;

    // dBFS: 0 dB = 최대 크기(32768), 작을수록 음수
    db = 20.0 * log10(rms / 32768.0);

    if (db < -60.0)
        db = -60.0;
    if (db > 0.0)
        db = 0.0;

    return (int)((db + 60.0) * UI_LEVEL_MAX / 60.0);
}


// 자식의 표준 출력을 /dev/null로 돌림
// dup2(fd, 1): 1번(stdout) 디스크립터가 /dev/null을 가리키게 바꿈
void ui_child_quiet(void)
{
    int fd = open("/dev/null", O_WRONLY);

    if (fd != -1)
    {
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
}


// 터미널 설정: 줄 단위 입력 끄기, 입력 글자 표시 끄기, 기다리지 않는 읽기
static void term_raw_on(void)
{
    struct termios raw;

    // 원래 설정을 저장 (stdin이 터미널이 아니면 실패 → 아무것도 안 함)
    if (tcgetattr(STDIN_FILENO, &saved_termios) == -1)
        return;

    termios_saved = 1;
    raw = saved_termios;
    // ICANON 끔: Enter 없이 키 하나씩 읽기, ECHO 끔: 누른 키를 화면에 안 찍음
    raw.c_lflag &= ~(ICANON | ECHO);   // ISIG는 유지: Ctrl+C는 계속 동작
    // VMIN = 0, VTIME = 0: read()가 입력이 없으면 기다리지 않고 바로 0 반환
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);

    fputs(ESC_ALT_ON ESC_CUR_HIDE, stdout);
    fflush(stdout);
}


// 터미널을 원래 설정으로 되돌림
static void term_raw_off(void)
{
    fputs(ESC_CUR_SHOW ESC_ALT_OFF, stdout);
    fflush(stdout);

    if (termios_saved)
    {
        tcsetattr(STDIN_FILENO, TCSANOW, &saved_termios);
        termios_saved = 0;
    }
}


// 화면 버퍼 끝에 형식 문자열 이어 붙이기
// __attribute__((format...)): 컴파일러가 printf처럼 인자 형식을 검사하게 함
static void put(char *buf, size_t size, size_t *len, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void put(char *buf, size_t size, size_t *len, const char *fmt, ...)
{
    va_list ap;
    int n;

    // 버퍼가 가득 찼으면 더 쓰지 않음
    if (*len >= size)
        return;

    va_start(ap, fmt);
    n = vsnprintf(buf + *len, size - *len, fmt, ap);
    va_end(ap);

    // 잘린 경우 vsnprintf는 원래 길이를 반환하므로 size를 넘지 않게 보정
    if (n > 0)
        *len += (size_t)n;
    if (*len > size)
        *len = size;
}


// 음량 막대 한 줄: 이름, 막대, dB 값
// off가 참이면(음소거) 회색 빈 막대와 off_text를 표시
static void put_bar(char *buf, size_t size, size_t *len,
                    const char *label, int level, int off, const char *off_text)
{
    // 채울 칸 수 = 음량 비율 * 막대 너비
    int filled = level * UI_BAR_WIDTH / UI_LEVEL_MAX;
    const char *color;

    put(buf, size, len, "  %s  ", label);

    if (off)
    {
        put(buf, size, len, ESC_DIM);
        for (int i = 0; i < UI_BAR_WIDTH; i++)
            put(buf, size, len, "░");
        put(buf, size, len, ESC_RESET "  " ESC_RED ESC_BOLD "%s" ESC_RESET
            ESC_CLR_EOL "\n", off_text);
        return;
    }

    // 왼쪽 70%는 초록, 90%까지 노랑, 나머지는 빨강 (소리가 너무 큼)
    for (int i = 0; i < UI_BAR_WIDTH; i++)
    {
        if (i < filled)
        {
            if (i < UI_BAR_WIDTH * 7 / 10)
                color = ESC_GREEN;
            else if (i < UI_BAR_WIDTH * 9 / 10)
                color = ESC_YELLOW;
            else
                color = ESC_RED;
            put(buf, size, len, "%s█", color);
        }
        else
        {
            put(buf, size, len, ESC_DIM "░");
        }
        put(buf, size, len, ESC_RESET);
    }

    // 눈금 값을 다시 dB(-60..0)로 바꿔 표시
    if (level > 0)
        put(buf, size, len, "  %4d dB" ESC_CLR_EOL "\n",
            level * 60 / UI_LEVEL_MAX - 60);
    else
        put(buf, size, len, "   -inf" ESC_CLR_EOL "\n");
}


// 화면 전체를 write() 한 번으로 다시 그림 (깜빡임 없음)
// 화면을 지우지 않고 커서를 맨 위로 옮긴 뒤 덮어쓰고, 줄 끝은 ESC_CLR_EOL로 정리
static void draw(const ui_shared_t *ui, double elapsed, int peer_idle,
                 const char *peer_ip, int peer_port, const char *rec_dir)
{
    char buf[8192];
    size_t len = 0;
    int secs = (int)elapsed;
    uint32_t total = ui->received + ui->lost;
    double loss = total > 0 ? 100.0 * ui->lost / total : 0.0;
    const char *state;

    // 연결 상태: 아직 아무것도 못 받음 / 잠시 끊김 / 정상
    if (ui->received == 0)
        state = ESC_YELLOW "● 연결 대기" ESC_RESET;
    else if (peer_idle)
        state = ESC_YELLOW "● 상대 응답 없음" ESC_RESET;
    else
        state = ESC_GREEN "● 통화 중" ESC_RESET;

    // 제목 줄: 상태 + 통화 시간(시:분:초)
    put(buf, sizeof(buf), &len, ESC_HOME "\n");
    put(buf, sizeof(buf), &len,
        "  " ESC_BOLD ESC_CYAN "Vchat" ESC_RESET "   %s   "
        ESC_BOLD "%02d:%02d:%02d" ESC_RESET ESC_CLR_EOL "\n",
        state, secs / 3600, secs / 60 % 60, secs % 60);
    put(buf, sizeof(buf), &len,
        "  " ESC_DIM "상대 %s:%d" ESC_RESET ESC_CLR_EOL "\n",
        peer_ip, peer_port);

    // REC 표시는 0.5초마다 깜빡임
    if (ui->recording && rec_dir != NULL)
        put(buf, sizeof(buf), &len, "  %s " ESC_DIM "%s/" ESC_RESET
            ESC_CLR_EOL "\n",
            ((int)(elapsed * 2) % 2 == 0)
                ? ESC_RED ESC_BOLD "● REC" ESC_RESET : "  REC",
            rec_dir);
    else
        put(buf, sizeof(buf), &len, "  " ESC_DIM "○ 녹음 안 함" ESC_RESET
            ESC_CLR_EOL "\n");

    // 음량 막대 두 줄 (상대가 응답이 없으면 0으로 표시)
    put(buf, sizeof(buf), &len, ESC_CLR_EOL "\n");
    put_bar(buf, sizeof(buf), &len, "나  ", ui->tx_level,
            ui->muted, "MUTED");
    put_bar(buf, sizeof(buf), &len, "상대", peer_idle ? 0 : ui->rx_level,
            0, "");
    put(buf, sizeof(buf), &len, ESC_CLR_EOL "\n");

    // 패킷 통계
    put(buf, sizeof(buf), &len,
        "  송신 %-8u  수신 %-8u  손실 %u (%.1f%%)  지연 %u" ESC_CLR_EOL "\n",
        ui->sent, ui->received, ui->lost, loss, ui->late);
    put(buf, sizeof(buf), &len, ESC_CLR_EOL "\n");

    // 키 안내
    put(buf, sizeof(buf), &len,
        "  " ESC_INVERSE " m " ESC_RESET " %s   "
        ESC_INVERSE " q " ESC_RESET " 통화 종료" ESC_CLR_EOL "\n",
        ui->muted ? "음소거 해제" : "음소거");
    put(buf, sizeof(buf), &len, ESC_CLR_EOS);

    if (write(STDOUT_FILENO, buf, len) == -1)
    {
        // 화면 출력 실패: 할 수 있는 일이 없으므로 통화는 계속 진행
    }
}


#define UI_KILL_AFTER_S 5.0   // 종료 요청 후 이 시간(초)이 지나도 남은 자식은 SIGKILL

// 아직 실행 중인 모든 자식에게 시그널 보내기
static void signal_children(pid_t children[], int count, int sig)
{
    for (int i = 0; i < count; i++)
        if (children[i] > 0)
            kill(children[i], sig);
}


// 화면 루프 (부모 프로세스)
// 0.1초마다: 화면 그리기 → 키 입력 확인 → 끝난 자식 회수 → 필요하면 종료 처리
int ui_run(ui_shared_t *ui, pid_t children[], int count,
           volatile sig_atomic_t *running,
           const char *peer_ip, int peer_port, const char *rec_dir)
{
    // poll()로 감시할 대상: 표준 입력에 읽을 데이터(키 입력)가 있는지
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    double start = now_seconds();
    double last_rx_time = start;    // 마지막으로 수신 수가 늘어난 시각
    double stop_time = 0.0;         // SIGTERM을 보낸 시각
    uint32_t last_received = 0;
    int remaining = count;          // 아직 끝나지 않은 자식 수
    int stopping = 0;               // SIGTERM을 보냈는지
    int killed = 0;                 // SIGKILL을 보냈는지
    int failed = 0;
    int status;
    pid_t pid;
    char key;

    term_raw_on();

    while (remaining > 0)
    {
        double now = now_seconds();
        int peer_idle;

        // 수신 수가 늘었으면 상대가 살아 있는 것
        if (ui->received != last_received)
        {
            last_received = ui->received;
            last_rx_time = now;
        }
        peer_idle = (now - last_rx_time) * 1000.0 > UI_PEER_IDLE_MS;

        draw(ui, now - start, peer_idle, peer_ip, peer_port, rec_dir);

        // 키 입력이나 다음 갱신 시각까지 기다림 (SIGINT로 EINTR이 나도 괜찮음)
        if (poll(&pfd, 1, UI_REFRESH_MS) > 0 && (pfd.revents & POLLIN))
        {
            // 쌓인 키를 모두 읽음 (VMIN = 0이라 더 없으면 0 반환)
            while (read(STDIN_FILENO, &key, 1) == 1)
            {
                if (key == 'm' || key == 'M')
                    ui->muted = !ui->muted;     // 송신 자식이 이 값을 읽음
                else if (key == 'q' || key == 'Q')
                    *running = 0;
            }
        }

        // 기다리지 않고(WNOHANG) 끝난 자식 회수; 하나라도 끝나면 통화 종료
        for (int i = 0; i < count; i++)
        {
            if (children[i] <= 0)
                continue;

            pid = waitpid(children[i], &status, WNOHANG);

            if (pid == 0 || (pid == -1 && errno == EINTR))
                continue;

            if (pid == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0)
                failed = 1;

            children[i] = 0;
            remaining--;
            *running = 0;
        }

        // 종료 요청('q', Ctrl+C, 또는 자식 종료): 나머지 자식 정지
        if (!*running && !stopping)
        {
            signal_children(children, count, SIGTERM);
            stopping = 1;
            stop_time = now_seconds();
        }

        // SIGTERM에도 끝나지 않는 자식(예: 세마포어에서 멈춤)은 강제 종료
        if (stopping && !killed && remaining > 0 &&
            now_seconds() - stop_time > UI_KILL_AFTER_S)
        {
            signal_children(children, count, SIGKILL);
            killed = 1;
            failed = 1;
        }
    }

    call_seconds = now_seconds() - start;
    term_raw_off();

    return failed;
}


// UTF-8 문자열이 화면에서 차지하는 칸 수
// 한글은 2칸, 여기서 쓰는 나머지 문자(ASCII, 상자 선)는 1칸
// (strlen은 바이트 수라서 한글 한 글자가 3으로 계산되어 상자가 어긋남)
static int display_width(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    int width = 0;
    unsigned int cp;
    int extra;

    while (*p != '\0')
    {
        // UTF-8 코드 포인트 하나 해독
        // 첫 바이트로 전체 길이(1~4바이트)를 판단하고, 나머지 바이트의
        // 하위 6비트씩을 이어 붙인다
        if (*p < 0x80)       { cp = *p;        extra = 0; }
        else if (*p < 0xE0)  { cp = *p & 0x1F; extra = 1; }
        else if (*p < 0xF0)  { cp = *p & 0x0F; extra = 2; }
        else                 { cp = *p & 0x07; extra = 3; }
        p++;

        for (; extra > 0 && (*p & 0xC0) == 0x80; extra--, p++)
            cp = (cp << 6) | (*p & 0x3F);

        if ((cp >= 0x1100 && cp <= 0x11FF) ||   // 한글 자모
            (cp >= 0x3130 && cp <= 0x318F) ||   // 한글 호환 자모
            (cp >= 0xAC00 && cp <= 0xD7A3))     // 한글 음절
            width += 2;
        else
            width += 1;
    }

    return width;
}


// (여러 바이트일 수 있는) 문자열 s를 n번 출력
static void repeat(const char *s, int n)
{
    for (int i = 0; i < n; i++)
        fputs(s, stdout);
}


#define SUMMARY_LINES 6             // 요약 줄 수 최대값
#define UI_LINE_MAX 640             // 요약 한 줄 최대 바이트
#define SUMMARY_TITLE " 통화 요약 "

// 통화 종료 요약을 상자 모양으로 출력
void ui_print_summary(const ui_shared_t *ui, const char *rec_dir)
{
    char lines[SUMMARY_LINES][UI_LINE_MAX];
    int count = 0;
    int inner = display_width(SUMMARY_TITLE) + 4;  // 최소한 제목이 들어갈 너비
    int secs = (int)call_seconds;
    uint32_t total = ui->received + ui->lost;
    double loss = total > 0 ? 100.0 * ui->lost / total : 0.0;
    int w;

    snprintf(lines[count++], UI_LINE_MAX, "통화 시간   %02d:%02d:%02d",
             secs / 3600, secs / 60 % 60, secs % 60);
    snprintf(lines[count++], UI_LINE_MAX, "송신 프레임 %u", ui->sent);
    snprintf(lines[count++], UI_LINE_MAX, "수신 프레임 %u", ui->received);
    snprintf(lines[count++], UI_LINE_MAX, "손실        %u (%.2f%%)",
             ui->lost, loss);
    snprintf(lines[count++], UI_LINE_MAX, "지연 도착   %u", ui->late);
    if (rec_dir != NULL)
        snprintf(lines[count++], UI_LINE_MAX, "녹음 폴더   %s/", rec_dir);

    // 상자 너비 = 가장 긴 줄 + 양쪽 공백 한 칸씩
    for (int i = 0; i < count; i++)
    {
        w = display_width(lines[i]) + 2;
        if (w > inner)
            inner = w;
    }

    // 윗변: ┌─ 통화 요약 ────┐
    printf("\n  ┌─" SUMMARY_TITLE);
    repeat("─", inner - 1 - display_width(SUMMARY_TITLE));
    printf("┐\n");

    // 내용: │ 글자        │  (바이트 수가 아니라 화면 칸 수로 공백을 채움)
    for (int i = 0; i < count; i++)
    {
        printf("  │ %s", lines[i]);
        repeat(" ", inner - 1 - display_width(lines[i]));
        printf("│\n");
    }

    // 아랫변
    printf("  └");
    repeat("─", inner);
    printf("┘\n\n");
}
