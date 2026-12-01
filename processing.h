#ifndef PROCESSING_H
#define PROCESSING_H

#include "ring_buffer.h"

void processing_apply(int16_t *frame);

int processing_run(
        ring_buffer_t *input,
        ring_buffer_t *output,
        const volatile sig_atomic_t *running
);

#endif
