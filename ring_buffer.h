#ifndef RING_BUFFER_H
#define RING_BUFFER_H

#include <stdint.h>
#include <signal.h>
#include <semaphore.h>

#include "config.h"

typedef struct
{
    unsigned int read_pos;
    unsigned int write_pos;

    int16_t frames[RING_BUFFER_SIZE]
                  [FRAME_SIZE * CHANNELS];

} ring_data_t;


typedef struct
{
    ring_data_t *data;

    sem_t *empty;
    sem_t *full;

} ring_buffer_t;


int ring_create(ring_buffer_t *ring);

void ring_destroy(ring_buffer_t *ring);

int ring_push(
    ring_buffer_t *ring,
    const int16_t *frame,
    const volatile sig_atomic_t *running
);

int ring_pop(
    ring_buffer_t *ring,
    int16_t *frame,
    const volatile sig_atomic_t *running
);

#endif
