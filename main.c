#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <arpa/inet.h>

#include "config.h"
#include "capture.h"
#include "playback.h"
#include "ipc.h"
#include "network.h"
#include "recording.h"
#include "file_manager.h"
#include "logger.h"
#include "ring_buffer.h"
#include "processing.h"
#include "ui.h"   // [call-ui] experimental in-call screen

#define TEST_SECONDS 10

#define STATS_INTERVAL_FRAMES (SAMPLE_RATE * 5 / FRAME_SIZE)

static volatile sig_atomic_t running = 1;

// [call-ui] Shared screen state (mmap, created before fork).
// NULL when stdin/stdout is not a terminal: old text output is used.
static ui_shared_t *g_ui = NULL;


// Signal handler
static void handle_stop(int sig)
{
    (void)sig;

    running = 0;
}


// Install signal handlers
static void install_stop_handler(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));

    sa.sa_handler = handle_stop;

    sigemptyset(&sa.sa_mask);

    sa.sa_flags = 0;

    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}


// Start recording
static void call_recording_start(
    rec_stream_t stream,
    const char *rec_dir,
    const char *who
)
{
    if (rec_dir == NULL)
        return;

    if (recording_start(stream, rec_dir) == -1)
    {
        printf("[%s] Recording disabled: cannot open file in %s\n",
               who, rec_dir);
    }
}


// Write recording frame
static void call_recording_write(
    rec_stream_t stream,
    const int16_t *frame,
    const char *who
)
{
    if (recording_write(stream, frame) == -1)
    {
        printf("[%s] Recording write error, recording stopped\n",
               who);

        recording_stop(stream);
    }
}


