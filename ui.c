// ui.c - in-call terminal screen (experimental, feature/call-ui)
//
// Draws a small status screen with ANSI escape codes while a UDP call runs:
// call timer, REC marker, my/peer volume bars, receive/loss statistics.
// The terminal is put in non-canonical mode with termios so single keys
// (m = mute, q = quit) are read without Enter. Ctrl+C still works because
// ISIG is left on.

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

#define UI_REFRESH_MS 100   // redraw period
#define UI_BAR_WIDTH 30     // volume bar width in cells
#define UI_PEER_IDLE_MS 1000 // no packet for this long: "peer silent"

// ANSI escape sequences
#define ESC_ALT_ON    "\033[?1049h"  // alternate screen buffer
#define ESC_ALT_OFF   "\033[?1049l"
#define ESC_CUR_HIDE  "\033[?25l"
#define ESC_CUR_SHOW  "\033[?25h"
#define ESC_HOME      "\033[H"
#define ESC_CLR_EOL   "\033[K"
#define ESC_CLR_EOS   "\033[J"
#define ESC_RESET     "\033[0m"
#define ESC_BOLD      "\033[1m"
#define ESC_DIM       "\033[2m"
#define ESC_RED       "\033[31m"
#define ESC_GREEN     "\033[32m"
#define ESC_YELLOW    "\033[33m"
#define ESC_CYAN      "\033[36m"
#define ESC_INVERSE   "\033[7m"

static struct termios saved_termios;
static int termios_saved = 0;
static double call_seconds = 0.0;


// Seconds from a monotonic clock
static double now_seconds(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}


int ui_enabled(void)
{
    return isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
}

ui_shared_t *ui_shared_create(void)
{
    ui_shared_t *ui;

    int shmid;

    // Create System V shared memory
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

    // Attach shared memory
    ui = shmat(shmid, NULL, 0);

    if (ui == (void *)-1)
    {
        perror("UI shmat error");

        shmctl(shmid, IPC_RMID, NULL);

        return NULL;
    }

    // Mark for automatic removal after detach
    if (shmctl(shmid, IPC_RMID, NULL) == -1)
    {
        perror("UI shmctl error");

        shmdt(ui);

        return NULL;
    }

    // Initialize shared memory
    memset(ui, 0, sizeof(*ui));

    return ui;
}


void ui_shared_destroy(ui_shared_t *ui)
{
    if (ui != NULL)
    {
        if (shmdt(ui) == -1)
            perror("UI shmdt error");
    }
}



int ui_frame_level(const int16_t *frame, int samples)
{
    double sum = 0.0;
    double rms;
    double db;

    for (int i = 0; i < samples; i++)
        sum += (double)frame[i] * frame[i];

    rms = sqrt(sum / samples);

    if (rms < 1.0)
        return 0;

    // dBFS: 0 dB = full scale (32768)
    db = 20.0 * log10(rms / 32768.0);

    if (db < -60.0)
        db = -60.0;
    if (db > 0.0)
        db = 0.0;

    return (int)((db + 60.0) * UI_LEVEL_MAX / 60.0);
}


void ui_child_quiet(void)
{
    int fd = open("/dev/null", O_WRONLY);

    if (fd != -1)
    {
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }
}


// Terminal: no line buffering, no echo, non-blocking reads
static void term_raw_on(void)
{
    struct termios raw;

    if (tcgetattr(STDIN_FILENO, &saved_termios) == -1)
        return;

    termios_saved = 1;
    raw = saved_termios;
    raw.c_lflag &= ~(ICANON | ECHO);   // keep ISIG: Ctrl+C still works
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSANOW, &raw);

    fputs(ESC_ALT_ON ESC_CUR_HIDE, stdout);
    fflush(stdout);
}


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


