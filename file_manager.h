/*
 * file_manager.h - 녹음 디렉터리 관리와 통화 기록 조회
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * 디렉터리 구조
 *   recordings/
 *     2026-11-30/                 날짜마다 디렉터리 하나
 *       session_160300/           통화마다 디렉터리 하나 (시작 시각 16:03:00)
 *         tx.wav rx.wav mix.wav info.txt
 */

#ifndef FILE_MANAGER_H
#define FILE_MANAGER_H

#include <stddef.h>
#include "config.h"

// 이 모듈에서 다루는 경로의 최대 길이
#define FM_PATH_MAX 512

// 디렉터리와 없는 상위 디렉터리를 모두 만든다 ("mkdir -p"와 같음)
// 반환값: 0 성공(이미 있어도 0), -1 실패
int fm_mkdirs(const char *path);

// 통화 하나를 위한 새 세션 디렉터리 생성
//   <base>/YYYY-MM-DD/session_HHMMSS       (base가 NULL이면 RECORDING_DIR 사용)
// 같은 이름이 이미 있으면 뒤에 _2, _3, ... 을 붙인다.
// 만든 경로는 out에 복사된다.
// 반환값: 0 성공, -1 실패
int fm_create_session_dir(const char *base, char *out, size_t out_size);

// base 아래의 모든 녹음 통화를 (날짜 → 세션 → 파일) 순서로 출력
// 파일 크기, WAV 길이, 수정 시각을 함께 보여 준다.
// 반환값: 찾은 세션 수, 오류 시 -1
int fm_print_call_list(const char *base);

// 파일 하나의 자세한 정보 출력 (stat 정보 + WAV 파일이면 헤더 정보)
// 반환값: 0 성공, -1 실패
int fm_print_file_info(const char *path);

#endif
