/*
 * logger.c - 시스템 로그 구현
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * fork()와 함께 써도 안전한 이유
 *   로그 파일은 부모가 O_APPEND 플래그로 한 번만 연다. fork()로 만든 자식들은
 *   같은 파일 디스크립터를 물려받는다. O_APPEND를 쓰면 커널이 "파일 끝으로
 *   이동 + 쓰기"를 한 번에(원자적으로) 처리하므로, 여러 프로세스가 동시에
 *   써도 서로의 내용을 덮어쓰지 않는다. 또 한 줄을 먼저 버퍼에 완성한 뒤
 *   write() 한 번으로 보내기 때문에, 다른 프로세스의 줄이 중간에 끼어들지
 *   않는다. 각 줄에 찍힌 pid로 어느 프로세스가 쓴 줄인지 알 수 있다.
 */

#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/stat.h>

#include "config.h"
#include "logger.h"

// 로그 한 줄의 최대 길이 (넘으면 잘라냄)
#define LOG_LINE_MAX 1024

// 로그 파일 디스크립터 (-1 = 열리지 않음 → stderr로 출력)
static int log_fd = -1;
// 이 수준 미만의 로그는 기록하지 않음
static log_level_t min_level = LOG_LEVEL_INFO;
// 1이면 로그 파일과 함께 stderr에도 출력
static int echo_stderr = 0;

// 로그 수준 이름 (줄 정렬을 위해 모두 5글자로 맞춤)
static const char *level_names[] = { "DEBUG", "INFO ", "WARN ", "ERROR" };


// 로그 파일 열기
int log_open(const char *path)
{
    char default_path[256];

    // 이미 열려 있으면 다시 열지 않음
    if (log_fd != -1)
        return 0;

    // 경로를 주지 않으면 오늘 날짜로 파일 이름을 만든다
    if (path == NULL)
    {
        time_t now = time(NULL);
        struct tm tm_now;
        char date[16];

        // localtime_r: 스레드/시그널에 안전한 localtime (결과를 tm_now에 저장)
        localtime_r(&now, &tm_now);
        strftime(date, sizeof(date), "%Y%m%d", &tm_now);

        // logs/ 디렉터리는 저장소에 포함되어 있지만, 없으면 만든다
        // (이미 있어서 생긴 EEXIST 오류는 무시)
        if (mkdir(LOG_DIR, 0755) == -1 && errno != EEXIST)
        {
            perror("Log directory error");
            return -1;
        }

        snprintf(default_path, sizeof(default_path),
                 "%s/voicechat_%s.log", LOG_DIR, date);
        path = default_path;
    }

    // O_WRONLY: 쓰기 전용, O_CREAT: 없으면 생성, 0644: rw-r--r--
    // O_APPEND: 모든 write()가 그 순간의 파일 끝에 원자적으로 붙는다.
    // 그래서 이 디스크립터를 공유하는 여러 프로세스가 서로 덮어쓰지 않는다.
    log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (log_fd == -1)
    {
        perror("Log open error");
        return -1;
    }

    return 0;
}


// 최소 로그 수준 설정
void log_set_level(log_level_t level)
{
    min_level = level;
}


// stderr 동시 출력 여부 설정
void log_set_echo(int on)
{
    echo_stderr = on;
}


// 로그 한 줄 기록
void log_write(log_level_t level, const char *tag, const char *fmt, ...)
{
    char line[LOG_LINE_MAX];
    struct timeval tv;
    struct tm tm_now;
    time_t sec;
    int len;
    va_list ap;         // 가변 인자 목록

    // 설정된 수준보다 낮거나 잘못된 수준이면 기록하지 않음
    if (level < min_level || level > LOG_LEVEL_ERROR)
        return;

    // 밀리초까지 표시하기 위해 gettimeofday() 사용
    gettimeofday(&tv, NULL);
    sec = tv.tv_sec;
    localtime_r(&sec, &tm_now);

    // 줄 앞부분: "날짜 시각.밀리초 [수준] [pid 번호] [태그] "
    len = (int)strftime(line, sizeof(line), "%Y-%m-%d %H:%M:%S", &tm_now);
    len += snprintf(line + len, sizeof(line) - len, ".%03d [%s] [pid %d] [%s] ",
                    (int)(tv.tv_usec / 1000), level_names[level],
                    (int)getpid(), tag ? tag : "-");

    // 줄 뒷부분: 호출한 쪽이 넘긴 printf 형식 메시지
    va_start(ap, fmt);
    if (len < (int)sizeof(line))
        len += vsnprintf(line + len, sizeof(line) - len, fmt, ap);
    va_end(ap);

    // 메시지가 너무 길어 잘린 경우에도 줄바꿈으로 끝나게 한다
    // (snprintf 계열은 잘려도 "원래 쓰려던 길이"를 반환하므로 len을 보정)
    if (len >= (int)sizeof(line) - 1)
        len = (int)sizeof(line) - 2;
    line[len++] = '\n';

    // 한 줄을 write() 한 번으로 기록해 다른 프로세스의 줄과 섞이지 않게 함
    // 시그널로 중단(EINTR)되면 다시 시도
    if (log_fd != -1)
    {
        ssize_t r;
        do
            r = write(log_fd, line, (size_t)len);
        while (r == -1 && errno == EINTR);
    }

    // echo가 켜져 있거나 로그 파일이 열려 있지 않으면 stderr에 출력
    // (로그 파일을 못 열어도 메시지가 사라지지 않도록)
    if (echo_stderr || log_fd == -1)
    {
        ssize_t r;
        do
            r = write(STDERR_FILENO, line, (size_t)len);
        while (r == -1 && errno == EINTR);
    }
}


// 로그 파일 닫기
void log_close(void)
{
    if (log_fd != -1)
        close(log_fd);
    log_fd = -1;
}
