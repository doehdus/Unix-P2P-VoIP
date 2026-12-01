/*
 * file_manager.c - recording directories and call history
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * UNIX features used
 *   mkdir()                      create date / session directories
 *   opendir/readdir/closedir     walk the recordings tree
 *   stat()                       file type, size, permission, mtime
 *   time/localtime_r/strftime    date and time based names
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

#define FM_MAX_ENTRIES 256


// dir + "/" + name; returns -1 if the result does not fit
static int join_path(char *out, size_t size, const char *dir, const char *name)
{
    int n = snprintf(out, size, "%s/%s", dir, name);

    return (n < 0 || (size_t)n >= size) ? -1 : 0;
}


// mkdir -p: create each component of the path in turn.
// "recordings/2026-11-30" -> mkdir("recordings"), mkdir("recordings/2026-11-30")
// EEXIST is ignored because a parent usually exists already.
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

    memcpy(tmp, path, len + 1);

    if (tmp[len - 1] == '/')
        tmp[len - 1] = '\0';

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

    if (mkdir(tmp, 0755) == -1 && errno != EEXIST)
        return -1;

    return 0;
}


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

    localtime_r(&now, &tm_now);
    strftime(date, sizeof(date), "%Y-%m-%d", &tm_now);
    strftime(clock, sizeof(clock), "%H%M%S", &tm_now);

    if (join_path(date_dir, sizeof(date_dir), base, date) == -1)
    {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (fm_mkdirs(date_dir) == -1)
    {
        perror("Date directory error");
        return -1;
    }

    // mkdir() is atomic: it either creates the directory or fails with
    // EEXIST. So "try mkdir, on EEXIST try the next name" is race-free,
    // unlike "check with stat() first, then mkdir()".
    // mkdir() fails with EEXIST if the name is taken; try the next suffix.
    // This is also safe if two processes create a session at the same time.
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

        if (errno != EEXIST)
        {
            perror("Session directory error");
            return -1;
        }
    }

    errno = EEXIST;
    return -1;
}


static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}


// Read the names in a directory (skipping "." entries), sorted.
// want_dirs: 1 = only directories, 0 = only regular files.
// Returns the count; the caller frees each name.
static int read_sorted(const char *dir, int want_dirs,
                       char *names[], int max)
{
    DIR *dp;
    struct dirent *ent;
    int count = 0;

    dp = opendir(dir);
    if (dp == NULL)
        return -1;

    while ((ent = readdir(dp)) != NULL && count < max)
    {
        char path[FM_PATH_MAX];
        struct stat st;

        if (ent->d_name[0] == '.')
            continue;

        if (join_path(path, sizeof(path), dir, ent->d_name) == -1 ||
            stat(path, &st) == -1)
            continue;

        // d_type from readdir() is not set on every file system,
        // so stat() is used to check the file type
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


static void free_names(char *names[], int count)
{
    int i;

    for (i = 0; i < count; i++)
        free(names[i]);
}


static int ends_with(const char *s, const char *suffix)
{
    size_t ls = strlen(s);
    size_t lx = strlen(suffix);

    return ls >= lx && strcmp(s + ls - lx, suffix) == 0;
}


// Human-readable size: 1536 -> "1.5 KB"
static void format_size(off_t bytes, char *out, size_t size)
{
    if (bytes >= 1024 * 1024)
        snprintf(out, size, "%.1f MB", bytes / (1024.0 * 1024.0));
    else if (bytes >= 1024)
        snprintf(out, size, "%.1f KB", bytes / 1024.0);
    else
        snprintf(out, size, "%ld B", (long)bytes);
}


int fm_print_call_list(const char *base)
{
    char *dates[FM_MAX_ENTRIES];
    int ndates;
    int sessions = 0;
    int d;

    if (base == NULL)
        base = RECORDING_DIR;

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

                format_size(st.st_size, size_text, sizeof(size_text));
                localtime_r(&st.st_mtime, &tm_m);
                strftime(time_text, sizeof(time_text), "%H:%M:%S", &tm_m);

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


int fm_print_file_info(const char *path)
{
    struct stat st;
    wav_info_t info;
    char size_text[32];
    char time_text[32];
    struct tm tm_m;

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
