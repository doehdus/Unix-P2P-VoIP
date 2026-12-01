#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>

#include "ring_buffer.h"

static unsigned ring_id;


// Create a named semaphore
static sem_t *make_sem(const char *name, unsigned value)
{
    sem_t *s = sem_open(name, O_CREAT | O_EXCL, 0600, value);

    if (s == SEM_FAILED)
        return SEM_FAILED;

    if (sem_unlink(name) == -1)
    {
        int saved = errno;

        sem_close(s);

        errno = saved;

        return SEM_FAILED;
    }

    return s;
}


// Create shared memory and semaphores
int ring_create(ring_buffer_t *ring)
{
    char shm_name[32];
    char empty_name[32];
    char full_name[32];

    unsigned id = ++ring_id;

    int fd;
    int saved;

    ring->data = NULL;
    ring->empty = SEM_FAILED;
    ring->full = SEM_FAILED;

    snprintf(shm_name, sizeof(shm_name),
             "/vc_%ld_%u_m", (long)getpid(), id);

    snprintf(empty_name, sizeof(empty_name),
             "/vc_%ld_%u_e", (long)getpid(), id);

    snprintf(full_name, sizeof(full_name),
             "/vc_%ld_%u_f", (long)getpid(), id);


    // Create shared memory
    fd = shm_open(
        shm_name,
        O_CREAT | O_EXCL | O_RDWR,
        0600
    );

    if (fd == -1)
        return -1;


    // Remove the shared memory name
    if (shm_unlink(shm_name) == -1)
    {
        saved = errno;

        close(fd);

        errno = saved;

        return -1;
    }


    // Set shared memory size
    if (ftruncate(fd, sizeof(ring_data_t)) == -1)
    {
        saved = errno;

        close(fd);

        errno = saved;

        return -1;
    }


    // Map shared memory
    ring->data = mmap(
        NULL,
        sizeof(ring_data_t),
        PROT_READ | PROT_WRITE,
        MAP_SHARED,
        fd,
        0
    );

    saved = errno;

    close(fd);

    if (ring->data == MAP_FAILED)
    {
        ring->data = NULL;

        errno = saved;

        return -1;
    }


    // Initialize ring buffer
    memset(ring->data, 0, sizeof(ring_data_t));


    // Create empty semaphore
    ring->empty = make_sem(
        empty_name,
        RING_BUFFER_SIZE
    );

    if (ring->empty == SEM_FAILED)
        goto fail;


    // Create full semaphore
    ring->full = make_sem(full_name, 0);

    if (ring->full == SEM_FAILED)
        goto fail;

    return 0;


fail:

    saved = errno;

    ring_destroy(ring);

    errno = saved;

    return -1;
}


// Release shared memory and semaphores
void ring_destroy(ring_buffer_t *ring)
{
    if (ring->empty != SEM_FAILED)
        sem_close(ring->empty);

    if (ring->full != SEM_FAILED)
        sem_close(ring->full);

    if (ring->data != NULL)
        munmap(ring->data, sizeof(ring_data_t));

    ring->empty = SEM_FAILED;
    ring->full = SEM_FAILED;
    ring->data = NULL;
}


// Wait for an available buffer slot
static int wait_slot(
    sem_t *sem,
    const volatile sig_atomic_t *running
)
{
    const struct timespec delay = {0, 2000000L};

    while (*running)
    {
        if (sem_trywait(sem) == 0)
        {
            if (!*running)
            {
                if (sem_post(sem) == -1)
                    return -1;

                return 1;
            }

            return 0;
        }

        if (errno == EINTR)
            continue;

        if (errno != EAGAIN)
            return -1;

        nanosleep(&delay, NULL);
    }

    return 1;
}


// Write one audio frame
int ring_push(
    ring_buffer_t *ring,
    const int16_t *frame,
    const volatile sig_atomic_t *running
)
{
    int rc = wait_slot(ring->empty, running);

    if (rc != 0)
        return rc;

    memcpy(
        ring->data->frames[ring->data->write_pos],
        frame,
        FRAME_BYTES
    );

    ring->data->write_pos =
        (ring->data->write_pos + 1) % RING_BUFFER_SIZE;

    if (sem_post(ring->full) == -1)
        return -1;

    return 0;
}


// Read one audio frame
int ring_pop(
    ring_buffer_t *ring,
    int16_t *frame,
    const volatile sig_atomic_t *running
)
{
    int rc = wait_slot(ring->full, running);

    if (rc != 0)
        return rc;

    memcpy(
        frame,
        ring->data->frames[ring->data->read_pos],
        FRAME_BYTES
    );

    ring->data->read_pos =
        (ring->data->read_pos + 1) % RING_BUFFER_SIZE;

    if (sem_post(ring->empty) == -1)
        return -1;

    return 0;
}