// Capture process for pipe test
int run_capture(int fd)
{
    int16_t buffer[FRAME_SIZE];

    int overflow = 0;
    int result;
    int status = 0;

    printf("[CAPTURE] PID: %d\n",
           (int)getpid());

    if (capture_init() == -1)
        return 1;

    for (int i = 0;
         i < SAMPLE_RATE * TEST_SECONDS / FRAME_SIZE;
         i++)
    {
        result = capture_read(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            overflow++;

        if (ipc_write(fd, buffer) == -1)
        {
            status = 1;
            break;
        }
    }

    capture_close();

    printf("[CAPTURE] Overflow: %d\n", overflow);

    return status;
}


// Playback process for pipe test
int run_playback(int fd)
{
    int16_t buffer[FRAME_SIZE];

    int underflow = 0;
    int result;
    int status = 0;

    printf("[PLAYBACK] PID: %d\n",
           (int)getpid());

    if (playback_init() == -1)
        return 1;

    while (1)
    {
        result = ipc_read(fd, buffer);

        if (result == 1)
            break;

        if (result == -1)
        {
            status = 1;
            break;
        }

        result = playback_write(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            underflow++;
    }

    playback_close();

    printf("[PLAYBACK] Underflow: %d\n",
           underflow);

    return status;
}


// Capture process for shared memory
int run_capture_shared(ring_buffer_t *ring)
{
    int16_t buffer[FRAME_SIZE * CHANNELS];

    int overflow = 0;
    int result;
    int status = 0;

    printf("[CAPTURE] PID: %d\n",
           (int)getpid());

    if (capture_init() == -1)
        return 1;

    while (running)
    {
        result = capture_read(buffer);

        if (result == -1)
        {
            if (running)
                status = 1;

            break;
        }

        if (result == 1)
            overflow++;

        // Write audio to input ring buffer
        result = ring_push(
            ring,
            buffer,
            &running
        );

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            break;
    }

    capture_close();

    printf("[CAPTURE] Overflow: %d\n",
           overflow);

    return status;
}


// Sender process: shared memory -> UDP
int run_sender(
    const char *peer_ip,
    int peer_port,
    const char *rec_dir,
    ring_buffer_t *ring
)
{
    int16_t buffer[FRAME_SIZE * CHANNELS];

    net_sender_t sender;

    int result;
    int status = 0;

    printf("[SENDER] PID: %d, Sending to %s:%d\n",
           (int)getpid(), peer_ip, peer_port);

    if (net_sender_open(
            &sender,
            peer_ip,
            peer_port
        ) == -1)
    {
        return 1;
    }

    call_recording_start(
        REC_TX,
        rec_dir,
        "SENDER"
    );

    while (running)
    {
        // Read processed audio from output ring buffer
        result = ring_pop(
            ring,
            buffer,
            &running
        );

        if (result == 1)
            break;

        if (result == -1)
        {
            status = 1;
            break;
        }

        // [call-ui] mute = send (and record) silence; publish mic level
        if (g_ui != NULL)
        {
            if (g_ui->muted)
                memset(buffer, 0, sizeof(buffer));
            g_ui->tx_level = ui_frame_level(buffer, FRAME_SIZE);
        }

        // Send audio through UDP
        if (net_send_frame(&sender, buffer) == -1)
        {
            status = 1;
            break;
        }

        if (g_ui != NULL)                       // [call-ui]
            g_ui->sent = sender.sent;

        // Record transmitted audio
        call_recording_write(
            REC_TX,
            buffer,
            "SENDER"
        );
    }

    recording_stop(REC_TX);

    net_sender_close(&sender);

    printf("[SENDER] Sent: %u, Send errors: %u\n",
           sender.sent,
           sender.send_errors);

    return status;
}


// Receiver process: UDP -> speaker
int run_receiver(
    int local_port,
    const char *rec_dir
)
{
    int16_t buffer[FRAME_SIZE];

    net_receiver_t receiver;

    uint32_t recorded_lost = 0;

    int underflow = 0;
    int result;
    int status = 0;

    printf("[RECEIVER] PID: %d, Listening on UDP port %d\n",
           (int)getpid(), local_port);

    if (net_receiver_open(
            &receiver,
            local_port
        ) == -1)
    {
        return 1;
    }

    if (playback_init() == -1)
    {
        net_receiver_close(&receiver);

        return 1;
    }

    call_recording_start(
        REC_RX,
        rec_dir,
        "RECEIVER"
    );

    while (running)
    {
        result = net_recv_frame(
            &receiver,
            buffer
        );

        if (result == NET_ERROR)
        {
            status = 1;
            break;
        }

        // [call-ui] publish receive statistics
        if (g_ui != NULL)
        {
            g_ui->lost = receiver.lost;
            g_ui->late = receiver.late;
            g_ui->received = receiver.received;
            g_ui->rx_level = (result == NET_OK)
                ? ui_frame_level(buffer, FRAME_SIZE) : 0;
        }

        // Timeout or invalid packet
        if (result != NET_OK)
            continue;

        // Fill lost recording frames with silence
        if (receiver.lost != recorded_lost)
        {
            uint32_t gap;

            gap = receiver.lost - recorded_lost;

            if (gap > NET_RESYNC_FRAMES)
                gap = NET_RESYNC_FRAMES;

            recording_write_silence(
                REC_RX,
                gap
            );

            recorded_lost = receiver.lost;
        }

        // Record received audio
        call_recording_write(
            REC_RX,
            buffer,
            "RECEIVER"
        );

        // Play received audio
        result = playback_write(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            underflow++;

        if (receiver.received %
            STATS_INTERVAL_FRAMES == 0)
        {
            net_receiver_print_stats(&receiver);
        }
    }

    recording_stop(REC_RX);

    playback_close();

    net_receiver_close(&receiver);

    net_receiver_print_stats(&receiver);

    printf("[RECEIVER] Underflow: %d\n",
           underflow);

    return status;
}


// Wait for all child processes
static int wait_call_children(
    pid_t children[],
    int count
)
{
    int remaining = count;

    int failed = 0;
    int stopping = 0;

    int status;
    int stop_checks = 0;

    pid_t pid;

    struct timespec delay = {
        0,
        20000000L
    };

    while (remaining > 0)
    {
        // Check each child process
        for (int i = 0; i < count; i++)
        {
            if (children[i] <= 0)
                continue;

            pid = waitpid(
                children[i],
                &status,
                WNOHANG
            );

            if (pid == 0)
                continue;

            if (pid == -1)
            {
                if (errno == EINTR)
                    continue;

                perror("Wait error");

                failed = 1;
            }
            else
            {
                if (!WIFEXITED(status) ||
                    WEXITSTATUS(status) != 0)
                {
                    failed = 1;
                }
            }

            children[i] = 0;

            remaining--;

            // Stop remaining processes
            running = 0;
        }

        // Forward termination signal
        if (!running && !stopping)
        {
            stopping = 1;

            for (int i = 0; i < count; i++)
            {
                if (children[i] > 0)
                {
                    kill(
                        children[i],
                        SIGTERM
                    );
                }
            }
        }

        // Force termination after about 5 seconds
        if (stopping)
        {
            stop_checks++;

            if (stop_checks == 250)
            {
                for (int i = 0; i < count; i++)
                {
                    if (children[i] > 0)
                    {
                        kill(
                            children[i],
                            SIGKILL
                        );

                        failed = 1;
                    }
                }
            }
        }

        if (remaining > 0)
            nanosleep(&delay, NULL);
    }

    return failed;
}


// Network call using shared memory
static int run_network_call(
    const char *peer_ip,
    int peer_port,
    int local_port
)
{
    ring_buffer_t input;
    ring_buffer_t output;

    pid_t children[4];

    int count = 0;
    int failed = 0;

    char session_dir[FM_PATH_MAX];

    const char *rec_dir = NULL;

    install_stop_handler();


    // Create input ring buffer
    if (ring_create(&input) == -1)
    {
        perror("Input ring creation error");

        return 1;
    }


    // Create output ring buffer
    if (ring_create(&output) == -1)
    {
        perror("Output ring creation error");

        ring_destroy(&input);

        return 1;
    }

    printf("[MAIN] Shared memory created\n");

    printf("[MAIN] Peer: %s:%d, Local port: %d\n",
           peer_ip,
           peer_port,
           local_port);


    // Open system log
    log_open(NULL);

    LOG_INFO(
        "MAIN",
        "Call to %s:%d (local port %d)",
        peer_ip,
        peer_port,
        local_port
    );


    // Create recording session directory
    if (fm_create_session_dir(
            NULL,
            session_dir,
            sizeof(session_dir)
        ) == 0)
    {
        rec_dir = session_dir;

        printf("[MAIN] Recording to %s/\n",
               rec_dir);
    }
    else
    {
        printf("[MAIN] Recording disabled\n");
    }

    recording_set_call_start();

    // [call-ui] screen state shared with the children (before fork)
    if (ui_enabled() && (g_ui = ui_shared_create()) != NULL)
        g_ui->recording = (rec_dir != NULL);


    // Create four child processes
    for (int i = 0; i < 4; i++)
    {
        if (!running)
            break;

        pid_t pid = fork();

        if (pid == -1)
        {
            perror("Fork error");

            failed = 1;

            running = 0;

            break;
        }


        // Child process
        if (pid == 0)
        {
            int result = 1;

            if (g_ui != NULL)                   // [call-ui]
                ui_child_quiet();

            switch (i)
            {
                case 0:

                    // Receiver process
                    result = run_receiver(
                        local_port,
                        rec_dir
                    );

                    break;


                case 1:

                    // Sender process
                    result = run_sender(
                        peer_ip,
                        peer_port,
                        rec_dir,
                        &output
                    );

                    break;


                case 2:

                    // Processing process
                    result = processing_run(
                        &input,
                        &output,
                        &running
                    );

                    break;


                case 3:

                    // Capture process
                    result = run_capture_shared(
                        &input
                    );

                    break;
            }

            exit(result);
        }


        // Store child PID in parent process
        children[count] = pid;

        count++;

        printf("[MAIN] Child %d PID: %d\n",
               count,
               (int)pid);
    }


    printf("[MAIN] Press Ctrl+C to end the call.\n");


    // [call-ui] screen loop replaces the plain wait when on a terminal
    if (g_ui != NULL)
    {
        if (ui_run(g_ui, children, count, &running,
                   peer_ip, peer_port, rec_dir) != 0)
            failed = 1;

        ui_print_summary(g_ui, rec_dir);
        ui_shared_destroy(g_ui);
        g_ui = NULL;
    }
    // Wait for child processes
    else if (wait_call_children(
            children,
            count
        ) != 0)
    {
        failed = 1;
    }

    printf("[MAIN] All processes terminated.\n");


    // Release shared memory and semaphores
    ring_destroy(&input);

    ring_destroy(&output);

    printf("[MAIN] Shared memory released.\n");


    // Finalize recording
    if (rec_dir != NULL)
    {
        if (recording_finalize(
                rec_dir,
                peer_ip
            ) == 0)
        {
            printf("[MAIN] Recording saved: %s/%s\n",
                   rec_dir,
                   REC_MIX_FILE);
        }
        else
        {
            printf("[MAIN] Recording finalize error\n");
        }
    }


    // Close system log
    LOG_INFO(
        "MAIN",
        "Call ended%s",
        failed ? " with an error" : ""
    );

    log_close();


    if (failed)
    {
        printf("[MAIN] Call ended with an error.\n");

        return 1;
    }

    printf("[MAIN] Call ended.\n");

    return 0;
}


// Parse port number
static int parse_port(const char *text)
{
    char *end;

    long port;

    errno = 0;

    port = strtol(text, &end, 10);

    if (errno != 0 ||
        *end != '\0' ||
        port < 1 ||
        port > 65535)
    {
        return -1;
    }

    return (int)port;
}


// Print program usage
static void print_usage(const char *prog)
{
    fprintf(
        stderr,
        "Usage:\n"
        "  %s                                   "
        "local loopback test (%d s)\n"
        "  %s <peer_ip> [peer_port] [local_port] "
        "UDP voice call (default port %d)\n",
        prog,
        TEST_SECONDS,
        prog,
        DEFAULT_PORT
    );
}


// Local loopback test using pipe
static int run_loopback_test(void)
{
    int pipefd[2];

    pid_t capture_pid;
    pid_t playback_pid;

    int capture_status;
    int playback_status;


    // Create pipe
    if (ipc_create(pipefd) == -1)
        return 1;


    // Create capture process
    capture_pid = fork();

    if (capture_pid == -1)
    {
        perror("Capture fork error");

        ipc_close(pipefd[0]);
        ipc_close(pipefd[1]);

        return 1;
    }


    if (capture_pid == 0)
    {
        ipc_close(pipefd[0]);

        int result = run_capture(pipefd[1]);

        ipc_close(pipefd[1]);

        exit(result);
    }


    // Create playback process
    playback_pid = fork();

    if (playback_pid == -1)
    {
        perror("Playback fork error");

        ipc_close(pipefd[0]);
        ipc_close(pipefd[1]);

        kill(capture_pid, SIGTERM);

        waitpid(capture_pid, NULL, 0);

        return 1;
    }


    if (playback_pid == 0)
    {
        ipc_close(pipefd[1]);

        int result = run_playback(pipefd[0]);

        ipc_close(pipefd[0]);

        exit(result);
    }


    // Close unused pipe descriptors
    ipc_close(pipefd[0]);
    ipc_close(pipefd[1]);

    printf("[MAIN] Capture PID: %d\n",
           (int)capture_pid);

    printf("[MAIN] Playback PID: %d\n",
           (int)playback_pid);


    // Wait for both processes
    if (waitpid(capture_pid, &capture_status, 0) == -1)
    {
        perror("Capture wait error");

        kill(playback_pid, SIGTERM);
        waitpid(playback_pid, NULL, 0);

        return 1;
    }

    if (waitpid(playback_pid, &playback_status, 0) == -1)
    {
        perror("Playback wait error");

        return 1;
    }


    // Check process exit status
    if (!WIFEXITED(capture_status) ||
        WEXITSTATUS(capture_status) != 0 ||
        !WIFEXITED(playback_status) ||
        WEXITSTATUS(playback_status) != 0)
    {
        printf("[MAIN] Audio test failed.\n");

        return 1;
    }

    printf("[MAIN] All processes terminated.\n");

    printf("[MAIN] Audio test completed.\n");

    return 0;
}


// Main process
int main(int argc, char *argv[])
{
    int peer_port = DEFAULT_PORT;
    int local_port = DEFAULT_PORT;


    // Disable stdout buffering
    setvbuf(stdout, NULL, _IONBF, 0);


    // Handle broken pipe
    signal(SIGPIPE, SIG_IGN);


    // Check arguments
    if (argc > 4)
    {
        print_usage(argv[0]);

        return 1;
    }


    // Check peer IP address
    if (argc >= 2)
    {
        struct in_addr addr;

        if (inet_pton(
                AF_INET,
                argv[1],
                &addr
            ) != 1)
        {
            fprintf(
                stderr,
                "Invalid peer IP address: %s\n",
                argv[1]
            );

            print_usage(argv[0]);

            return 1;
        }
    }


    // Check peer port
    if (argc >= 3 &&
        (peer_port = parse_port(argv[2])) == -1)
    {
        fprintf(
            stderr,
            "Invalid peer port: %s\n",
            argv[2]
        );

        return 1;
    }


    // Set local port
    local_port = peer_port;


    if (argc == 4 &&
        (local_port = parse_port(argv[3])) == -1)
    {
        fprintf(
            stderr,
            "Invalid local port: %s\n",
            argv[3]
        );

        return 1;
    }


    printf("=== UNIX Voice Communication ===\n");

    printf("[MAIN] PID: %d\n",
           (int)getpid());


    // Run local pipe test
    if (argc == 1)
        return run_loopback_test();


    // Run shared memory network call
    return run_network_call(
        argv[1],
        peer_port,
        local_port
    );
}
