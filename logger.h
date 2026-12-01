/*
 * logger.h - 시스템 로그
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * 시각이 찍힌 로그 줄을 logs/voicechat_YYYYMMDD.log 파일에 기록한다.
 * fork()로 만든 여러 프로세스가 동시에 써도 줄이 섞이지 않는다.
 * (원리는 logger.c 상단 설명 참고)
 */

#ifndef LOGGER_H
#define LOGGER_H

#include "config.h"

// 로그 수준 (아래로 갈수록 심각함)
typedef enum
{
    LOG_LEVEL_DEBUG = 0,    // 개발용 상세 정보
    LOG_LEVEL_INFO,         // 정상 동작 기록 (통화 시작/종료 등)
    LOG_LEVEL_WARN,         // 동작은 계속되지만 주의가 필요한 상황
    LOG_LEVEL_ERROR         // 실패
} log_level_t;

// 로그 파일 열기. path가 NULL이면 LOG_DIR/voicechat_YYYYMMDD.log 사용.
// fork() 전에 부모에서 한 번만 호출한다: 자식들은 같은 디스크립터를 물려받는다.
// 반환값: 0 성공(이미 열려 있어도 0), -1 실패
int log_open(const char *path);

// 이 수준보다 낮은 메시지는 버린다 (기본값: LOG_LEVEL_INFO)
void log_set_level(log_level_t level);

// 1이면 로그 줄을 표준 에러(stderr)에도 출력 (기본값: 0)
void log_set_echo(int on);

// printf 형식으로 로그 한 줄 기록. 결과 예:
// "2026-11-30 15:51:50.123 [INFO ] [pid 1234] [TAG] message"
// tag: 어느 모듈의 로그인지 표시 (예: "MAIN", "REC", "FILE")
void log_write(log_level_t level, const char *tag, const char *fmt, ...);

// 로그 파일 닫기
void log_close(void);

// 짧게 쓰기 위한 매크로
// 예: LOG_INFO("MAIN", "Call to %s", ip);
#define LOG_DEBUG(tag, ...) log_write(LOG_LEVEL_DEBUG, tag, __VA_ARGS__)
#define LOG_INFO(tag, ...)  log_write(LOG_LEVEL_INFO, tag, __VA_ARGS__)
#define LOG_WARN(tag, ...)  log_write(LOG_LEVEL_WARN, tag, __VA_ARGS__)
#define LOG_ERROR(tag, ...) log_write(LOG_LEVEL_ERROR, tag, __VA_ARGS__)

#endif
