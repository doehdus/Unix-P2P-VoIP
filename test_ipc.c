#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>

#include "config.h"
#include "ring_buffer.h"
#include "processing.h"

#define TEST_FRAMES 128

static volatile sig_atomic_t running = 1;


// Stop signal handler
static void handle_stop(int sig)
{
    (void)sig;

    running = 0;
}


// Generate test audio data
static void make_frame(int16_t *frame, int number)
{
    for (int i = 0; i < FRAME_SIZE * CHANNELS; i++)
    {
        frame[i] = number + i;
    }
}


// Check received audio data
static int check_frame(int16_t *frame, int number)
{
    for (int i = 0; i < FRAME_SIZE * CHANNELS; i++)
    {
        if (frame[i] != number + i)
            return -1;
    }

    return 0;
}


int main(void)
{
    ring_buffer_t input;
    ring_buffer_t output;

    int16_t frame[FRAME_SIZE * CHANNELS];

    pid_t pid;
    int status;
    int failed = 0;

    signal(SIGTERM, handle_stop);
    signal(SIGINT, handle_stop);
    signal(SIGALRM, handle_stop);

    printf("=== IPC Test ===\n");


    // Create input ring buffer
    if (ring_create(&input) == -1)
    {
        perror("Input ring creation error");

        return 1;
    }

    printf("[PASS] Input shared memory created\n");


    // Create output ring buffer
    if (ring_create(&output) == -1)
    {
        perror("Output ring creation error");

        ring_destroy(&input);

        return 1;
    }

    printf("[PASS] Output shared memory created\n");


    // Create processing process
    pid = fork();

    if (pid == -1)
    {
        perror("Fork error");

        ring_destroy(&input);
        ring_destroy(&output);

        return 1;
    }


    // Child process
    if (pid == 0)
    {
        int result;

        result = processing_run(
            &input,
            &output,
            &running
        );

        _exit(result);
    }


    printf("[PASS] Processing process created\n");

    // Stop the test if it takes too long
    alarm(10);


    // Send and receive test frames
    for (int i = 0; i < TEST_FRAMES; i++)
    {
        make_frame(frame, i);

        if (ring_push(&input, frame, &running) != 0)
        {
            printf("[FAIL] Ring push error\n");

            failed = 1;
            break;
        }


        if (ring_pop(&output, frame, &running) != 0)
        {
            printf("[FAIL] Ring pop error\n");

            failed = 1;
            break;
        }


        if (check_frame(frame, i) == -1)
        {
            printf("[FAIL] Frame %d mismatch\n", i);

            failed = 1;
            break;
        }
    }

    alarm(0);


    if (!failed)
    {
        printf("[PASS] %d PCM frames transferred\n",
               TEST_FRAMES);

        printf("[PASS] Audio data integrity\n");

        printf("[PASS] Ring buffer wrap-around\n");
    }


    // Stop processing process
    kill(pid, SIGTERM);

    if (waitpid(pid, &status, 0) == -1)
    {
        perror("Wait error");

        return 1;
    }

    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    {
        printf("[FAIL] Processing termination\n");

        failed = 1;
    }
    else
    {
        printf("[PASS] Processing process terminated\n");
    }


    // Release shared resources
    ring_destroy(&input);
    ring_destroy(&output);

    printf("[PASS] Shared resources cleanup called\n");


    if (failed)
    {
        printf("=== TEST FAILED ===\n");

        return 1;
    }

    printf("=== ALL TESTS PASSED ===\n");

    return 0;
}
