#ifndef UI_H
#define UI_H

#include <stdint.h>
#include <signal.h>
#include <sys/types.h>

// In-call terminal screen (experimental, feature/call-ui)
//
// The parent creates System V shared memory before fork()
//using shmget() and shmat().
// The sender and receiver children write their audio level and packet
// counters into it, the parent reads it ~10 times a second to redraw the
// screen, and the parent writes the mute flag that the sender reads.
// Every field is a single int written by one process only, so no lock is
// needed: a reader may see a value one frame old, which is fine for display.

// Shared between the parent (screen) and the two call children
typedef struct
{
    // Written by the parent (key 'm'), read by the sender
    volatile int muted;

    // Written by the sender
    volatile int tx_level;      // mic level, 0..UI_LEVEL_MAX
    volatile uint32_t sent;     // frames sent

    // Written by the receiver
    volatile int rx_level;      // peer level, 0..UI_LEVEL_MAX
    volatile uint32_t received; // frames received
    volatile uint32_t lost;     // frames lost (sequence gaps)
    volatile uint32_t late;     // late packets dropped

    // Written by the parent
    volatile int recording;     // 1 while the call is being recorded
} ui_shared_t;

// Level scale: -60 dBFS .. 0 dBFS mapped to 0 .. UI_LEVEL_MAX
#define UI_LEVEL_MAX 600

// Use the screen only when both stdin and stdout are a terminal
int ui_enabled(void);

// Create / free the shared state (call before fork / after the children exit)
ui_shared_t *ui_shared_create(void);
void ui_shared_destroy(ui_shared_t *ui);

// RMS level of one frame (0..UI_LEVEL_MAX on a dB scale)
int ui_frame_level(const int16_t *frame, int samples);

// In a child: send printf() output to /dev/null so it does not break
// the screen (errors on stderr still show)
void ui_child_quiet(void);

// Parent: draw the screen and handle keys (m = mute, q = quit) until all
// call children have exited. Replaces waitpid() for the call: when one
// child ends or the user quits, the others get SIGTERM (SIGKILL after 5 s).
// *running is cleared by the SIGINT handler. Returns 0 if every child
// exited successfully.
int ui_run(ui_shared_t *ui, pid_t children[], int count,
           volatile sig_atomic_t *running,
           const char *peer_ip, int peer_port, const char *rec_dir);

// Print the end-of-call summary (normal screen, after ui_run)
void ui_print_summary(const ui_shared_t *ui, const char *rec_dir);

#endif
