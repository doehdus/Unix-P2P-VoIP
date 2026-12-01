/*
 * wav.c - WAV(PCM) 파일 입출력 구현
 *
 * 작성자 : Kim Junyeop (녹음 / 파일 관리)
 *
 * 녹음 파일을 쓰는 순서
 *   1. wav_open()  : 파일을 만들고, 데이터 크기를 0으로 적은 헤더를 쓴다.
 *                    (녹음이 끝나기 전에는 최종 길이를 모르기 때문)
 *   2. wav_write() : write()로 파일 끝에 샘플을 이어 붙인다.
 *   3. wav_close() : lseek()으로 파일 맨 앞(오프셋 0)으로 돌아가
 *                    실제 크기로 헤더를 다시 쓰고 close()한다.
 *
 * 헤더 구조는 wav.h 참고.
 */

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/stat.h>

#include "config.h"
#include "wav.h"

// WAV는 모든 숫자를 리틀엔디언(낮은 바이트가 먼저)으로 저장한다.
// CPU의 엔디언과 상관없이 올바른 파일이 되도록 바이트 단위로 직접 나눠 쓴다.

// 16비트 값을 리틀엔디언 2바이트로 저장
static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);             // 하위 바이트
    p[1] = (uint8_t)((v >> 8) & 0xff);      // 상위 바이트
}


// 32비트 값을 리틀엔디언 4바이트로 저장
static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}


// 리틀엔디언 2바이트를 16비트 값으로 읽기
static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}


// 리틀엔디언 4바이트를 32비트 값으로 읽기
static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}


// 모든 바이트를 쓸 때까지 write() 반복
// write()는 요청보다 적게 쓰고 반환할 수 있고, 시그널(예: Ctrl+C → SIGINT)이
// 오면 EINTR로 실패할 수 있으므로 루프 안에서 호출한다.
// 반환값: 0 성공, -1 실패
static int write_all(int fd, const void *buf, size_t len)
{
    const char *data = (const char *)buf;
    size_t total = 0;
    ssize_t result;

    while (total < len)
    {
        result = write(fd, data + total, len - total);

        if (result == -1)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }

        total += (size_t)result;
    }

    return 0;
}


// 정확히 len바이트를 읽을 때까지 read() 반복
// 반환값: 읽은 바이트 수 (파일 끝에 닿았을 때만 len보다 작음), 오류 시 -1
static ssize_t read_full(int fd, void *buf, size_t len)
{
    char *data = (char *)buf;
    size_t total = 0;
    ssize_t result;

    while (total < len)
    {
        result = read(fd, data + total, len - total);

        if (result == -1)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }

        // 0 = 파일 끝(EOF)
        if (result == 0)
            break;

        total += (size_t)result;
    }

    return (ssize_t)total;
}


// PCM 데이터 data_bytes바이트에 맞는 44바이트 헤더 만들기
static void build_header(uint8_t h[WAV_HEADER_BYTES], uint32_t data_bytes)
{
    const uint16_t block_align = CHANNELS * BIT_DEPTH / 8;     // 샘플 1개 = 2바이트
    const uint32_t byte_rate = SAMPLE_RATE * block_align;      // 초당 32000바이트

    // RIFF 청크: 파일 전체를 감싸는 껍데기
    memcpy(h, "RIFF", 4);
    put_le32(h + 4, 36 + data_bytes);       // 파일 크기 - 8
    memcpy(h + 8, "WAVE", 4);

    // fmt 청크: 오디오 형식 정보
    memcpy(h + 12, "fmt ", 4);
    put_le32(h + 16, 16);                   // fmt 청크 크기 (PCM은 16)
    put_le16(h + 20, 1);                    // 오디오 형식 1 = PCM (압축 없음)
    put_le16(h + 22, CHANNELS);
    put_le32(h + 24, SAMPLE_RATE);
    put_le32(h + 28, byte_rate);
    put_le16(h + 32, block_align);
    put_le16(h + 34, BIT_DEPTH);

    // data 청크: 뒤에 이어질 PCM 데이터 크기
    memcpy(h + 36, "data", 4);
    put_le32(h + 40, data_bytes);
}


// WAV 파일을 만들고 크기 0으로 헤더를 쓴다.
// 실제 크기는 wav_close()가 채운다.
int wav_open(wav_writer_t *writer, const char *path)
{
    uint8_t header[WAV_HEADER_BYTES];

    // O_CREAT: 없으면 생성, O_TRUNC: 이미 있으면 내용을 비우고 시작
    // 0644: rw-r--r-- (소유자는 쓰기 가능, 다른 사용자는 읽기만)
    writer->fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    writer->data_bytes = 0;

    if (writer->fd == -1)
    {
        perror("WAV open error");
        return -1;
    }

    build_header(header, 0);

    if (write_all(writer->fd, header, sizeof(header)) == -1)
    {
        perror("WAV header write error");
        close(writer->fd);
        writer->fd = -1;
        return -1;
    }

    return 0;
}


