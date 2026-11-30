/*
 * logger.c - system log
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * Why it is safe with fork()
 *   The log file is opened once in the parent with O_APPEND. Forked children
 *   inherit the same descriptor. With O_APPEND the kernel moves to the end
 *   of the file and writes in one atomic step, so processes never overwrite
 *   each other. Each line is built in a buffer first and sent with a single
 *   write(), so lines from different processes are not mixed in the middle.
 *   The pid in every line shows which process wrote it.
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

#define LOG_LINE_MAX 1024

static int log_fd = -1;
static log_level_t min_level = LOG_LEVEL_INFO;
static int echo_stderr = 0;

static const char *level_names[] = { "DEBUG", "INFO ", "WARN ", "ERROR" };


int log_open(const char *path)
{
    char default_path[256];

    if (log_fd != -1)
        return 0;

    if (path == NULL)
    {
        time_t now = time(NULL);
        struct tm tm_now;
        char date[16];

        localtime_r(&now, &tm_now);
        strftime(date, sizeof(date), "%Y%m%d", &tm_now);

        // The logs/ directory is in the repository, but create it if missing
        if (mkdir(LOG_DIR, 0755) == -1 && errno != EEXIST)
        {
            perror("Log directory error");
            return -1;
        }

        snprintf(default_path, sizeof(default_path),
                 "%s/voicechat_%s.log", LOG_DIR, date);
        path = default_path;
    }

    // O_APPEND: every write() goes to the current end of file atomically,
    // so forked processes sharing this descriptor never overwrite each other
    log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);

    if (log_fd == -1)
    {
        perror("Log open error");
        return -1;
    }

    return 0;
}


void log_set_level(log_level_t level)
{
    min_level = level;
}


void log_set_echo(int on)
{
    echo_stderr = on;
}


void log_write(log_level_t level, const char *tag, const char *fmt, ...)
{
    char line[LOG_LINE_MAX];
    struct timeval tv;
    struct tm tm_now;
    time_t sec;
    int len;
    va_list ap;

    if (level < min_level || level > LOG_LEVEL_ERROR)
        return;

    gettimeofday(&tv, NULL);
    sec = tv.tv_sec;
    localtime_r(&sec, &tm_now);

    len = (int)strftime(line, sizeof(line), "%Y-%m-%d %H:%M:%S", &tm_now);
    len += snprintf(line + len, sizeof(line) - len, ".%03d [%s] [pid %d] [%s] ",
                    (int)(tv.tv_usec / 1000), level_names[level],
                    (int)getpid(), tag ? tag : "-");

    va_start(ap, fmt);
    if (len < (int)sizeof(line))
        len += vsnprintf(line + len, sizeof(line) - len, fmt, ap);
    va_end(ap);

    // Truncated lines still end with a newline
    if (len >= (int)sizeof(line) - 1)
        len = (int)sizeof(line) - 2;
    line[len++] = '\n';

    // One write() per line keeps lines from different processes whole
    if (log_fd != -1)
    {
        ssize_t r;
        do
            r = write(log_fd, line, (size_t)len);
        while (r == -1 && errno == EINTR);
    }

    if (echo_stderr || log_fd == -1)
    {
        ssize_t r;
        do
            r = write(STDERR_FILENO, line, (size_t)len);
        while (r == -1 && errno == EINTR);
    }
}


void log_close(void)
{
    if (log_fd != -1)
        close(log_fd);
    log_fd = -1;
}
