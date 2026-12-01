/*
 * file_manager.c - 녹음 디렉터리 관리와 통화 기록 조회 구현
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * 사용한 UNIX 기능
 *   mkdir()                      날짜 / 세션 디렉터리 생성
 *   opendir/readdir/closedir     recordings 디렉터리 트리 탐색
 *   stat()                       파일 종류, 크기, 권한, 수정 시각 조회
 *   time/localtime_r/strftime    날짜·시각으로 이름 만들기
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "config.h"
#include "file_manager.h"
#include "wav.h"
#include "logger.h"

// 한 디렉터리에서 읽을 최대 항목 수
#define FM_MAX_ENTRIES 256


// dir + "/" + name 경로 만들기
// 결과가 out 크기를 넘으면 -1 (잘린 경로를 쓰지 않도록)
static int join_path(char *out, size_t size, const char *dir, const char *name)
{
    int n = snprintf(out, size, "%s/%s", dir, name);

    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}


// mkdir -p: 경로의 각 단계를 차례로 만든다.
// "recordings/2026-11-30" → mkdir("recordings"), mkdir("recordings/2026-11-30")
// 상위 디렉터리는 보통 이미 있으므로 EEXIST 오류는 무시한다.
int fm_mkdirs(const char *path)
{
    char tmp[FM_PATH_MAX];
    size_t len;
    char *p;

    len = strlen(path);
    if (len == 0 || len >= sizeof(tmp))
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    // 원본을 바꾸지 않도록 복사본에서 작업 (널 문자까지 복사)
    memcpy(tmp, path, len + 1);

    // 끝의 '/'는 제거 ("a/b/" → "a/b")
    if (tmp[len - 1] == '/')
        tmp[len - 1] = '\0';

    // '/'를 만날 때마다 잠깐 '\0'으로 바꿔 그 앞까지의 경로를 만든다
    // (tmp + 1부터 시작: 절대 경로의 맨 앞 '/'는 건너뜀)
    for (p = tmp + 1; *p; p++)
    {
        if (*p == '/')
        {
            *p = '\0';
            if (mkdir(tmp, 0755) == -1 && errno != EEXIST)
                return -1;
            *p = '/';
        }
    }

    // 마지막 단계 (전체 경로)
    if (mkdir(tmp, 0755) == -1 && errno != EEXIST)
        return -1;

    return 0;
}


// 세션 디렉터리 생성
int fm_create_session_dir(const char *base, char *out, size_t out_size)
{
    char date_dir[FM_PATH_MAX];
    char date[16];
    char clock[16];
    time_t now = time(NULL);
    struct tm tm_now;
    int n;

    if (base == NULL)
        base = RECORDING_DIR;

    // 현재 시각으로 날짜("2026-11-30")와 시각("160300") 문자열 만들기
    localtime_r(&now, &tm_now);
    strftime(date, sizeof(date), "%Y-%m-%d", &tm_now);
    strftime(clock, sizeof(clock), "%H%M%S", &tm_now);

    if (join_path(date_dir, sizeof(date_dir), base, date) == -1)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    // 날짜 디렉터리 생성 (recordings/ 가 없으면 함께 생성)
    if (fm_mkdirs(date_dir) == -1)
    {
        perror("Date directory error");
        return -1;
    }

    // mkdir()은 원자적이다: 디렉터리를 만들거나, 이미 있으면 EEXIST로
    // 실패하거나 둘 중 하나다. 그래서 "일단 mkdir, EEXIST면 다음 이름"
    // 방식은 경쟁 상태(race condition)가 없다. 반면 "stat()으로 먼저
    // 확인한 뒤 mkdir()"은 확인과 생성 사이에 다른 프로세스가 끼어들 수 있다.
    // 두 프로세스가 같은 순간에 세션을 만들어도 안전하다.
    // 최대 99번까지 시도: session_HHMMSS, session_HHMMSS_2, ...
    for (n = 1; n < 100; n++)
    {
        if (n == 1)
            snprintf(out, out_size, "%s/session_%s", date_dir, clock);
        else
            snprintf(out, out_size, "%s/session_%s_%d", date_dir, clock, n);

        if (mkdir(out, 0755) == 0)
        {
            LOG_INFO("FILE", "Session directory created: %s", out);
            return 0;
        }

        // 이름이 겹친 것(EEXIST)이 아닌 다른 오류면 중단
        if (errno != EEXIST)
        {
            perror("Session directory error");
            return -1;
        }
    }

    errno = EEXIST;
    return -1;
}


// qsort()용 비교 함수: 문자열 배열을 사전 순으로 정렬
// 날짜·시각 이름은 사전 순 = 시간 순이 되도록 지어져 있다
static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}


// 디렉터리 안의 이름들을 정렬해서 읽기 ('.'으로 시작하는 항목은 제외)
// want_dirs: 1 = 디렉터리만, 0 = 일반 파일만
// 반환값: 읽은 개수 (각 이름은 strdup으로 할당되므로 호출한 쪽이 free해야 함),
//         디렉터리를 열 수 없으면 -1
static int read_sorted(const char *dir, int want_dirs,
                       char *names[], int max)
{
    DIR *dp;
    struct dirent *ent;
    int count = 0;

    dp = opendir(dir);
    if (dp == NULL)
        return -1;

    // readdir()은 항목을 하나씩 돌려주고, 끝나면 NULL
    while ((ent = readdir(dp)) != NULL && count < max)
    {
        char path[FM_PATH_MAX];
        struct stat st;

        // ".", "..", 숨김 파일(.gitkeep 등) 제외
        if (ent->d_name[0] == '.')
            continue;

        if (join_path(path, sizeof(path), dir, ent->d_name) == -1 ||
            stat(path, &st) == -1)
            continue;

        // readdir()의 d_type은 파일 시스템에 따라 채워지지 않을 수 있으므로
        // stat()으로 파일 종류를 확인한다
        if (want_dirs ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode))
            continue;

        names[count] = strdup(ent->d_name);
        if (names[count] != NULL)
            count++;
    }

    closedir(dp);
    qsort(names, (size_t)count, sizeof(char *), compare_names);
    return count;
}


// read_sorted()가 할당한 이름들 해제
static void free_names(char *names[], int count)
{
    int i;

    for (i = 0; i < count; i++)
        free(names[i]);
}


// 문자열 s가 suffix로 끝나는지 확인 (예: ".wav")
static int ends_with(const char *s, const char *suffix)
{
    size_t ls = strlen(s);
    size_t lx = strlen(suffix);

    return ls >= lx && strcmp(s + ls - lx, suffix) == 0;
}


// 사람이 읽기 쉬운 크기 표시: 1536 → "1.5 KB"
static void format_size(off_t bytes, char *out, size_t size)
{
    if (bytes >= 1024 * 1024)
        snprintf(out, size, "%.1f MB", bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024)
        snprintf(out, size, "%.1f KB", bytes / 1024.0);
    else
        snprintf(out, size, "%ld B", (long)bytes);
}


// 통화 기록 목록 출력 (날짜 → 세션 → 파일, 3단계 탐색)
int fm_print_call_list(const char *base)
{
    char *dates[FM_MAX_ENTRIES];
    int ndates;
    int sessions = 0;
    int d;

    if (base == NULL)
        base = RECORDING_DIR;

    // 1단계: 날짜 디렉터리 목록
    ndates = read_sorted(base, 1, dates, FM_MAX_ENTRIES);
    if (ndates == -1)
    {
        perror("Call list error");
        return -1;
    }

    printf("===== Call recordings in %s/ =====\n", base);

    for (d = 0; d < ndates; d++)
    {
        char date_dir[FM_PATH_MAX];
        char *sess[FM_MAX_ENTRIES];
        int nsess;
        int s;

        // 2단계: 이 날짜의 세션 디렉터리 목록
        if (join_path(date_dir, sizeof(date_dir), base, dates[d]) == -1)
            continue;
        nsess = read_sorted(date_dir, 1, sess, FM_MAX_ENTRIES);
        if (nsess <= 0)
            continue;

        printf("[%s]\n", dates[d]);

        for (s = 0; s < nsess; s++)
        {
            char sess_dir[FM_PATH_MAX];
            char *files[FM_MAX_ENTRIES];
            int nfiles;
            int f;

            // 3단계: 이 세션의 파일 목록
            if (join_path(sess_dir, sizeof(sess_dir), date_dir, sess[s]) == -1)
                continue;
            nfiles = read_sorted(sess_dir, 0, files, FM_MAX_ENTRIES);

            printf("  %s\n", sess[s]);
            sessions++;

            for (f = 0; f < nfiles; f++)
            {
                char path[FM_PATH_MAX];
                char size_text[32];
                char time_text[32];
                struct stat st;
                wav_info_t info;
                struct tm tm_m;

                if (join_path(path, sizeof(path), sess_dir, files[f]) == -1 ||
                    stat(path, &st) == -1)
                    continue;

                // 크기와 마지막 수정 시각
                format_size(st.st_size, size_text, sizeof(size_text));
                localtime_r(&st.st_mtime, &tm_m);
                strftime(time_text, sizeof(time_text), "%H:%M:%S", &tm_m);

                // WAV 파일이면 재생 길이(초)도 함께 출력
                if (ends_with(files[f], ".wav") &&
                    wav_read_info(path, &info) == 0)
                    printf("    %-10s %10s  %6.1f s  %s\n",
                           files[f], size_text, info.seconds, time_text);
                else
                    printf("    %-10s %10s            %s\n",
                           files[f], size_text, time_text);
            }

            if (nfiles > 0)
                free_names(files, nfiles);
        }

        free_names(sess, nsess);
    }

    free_names(dates, ndates);
    printf("Total sessions: %d\n", sessions);
    return sessions;
}


// 파일 하나의 상세 정보 출력
int fm_print_file_info(const char *path)
{
    struct stat st;
    wav_info_t info;
    char size_text[32];
    char time_text[32];
    struct tm tm_m;

    // stat(): 파일 내용을 열지 않고 메타데이터(크기, 권한, 시각 등)만 조회
    if (stat(path, &st) == -1)
    {
        perror("File info error");
        return -1;
    }

    format_size(st.st_size, size_text, sizeof(size_text));
    localtime_r(&st.st_mtime, &tm_m);
    strftime(time_text, sizeof(time_text), "%Y-%m-%d %H:%M:%S", &tm_m);

    printf("File       : %s\n", path);
    printf("Size       : %s (%ld bytes)\n", size_text, (long)st.st_size);
    // st_mode의 권한 비트를 ls -l처럼 rwxrwxrwx 형식과 8진수로 출력
    // (소유자 / 그룹 / 기타 사용자 순서)
    printf("Permission : %c%c%c%c%c%c%c%c%c (%03o)\n",
           (st.st_mode & S_IRUSR) ? 'r' : '-',
           (st.st_mode & S_IWUSR) ? 'w' : '-',
           (st.st_mode & S_IXUSR) ? 'x' : '-',
           (st.st_mode & S_IRGRP) ? 'r' : '-',
           (st.st_mode & S_IWGRP) ? 'w' : '-',
           (st.st_mode & S_IXGRP) ? 'x' : '-',
           (st.st_mode & S_IROTH) ? 'r' : '-',
           (st.st_mode & S_IWOTH) ? 'w' : '-',
           (st.st_mode & S_IXOTH) ? 'x' : '-',
           (unsigned)(st.st_mode & 0777));
    printf("Modified   : %s\n", time_text);

    // WAV 파일이면 헤더의 형식 정보도 출력
    if (ends_with(path, ".wav"))
    {
        if (wav_read_info(path, &info) == 0)
        {
            printf("WAV format : %u Hz, %u ch, %u bit\n",
                   (unsigned)info.sample_rate, (unsigned)info.channels,
                   (unsigned)info.bits_per_sample);
            printf("WAV length : %.2f s (%u data bytes)\n",
                   info.seconds, (unsigned)info.data_bytes);
        }
        else
        {
            printf("WAV format : invalid header\n");
        }
    }

    return 0;
}