// PCM 샘플 count개를 파일 끝에 이어 쓰기
int wav_write(wav_writer_t *writer, const int16_t *samples, size_t count)
{
    uint8_t buf[FRAME_BYTES];
    size_t done = 0;        // 지금까지 쓴 샘플 수

    if (writer->fd == -1)
        return -1;

    // WAV 데이터는 리틀엔디언이다. 빅엔디언 CPU에서도 올바른 파일이 되도록
    // 바이트를 직접 배치한다. 한 번에 최대 1프레임씩 처리해서 버퍼를 작게
    // 유지하고, 프레임마다 write() 한 번만 호출한다.
    while (done < count)
    {
        size_t n = count - done;
        size_t i;

        if (n > FRAME_SIZE)
            n = FRAME_SIZE;

        for (i = 0; i < n; i++)
            put_le16(buf + i * 2, (uint16_t)samples[done + i]);

        if (write_all(writer->fd, buf, n * 2) == -1)
        {
            perror("WAV data write error");
            return -1;
        }

        writer->data_bytes += (uint32_t)(n * 2);
        done += n;
    }

    return 0;
}


// 오디오 1프레임(FRAME_SIZE 샘플) 이어 쓰기
int wav_write_frame(wav_writer_t *writer, const int16_t *frame)
{
    return wav_write(writer, frame, FRAME_SIZE * CHANNELS);
}


// 녹음을 계속하면서 헤더만 그 자리에서 다시 쓰기
// pwrite()는 지정한 오프셋(0)에 쓰되 파일 오프셋을 움직이지 않는다.
// 그래서 다음 wav_write()는 여전히 파일 끝에 이어 붙는다.
// (wav_close()는 바로 파일을 닫으므로 lseek()을 써도 상관없다.)
int wav_update_header(wav_writer_t *writer)
{
    uint8_t header[WAV_HEADER_BYTES];
    ssize_t result;

    if (writer->fd == -1)
        return -1;

    build_header(header, writer->data_bytes);

    // 시그널로 중단되면 다시 시도
    do
        result = pwrite(writer->fd, header, sizeof(header), 0);
    while (result == -1 && errno == EINTR);

    return result == (ssize_t)sizeof(header) ? 0 : -1;
}


// lseek()으로 파일 맨 앞으로 돌아가 최종 크기를 쓰고 파일 닫기
int wav_close(wav_writer_t *writer)
{
    uint8_t header[WAV_HEADER_BYTES];
    int status = 0;

    if (writer->fd == -1)
        return -1;

    build_header(header, writer->data_bytes);

    // wav_open()에서 크기 0으로 썼던 헤더를, 이제 길이를 알았으니
    // 파일 오프셋을 처음으로 옮겨 44바이트 헤더를 그 자리에 덮어쓴다.
    if (lseek(writer->fd, 0, SEEK_SET) == (off_t)-1 ||
        write_all(writer->fd, header, sizeof(header)) == -1)
    {
        perror("WAV header update error");
        status = -1;
    }

    if (close(writer->fd) == -1)
        status = -1;

    writer->fd = -1;
    return status;
}


