#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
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
#include "ui.h"   // [call-ui] experimental in-call screen

#define TEST_SECONDS 10

// Print receiver statistics every ~5 seconds
#define STATS_INTERVAL_FRAMES (SAMPLE_RATE * 5 / FRAME_SIZE)

// Cleared by SIGINT/SIGTERM to end a network call
static volatile sig_atomic_t running = 1;

// [call-ui] Shared screen state (mmap, created before fork).
// NULL when stdin/stdout is not a terminal: old text output is used.
static ui_shared_t *g_ui = NULL;


// Signal handler: request a clean shutdown
static void handle_stop(int sig)
{
    (void)sig;
    running = 0;
}


// Install the shutdown handler (inherited by forked children)
static void install_stop_handler(void)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop;
    sigemptyset(&sa.sa_mask);

    // No SA_RESTART: blocking calls return EINTR so loops can exit
    sa.sa_flags = 0;

    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}


// Start recording one stream of the call; the call goes on without
// recording if the file cannot be opened (rec_dir == NULL: no recording)
static void call_recording_start(rec_stream_t stream, const char *rec_dir,
                                 const char *who)
{
    if (rec_dir == NULL)
        return;

    if (recording_start(stream, rec_dir) == -1)
        printf("[%s] Recording disabled: cannot open file in %s\n",
               who, rec_dir);
}


// Record one frame; on a write error (e.g. disk full) stop recording
// this stream but keep the call running
static void call_recording_write(rec_stream_t stream, const int16_t *frame,
                                 const char *who)
{
    if (recording_write(stream, frame) == -1)
    {
        printf("[%s] Recording write error, recording stopped\n", who);
        recording_stop(stream);
    }
}


