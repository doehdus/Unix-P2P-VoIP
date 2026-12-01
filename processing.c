#include <stdio.h>
#include <unistd.h>

#include "processing.h"


// Process one audio frame
void processing_apply(int16_t *frame)
{
    (void)frame;
}


// Processing child process
int processing_run(
    ring_buffer_t *input,
    ring_buffer_t *output,
    const volatile sig_atomic_t *running
)
{
    int16_t frame[FRAME_SIZE * CHANNELS];

    int result;

    printf("[PROCESSING] PID: %d\n",
           (int)getpid());

    while (*running)
    {
        // Read audio frame
        result = ring_pop(input, frame, running);

        if (result == 1)
            return 0;

        if (result == -1)
            return 1;


        // Process audio frame
        processing_apply(frame);


        // Write processed audio frame
        result = ring_push(output, frame, running);

        if (result == 1)
            return 0;

        if (result == -1)
            return 1;
    }

    return 0;
}