// WAV 파일을 열어 헤더를 검사하고 PCM 데이터 시작 위치로 이동
// WAV 파일은 여러 "청크"(4바이트 이름 + 4바이트 크기 + 내용)로 이루어진다.
// "fmt "와 "data"가 아닌 청크(예: "LIST" 메타데이터)는 건너뛴다.
// 반환값: 0 성공, -1 실패 (형식이 틀리면 errno = EINVAL)
int wav_reader_open(wav_reader_t *reader, const char *path)
{
    uint8_t riff[12];
    uint8_t chunk[8];
    uint8_t fmt[16];
    int have_fmt = 0;       // fmt 청크를 읽었는지
    struct stat st;

    memset(reader, 0, sizeof(*reader));
    reader->fd = open(path, O_RDONLY);

    if (reader->fd == -1)
        return -1;

    // 맨 앞 12바이트: "RIFF" + 크기 + "WAVE"인지 확인
    if (read_full(reader->fd, riff, 12) != 12 ||
        memcmp(riff, "RIFF", 4) != 0 || memcmp(riff + 8, "WAVE", 4) != 0)
        goto invalid;

    // data 청크를 찾을 때까지 청크를 하나씩 읽음
    for (;;)
    {
        uint32_t size;

        // 청크 헤더 8바이트: 이름 4바이트 + 크기 4바이트
        if (read_full(reader->fd, chunk, 8) != 8)
            goto invalid;

        size = get_le32(chunk + 4);

        if (memcmp(chunk, "fmt ", 4) == 0)
        {
            // fmt 청크: 채널 수, 샘플링 속도, 비트 수를 읽음
            if (size < 16 || read_full(reader->fd, fmt, 16) != 16)
                goto invalid;

            reader->info.channels = get_le16(fmt + 2);
            reader->info.sample_rate = get_le32(fmt + 4);
            reader->info.bits_per_sample = get_le16(fmt + 14);
            have_fmt = 1;

            // 16바이트보다 긴 fmt 청크의 나머지를 건너뜀
            // (청크 크기가 홀수면 뒤에 1바이트 패딩이 붙는 것이 WAV 규칙)
            if (lseek(reader->fd, (off_t)(size - 16 + (size & 1)),
                      SEEK_CUR) == (off_t)-1)
                goto invalid;
        }
        else if (memcmp(chunk, "data", 4) == 0)
        {
            off_t here;

            // 형식 정보 없이 데이터가 먼저 나오면 잘못된 파일
            if (!have_fmt)
                goto invalid;

            // 제대로 닫히지 않은 녹음 파일은 헤더의 크기가 0이다.
            // 그런 경우(또는 헤더 크기가 실제보다 큰 경우)에는 실제 파일
            // 크기로 데이터 길이를 계산한다.
            here = lseek(reader->fd, 0, SEEK_CUR);      // 현재 위치 = PCM 시작
            if (fstat(reader->fd, &st) == 0 && here != (off_t)-1)
            {
                uint32_t actual = (uint32_t)(st.st_size - here);
                if (size == 0 || size > actual)
                    size = actual;
            }

            reader->info.data_bytes = size;
            reader->remaining = size;
            break;
        }
        else
        {
            // 모르는 청크는 내용(+ 패딩)을 건너뜀
            if (lseek(reader->fd, (off_t)(size + (size & 1)),
                      SEEK_CUR) == (off_t)-1)
                goto invalid;
        }
    }

    // 필수 형식 값이 0이면 잘못된 파일 (아래 나눗셈에서 0으로 나누는 것도 방지)
    if (reader->info.channels == 0 || reader->info.sample_rate == 0 ||
        reader->info.bits_per_sample == 0)
        goto invalid;

    // 재생 길이(초) = 데이터 바이트 / 초당 바이트 수
    reader->info.seconds = (double)reader->info.data_bytes /
        ((double)reader->info.sample_rate * reader->info.channels *
         (reader->info.bits_per_sample / 8.0));

    return 0;

invalid:
    close(reader->fd);
    reader->fd = -1;
    errno = EINVAL;
    return -1;
}


// 16비트 샘플을 최대 count개 읽기
// 반환값: 읽은 샘플 수, 파일 끝이면 0, 오류 시 -1
long wav_read(wav_reader_t *reader, int16_t *samples, size_t count)
{
    uint8_t buf[FRAME_BYTES];
    size_t done = 0;

    // 16비트 PCM만 지원
    if (reader->fd == -1 || reader->info.bits_per_sample != 16)
        return -1;

    while (done < count && reader->remaining >= 2)
    {
        size_t n = count - done;
        ssize_t got;
        size_t i;

        // 한 번에 최대 1프레임, 남은 데이터보다 많이 읽지 않음
        if (n > FRAME_SIZE)
            n = FRAME_SIZE;
        if (n * 2 > reader->remaining)
            n = reader->remaining / 2;

        got = read_full(reader->fd, buf, n * 2);
        if (got == -1)
            return -1;

        // 리틀엔디언 바이트를 샘플 값으로 변환
        for (i = 0; i < (size_t)got / 2; i++)
            samples[done + i] = (int16_t)get_le16(buf + i * 2);

        done += (size_t)got / 2;
        reader->remaining -= (uint32_t)got;

        // 요청보다 적게 읽혔으면 파일이 예상보다 일찍 끝난 것
        if ((size_t)got < n * 2)
            break;
    }

    return (long)done;
}


// 읽기용 WAV 파일 닫기
void wav_reader_close(wav_reader_t *reader)
{
    if (reader->fd != -1)
        close(reader->fd);
    reader->fd = -1;
}


// 헤더 정보만 읽기 (열어서 정보만 복사하고 바로 닫음)
int wav_read_info(const char *path, wav_info_t *info)
{
    wav_reader_t reader;

    if (wav_reader_open(&reader, path) == -1)
        return -1;

    *info = reader.info;
    wav_reader_close(&reader);
    return 0;
}
