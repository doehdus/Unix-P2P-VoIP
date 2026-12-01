#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <time.h>

#include <sys/types.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/sem.h>

#include "ring_buffer.h"

#define SEM_EMPTY 0
#define SEM_FULL 1
#define SEM_COUNT 2


union ring_semun
{
    int val;
    struct semid_ds *buf;
    unsigned short *array;
};


// Create shared memory and semaphores
int ring_create(ring_buffer_t *ring)
{
    union ring_semun arg;

    unsigned short values[SEM_COUNT];

    int saved;

    ring->shmid = -1;
    ring->semid = -1;
    ring->data = NULL;


    // Create System V shared memory
    ring->shmid = shmget(
        IPC_PRIVATE,
        sizeof(ring_data_t),
        IPC_CREAT | 0600
    );

    if (ring->shmid == -1)
        return -1;


    // Attach shared memory
    ring->data = shmat(
        ring->shmid,
        NULL,
        0
    );

    if (ring->data == (void *)-1)
    {
        ring->data = NULL;

        goto fail;
    }


    // Initialize shared memory
    memset(
        ring->data,
        0,
        sizeof(ring_data_t)
    );


    // Create System V semaphore set
    ring->semid = semget(
        IPC_PRIVATE,
        SEM_COUNT,
        IPC_CREAT | 0600
    );

    if (ring->semid == -1)
        goto fail;


    // Initialize semaphore values
    values[SEM_EMPTY] = RING_BUFFER_SIZE;
    values[SEM_FULL] = 0;

    arg.array = values;

    if (semctl(
            ring->semid,
            0,
            SETALL,
            arg
        ) == -1)
    {
        goto fail;
    }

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
    // Remove semaphore set
    if (ring->semid != -1)
    {
        if (semctl(
                ring->semid,
                0,
                IPC_RMID
            ) == -1)
        {
            perror("Semaphore removal error");
        }

        ring->semid = -1;
    }


    // Mark shared memory for removal
    if (ring->shmid != -1)
    {
        if (shmctl(
                ring->shmid,
                IPC_RMID,
                NULL
            ) == -1)
        {
            perror("Shared memory removal error");
        }

        ring->shmid = -1;
    }


    // Detach shared memory
    if (ring->data != NULL)
    {
        if (shmdt(ring->data) == -1)
            perror("Shared memory detach error");

        ring->data = NULL;
    }
}


// Semaphore V operation
static int signal_slot(
    int semid,
    unsigned short number
)
{
    struct sembuf operation;

    operation.sem_num = number;
    operation.sem_op = 1;
    operation.sem_flg = 0;

    while (semop(
               semid,
               &operation,
               1
           ) == -1)
    {
        if (errno != EINTR)
            return -1;
    }

    return 0;
}


// Semaphore P operation
static int wait_slot(
    int semid,
    unsigned short number,
    const volatile sig_atomic_t *running
)
{
    struct sembuf operation;

    const struct timespec delay = {
        0,
        2000000L
    };

    operation.sem_num = number;
    operation.sem_op = -1;
    operation.sem_flg = IPC_NOWAIT;


    while (*running)
    {
        if (semop(
                semid,
                &operation,
                1
            ) == 0)
        {
            if (!*running)
            {
                if (signal_slot(
                        semid,
                        number
                    ) == -1)
                {
                    return -1;
                }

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
    int result;

    // P operation on EMPTY semaphore
    result = wait_slot(
        ring->semid,
        SEM_EMPTY,
        running
    );

    if (result != 0)
        return result;


    // Copy PCM data to shared memory
    memcpy(
        ring->data->frames[ring->data->write_pos],
        frame,
        FRAME_BYTES
    );


    // Move write position
    ring->data->write_pos =
        (ring->data->write_pos + 1)
        % RING_BUFFER_SIZE;


    // V operation on FULL semaphore
    if (signal_slot(
            ring->semid,
            SEM_FULL
        ) == -1)
    {
        return -1;
    }

    return 0;
}


// Read one audio frame
int ring_pop(
    ring_buffer_t *ring,
    int16_t *frame,
    const volatile sig_atomic_t *running
)
{
    int result;

    // P operation on FULL semaphore
    result = wait_slot(
        ring->semid,
        SEM_FULL,
        running
    );

    if (result != 0)
        return result;


    // Read PCM data from shared memory
    memcpy(
        frame,
        ring->data->frames[ring->data->read_pos],
        FRAME_BYTES
    );


    // Move read position
    ring->data->read_pos =
        (ring->data->read_pos + 1)
        % RING_BUFFER_SIZE;


    // V operation on EMPTY semaphore
    if (signal_slot(
            ring->semid,
            SEM_EMPTY
        ) == -1)
    {
        return -1;
    }

    return 0;
}