// Capture child process
int run_capture(int fd)
{
    int16_t buffer[FRAME_SIZE];
    int overflow = 0;
    int result;
    int status = 0;

    printf("[CAPTURE] PID: %d\n", (int)getpid());

    if (capture_init() == -1)
        return 1;

    // Capture audio frames for 10 seconds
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


// Playback child process
int run_playback(int fd)
{
    int16_t buffer[FRAME_SIZE];
    int underflow = 0;
    int result;
    int status = 0;

    printf("[PLAYBACK] PID: %d\n", (int)getpid());

    if (playback_init() == -1)
        return 1;

    // Receive and play audio frames
    while (1)
    {
        result = ipc_read(fd, buffer);

        // End of pipe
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

    printf("[PLAYBACK] Underflow: %d\n", underflow);

    return status;
}


// Sender child process: microphone -> UDP (and tx.wav if rec_dir != NULL)
int run_sender(const char *peer_ip, int peer_port, const char *rec_dir)
{
    int16_t buffer[FRAME_SIZE];
    net_sender_t sender;
    int overflow = 0;
    int result;
    int status = 0;

    printf("[SENDER] PID: %d, Sending to %s:%d\n",
           (int)getpid(), peer_ip, peer_port);

    if (net_sender_open(&sender, peer_ip, peer_port) == -1)
        return 1;

    if (capture_init() == -1)
    {
        net_sender_close(&sender);
        return 1;
    }

    call_recording_start(REC_TX, rec_dir, "SENDER");

    // Send audio frames until the call ends
    while (running)
    {
        result = capture_read(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            overflow++;

        // [call-ui] mute = send (and record) silence; publish mic level
        if (g_ui != NULL)
        {
            if (g_ui->muted)
                memset(buffer, 0, sizeof(buffer));
            g_ui->tx_level = ui_frame_level(buffer, FRAME_SIZE);
        }

        if (net_send_frame(&sender, buffer) == -1)
        {
            status = 1;
            break;
        }

        if (g_ui != NULL)                       // [call-ui]
            g_ui->sent = sender.sent;

        call_recording_write(REC_TX, buffer, "SENDER");
    }

    recording_stop(REC_TX);
    capture_close();
    net_sender_close(&sender);

    printf("[SENDER] Sent: %u, Send errors: %u, Overflow: %d\n",
           sender.sent, sender.send_errors, overflow);

    return status;
}


// Receiver child process: UDP -> speaker (and rx.wav if rec_dir != NULL)
int run_receiver(int local_port, const char *rec_dir)
{
    int16_t buffer[FRAME_SIZE];
    net_receiver_t receiver;
    uint32_t recorded_lost = 0;
    int underflow = 0;
    int result;
    int status = 0;

    printf("[RECEIVER] PID: %d, Listening on UDP port %d\n",
           (int)getpid(), local_port);

    if (net_receiver_open(&receiver, local_port) == -1)
        return 1;

    if (playback_init() == -1)
    {
        net_receiver_close(&receiver);
        return 1;
    }

    call_recording_start(REC_RX, rec_dir, "RECEIVER");

    // Receive and play audio frames until the call ends
    while (running)
    {
        result = net_recv_frame(&receiver, buffer);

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

        // Timeout or late/invalid packet
        if (result != NET_OK)
            continue;

        // Frames lost just before this one: record silence so rx.wav
        // stays on the same time line as tx.wav. Longer gaps are also
        // filled by recording_write() from the call start time, so the
        // count is capped to guard against a bogus sequence jump.
        if (receiver.lost != recorded_lost)
        {
            uint32_t gap = receiver.lost - recorded_lost;

            if (gap > NET_RESYNC_FRAMES)
                gap = NET_RESYNC_FRAMES;

            recording_write_silence(REC_RX, gap);
            recorded_lost = receiver.lost;
        }

        call_recording_write(REC_RX, buffer, "RECEIVER");

        result = playback_write(buffer);

        if (result == -1)
        {
            status = 1;
            break;
        }

        if (result == 1)
            underflow++;

        if (receiver.received % STATS_INTERVAL_FRAMES == 0)
            net_receiver_print_stats(&receiver);
    }

    recording_stop(REC_RX);
    playback_close();
    net_receiver_close(&receiver);

    net_receiver_print_stats(&receiver);
    printf("[RECEIVER] Underflow: %d\n", underflow);

    return status;
}


// Wait for both children; when one ends, stop the other
// Returns 0 if both exited successfully
static int wait_call_children(pid_t a, pid_t b)
{
    int remaining = 2;
    int forwarded = 0;
    int failed = 0;
    int status;
    pid_t pid;

    while (remaining > 0)
    {
        pid = waitpid(-1, &status, 0);

        if (pid == -1)
        {
            if (errno != EINTR)
            {
                perror("Wait error");
                return 1;
            }

            // Parent was signalled directly (e.g. kill <pid>)
            if (!running && !forwarded)
            {
                kill(a, SIGINT);
                kill(b, SIGINT);
                forwarded = 1;
            }

            continue;
        }

        if (pid != a && pid != b)
            continue;

        remaining--;

        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
            failed = 1;

        if (remaining == 1 && !forwarded)
        {
            kill(pid == a ? b : a, SIGINT);
            forwarded = 1;
        }
    }

    return failed;
}


// Network call: sender and receiver child processes
static int run_network_call(const char *peer_ip,
                            int peer_port, int local_port)
{
    pid_t sender_pid;
    pid_t receiver_pid;
    char session_dir[FM_PATH_MAX];
    const char *rec_dir = NULL;
    int failed;

    install_stop_handler();

    printf("[MAIN] Peer: %s:%d, Local port: %d\n",
           peer_ip, peer_port, local_port);

    // Log file and recording session are set up before fork(), so both
    // children inherit the log descriptor, the session path and the
    // call start time (common time line for tx.wav and rx.wav)
    log_open(NULL);
    LOG_INFO("MAIN", "Call to %s:%d (local port %d)",
             peer_ip, peer_port, local_port);

    if (fm_create_session_dir(NULL, session_dir, sizeof(session_dir)) == 0)
    {
        rec_dir = session_dir;
        printf("[MAIN] Recording to %s/\n", rec_dir);
    }
    else
    {
        printf("[MAIN] Cannot create recording directory, "
               "call will not be recorded.\n");
    }

    recording_set_call_start();

    // [call-ui] screen state shared with the children (before fork)
    if (ui_enabled() && (g_ui = ui_shared_create()) != NULL)
        g_ui->recording = (rec_dir != NULL);

    printf("[MAIN] Press Ctrl+C to end the call.\n");

    // Create receiver process
    receiver_pid = fork();

    if (receiver_pid == -1)
    {
        perror("Receiver fork error");
        log_close();
        return 1;
    }

    if (receiver_pid == 0)
    {
        if (g_ui != NULL)                       // [call-ui]
            ui_child_quiet();
        exit(run_receiver(local_port, rec_dir));
    }

    // Create sender process
    sender_pid = fork();

    if (sender_pid == -1)
    {
        perror("Sender fork error");

        kill(receiver_pid, SIGINT);
        waitpid(receiver_pid, NULL, 0);

        log_close();
        return 1;
    }

    if (sender_pid == 0)
    {
        if (g_ui != NULL)                       // [call-ui]
            ui_child_quiet();
        exit(run_sender(peer_ip, peer_port, rec_dir));
    }

    printf("[MAIN] Receiver PID: %d\n", (int)receiver_pid);
    printf("[MAIN] Sender PID: %d\n", (int)sender_pid);

    // [call-ui] screen loop replaces the plain wait when on a terminal
    if (g_ui != NULL)
    {
        failed = ui_run(g_ui, sender_pid, receiver_pid, &running,
                        peer_ip, peer_port, rec_dir);
        ui_print_summary(g_ui, rec_dir);
        ui_shared_destroy(g_ui);
        g_ui = NULL;
    }
    else
    {
        failed = wait_call_children(sender_pid, receiver_pid);
    }

    printf("[MAIN] All processes terminated.\n");

    // Both children have closed tx.wav / rx.wav: build mix.wav + info.txt.
    // Done even after an error so the part that was recorded is kept.
    if (rec_dir != NULL)
    {
        if (recording_finalize(rec_dir, peer_ip) == 0)
            printf("[MAIN] Recording saved: %s/%s\n", rec_dir, REC_MIX_FILE);
        else
            printf("[MAIN] Recording could not be finalized (see %s/)\n",
                   LOG_DIR);
    }

    LOG_INFO("MAIN", "Call ended%s", failed ? " with an error" : "");
    log_close();

    if (failed)
    {
        printf("[MAIN] Call ended with an error.\n");
        return 1;
    }

    printf("[MAIN] Call ended.\n");

    return 0;
}


// Parse a port number argument (1-65535)
static int parse_port(const char *text)
{
    char *end;
    long port;

    errno = 0;
    port = strtol(text, &end, 10);

    if (errno != 0 || *end != '\0' || port < 1 || port > 65535)
        return -1;

    return (int)port;
}


// Print command line usage
static void print_usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s                                   "
            "local loopback test (%d s)\n"
            "  %s <peer_ip> [peer_port] [local_port] "
            "UDP voice call (default port %d)\n",
            prog, TEST_SECONDS, prog, DEFAULT_PORT);
}


// Local loopback test: capture -> pipe -> playback
static int run_loopback_test(void)
{
    int pipefd[2];
    pid_t capture_pid;
    pid_t playback_pid;
    int capture_status;
    int playback_status;

    // Create IPC pipe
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

    // Wait for child processes
    waitpid(capture_pid, &capture_status, 0);
    waitpid(playback_pid, &playback_status, 0);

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

    // Handle broken pipe as a write error
    signal(SIGPIPE, SIG_IGN);

    if (argc > 4)
    {
        print_usage(argv[0]);
        return 1;
    }

    if (argc >= 2)
    {
        struct in_addr addr;

        if (inet_pton(AF_INET, argv[1], &addr) != 1)
        {
            fprintf(stderr, "Invalid peer IP address: %s\n", argv[1]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (argc >= 3 && (peer_port = parse_port(argv[2])) == -1)
    {
        fprintf(stderr, "Invalid peer port: %s\n", argv[2]);
        return 1;
    }

    // Local port defaults to the peer port
    local_port = peer_port;

    if (argc == 4 && (local_port = parse_port(argv[3])) == -1)
    {
        fprintf(stderr, "Invalid local port: %s\n", argv[3]);
        return 1;
    }

    printf("=== UNIX Voice Communication ===\n");
    printf("[MAIN] PID: %d\n", (int)getpid());

    if (argc == 1)
        return run_loopback_test();

    return run_network_call(argv[1], peer_port, local_port);
}
