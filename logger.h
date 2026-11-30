/*
 * logger.h - system log
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * Writes timestamped log lines to logs/voicechat_YYYYMMDD.log.
 * Safe to use from several forked processes at the same time.
 */

#ifndef LOGGER_H
#define LOGGER_H

#include "config.h"

// Log levels (lowest to highest)
typedef enum
{
    LOG_LEVEL_DEBUG = 0,
    LOG_LEVEL_INFO,
    LOG_LEVEL_WARN,
    LOG_LEVEL_ERROR
} log_level_t;

// Open a log file. path == NULL uses LOG_DIR/voicechat_YYYYMMDD.log.
// Call once in the parent before fork(): children inherit the descriptor.
int log_open(const char *path);

// Messages below this level are dropped (default: LOG_LEVEL_INFO)
void log_set_level(log_level_t level);

// 1 = also print each line to stderr (default: 0)
void log_set_echo(int on);

// printf-style log line:
// "2026-11-30 15:51:50.123 [INFO ] [pid 1234] [TAG] message"
void log_write(log_level_t level, const char *tag, const char *fmt, ...);

void log_close(void);

// Short forms
#define LOG_DEBUG(tag, ...) log_write(LOG_LEVEL_DEBUG, tag, __VA_ARGS__)
#define LOG_INFO(tag, ...)  log_write(LOG_LEVEL_INFO, tag, __VA_ARGS__)
#define LOG_WARN(tag, ...)  log_write(LOG_LEVEL_WARN, tag, __VA_ARGS__)
#define LOG_ERROR(tag, ...) log_write(LOG_LEVEL_ERROR, tag, __VA_ARGS__)

#endif