// Append formatted text to the frame buffer
static void put(char *buf, size_t size, size_t *len, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

static void put(char *buf, size_t size, size_t *len, const char *fmt, ...)
{
    va_list ap;
    int n;

    if (*len >= size)
        return;

    va_start(ap, fmt);
    n = vsnprintf(buf + *len, size - *len, fmt, ap);
    va_end(ap);

    if (n > 0)
        *len += (size_t)n;
    if (*len > size)
        *len = size;
}


// One volume bar line: label, bar, dB value
static void put_bar(char *buf, size_t size, size_t *len,
                    const char *label, int level, int off, const char *off_text)
{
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

    if (level > 0)
        put(buf, size, len, "  %4d dB" ESC_CLR_EOL "\n",
            level * 60 / UI_LEVEL_MAX - 60);
    else
        put(buf, size, len, "   -inf" ESC_CLR_EOL "\n");
}


// Redraw the whole screen in one write (no flicker)
static void draw(const ui_shared_t *ui, double elapsed, int peer_idle,
                 const char *peer_ip, int peer_port, const char *rec_dir)
{
    char buf[8192];
    size_t len = 0;
    int secs = (int)elapsed;
    uint32_t total = ui->received + ui->lost;
    double loss = total > 0 ? 100.0 * ui->lost / total : 0.0;
    const char *state;

    if (ui->received == 0)
        state = ESC_YELLOW "● 연결 대기" ESC_RESET;
    else if (peer_idle)
        state = ESC_YELLOW "● 상대 응답 없음" ESC_RESET;
    else
        state = ESC_GREEN "● 통화 중" ESC_RESET;

    put(buf, sizeof(buf), &len, ESC_HOME "\n");
    put(buf, sizeof(buf), &len,
        "  " ESC_BOLD ESC_CYAN "Vchat" ESC_RESET "   %s   "
        ESC_BOLD "%02d:%02d:%02d" ESC_RESET ESC_CLR_EOL "\n",
        state, secs / 3600, secs / 60 % 60, secs % 60);
    put(buf, sizeof(buf), &len,
        "  " ESC_DIM "상대 %s:%d" ESC_RESET ESC_CLR_EOL "\n",
        peer_ip, peer_port);

    // REC marker blinks every half second
    if (ui->recording && rec_dir != NULL)
        put(buf, sizeof(buf), &len, "  %s " ESC_DIM "%s/" ESC_RESET
            ESC_CLR_EOL "\n",
            ((int)(elapsed * 2) % 2 == 0)
                ? ESC_RED ESC_BOLD "● REC" ESC_RESET : "  REC",
            rec_dir);
    else
        put(buf, sizeof(buf), &len, "  " ESC_DIM "○ 녹음 안 함" ESC_RESET
            ESC_CLR_EOL "\n");

    put(buf, sizeof(buf), &len, ESC_CLR_EOL "\n");
    put_bar(buf, sizeof(buf), &len, "나  ", ui->tx_level,
            ui->muted, "MUTED");
    put_bar(buf, sizeof(buf), &len, "상대", peer_idle ? 0 : ui->rx_level,
            0, "");
    put(buf, sizeof(buf), &len, ESC_CLR_EOL "\n");

    put(buf, sizeof(buf), &len,
        "  송신 %-8u  수신 %-8u  손실 %u (%.1f%%)  지연 %u" ESC_CLR_EOL "\n",
        ui->sent, ui->received, ui->lost, loss, ui->late);
    put(buf, sizeof(buf), &len, ESC_CLR_EOL "\n");

    put(buf, sizeof(buf), &len,
        "  " ESC_INVERSE " m " ESC_RESET " %s   "
        ESC_INVERSE " q " ESC_RESET " 통화 종료" ESC_CLR_EOL "\n",
        ui->muted ? "음소거 해제" : "음소거");
    put(buf, sizeof(buf), &len, ESC_CLR_EOS);

    if (write(STDOUT_FILENO, buf, len) == -1)
    {
        // Screen write failed: nothing useful to do, keep the call going
    }
}


#define UI_KILL_AFTER_S 5.0   // SIGKILL children still alive this long after stop

// Send a signal to every child that is still running
static void signal_children(pid_t children[], int count, int sig)
{
    for (int i = 0; i < count; i++)
        if (children[i] > 0)
            kill(children[i], sig);
}


int ui_run(ui_shared_t *ui, pid_t children[], int count,
           volatile sig_atomic_t *running,
           const char *peer_ip, int peer_port, const char *rec_dir)
{
    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN, .revents = 0 };
    double start = now_seconds();
    double last_rx_time = start;
    double stop_time = 0.0;
    uint32_t last_received = 0;
    int remaining = count;
    int stopping = 0;
    int killed = 0;
    int failed = 0;
    int status;
    pid_t pid;
    char key;

    term_raw_on();

    while (remaining > 0)
    {
        double now = now_seconds();
        int peer_idle;

        if (ui->received != last_received)
        {
            last_received = ui->received;
            last_rx_time = now;
        }
        peer_idle = (now - last_rx_time) * 1000.0 > UI_PEER_IDLE_MS;

        draw(ui, now - start, peer_idle, peer_ip, peer_port, rec_dir);

        // Wait for a key or the next refresh (EINTR on SIGINT is fine)
        if (poll(&pfd, 1, UI_REFRESH_MS) > 0 && (pfd.revents & POLLIN))
        {
            while (read(STDIN_FILENO, &key, 1) == 1)
            {
                if (key == 'm' || key == 'M')
                    ui->muted = !ui->muted;
                else if (key == 'q' || key == 'Q')
                    *running = 0;
            }
        }

        // Reap children without blocking; one ending ends the call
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

        // Quit requested ('q', Ctrl+C, or a child ended): stop the rest
        if (!*running && !stopping)
        {
            signal_children(children, count, SIGTERM);
            stopping = 1;
            stop_time = now_seconds();
        }

        // A child that ignores SIGTERM (e.g. stuck in a semaphore) is killed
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


// Columns a UTF-8 string takes on screen: Hangul is 2 columns wide,
// everything else used here (ASCII, box lines) is 1
static int display_width(const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    int width = 0;
    unsigned int cp;
    int extra;

    while (*p != '\0')
    {
        // Decode one UTF-8 code point
        if (*p < 0x80)       { cp = *p;        extra = 0; }
        else if (*p < 0xE0)  { cp = *p & 0x1F; extra = 1; }
        else if (*p < 0xF0)  { cp = *p & 0x0F; extra = 2; }
        else                 { cp = *p & 0x07; extra = 3; }
        p++;

        for (; extra > 0 && (*p & 0xC0) == 0x80; extra--, p++)
            cp = (cp << 6) | (*p & 0x3F);

        if ((cp >= 0x1100 && cp <= 0x11FF) ||   // Hangul Jamo
            (cp >= 0x3130 && cp <= 0x318F) ||   // Compatibility Jamo
            (cp >= 0xAC00 && cp <= 0xD7A3))     // Hangul syllables
            width += 2;
        else
            width += 1;
    }

    return width;
}


// Print n copies of a (multi-byte) string
static void repeat(const char *s, int n)
{
    for (int i = 0; i < n; i++)
        fputs(s, stdout);
}


#define SUMMARY_LINES 6
#define UI_LINE_MAX 640
#define SUMMARY_TITLE " 통화 요약 "

void ui_print_summary(const ui_shared_t *ui, const char *rec_dir)
{
    char lines[SUMMARY_LINES][UI_LINE_MAX];
    int count = 0;
    int inner = display_width(SUMMARY_TITLE) + 4;  // at least the title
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

    // Box width = widest line + one space on each side
    for (int i = 0; i < count; i++)
    {
        w = display_width(lines[i]) + 2;
        if (w > inner)
            inner = w;
    }

    // ┌─ 통화 요약 ────┐
    printf("\n  ┌─" SUMMARY_TITLE);
    repeat("─", inner - 1 - display_width(SUMMARY_TITLE));
    printf("┐\n");

    // │ text        │  (pad by display columns, not bytes)
    for (int i = 0; i < count; i++)
    {
        printf("  │ %s", lines[i]);
        repeat(" ", inner - 1 - display_width(lines[i]));
        printf("│\n");
    }

    printf("  └");
    repeat("─", inner);
    printf("┘\n\n");
}
