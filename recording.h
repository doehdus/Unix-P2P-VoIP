/*
 * recording.h - call recording (TX / RX / mixed)
 *
 * Author : Kim Junyeop (recording / file management)
 *
 * Saves my voice (TX) and the peer's voice (RX) as separate WAV files,
 * then mixes them into one file after the call. See the usage notes below.
 */

#ifndef RECORDING_H
#define RECORDING_H

#include <stdint.h>
#include <stddef.h>
#include "config.h"

// Call recording
//
// One session directory holds one call:
//   tx.wav   my voice (what was sent)
//   rx.wav   the peer's voice (what was received)
//   mix.wav  tx + rx mixed into one file
//   info.txt call summary
//
// The sender and receiver run in different processes, so each process
// records its own stream, and the parent mixes the two files after the call:
//
//   parent:   fm_create_session_dir(NULL, dir, sizeof(dir));
//             recording_set_call_start();     (common time line, see below)
//   sender:   recording_start(REC_TX, dir); ... recording_write(REC_TX, frame);
//             ... recording_stop(REC_TX);
//   receiver: recording_start(REC_RX, dir); ... recording_write(REC_RX, frame);
//             ... recording_stop(REC_RX);
//   parent:   (after waitpid) recording_finalize(dir, peer_ip);

#define REC_TX_FILE   "tx.wav"
#define REC_RX_FILE   "rx.wav"
#define REC_MIX_FILE  "mix.wav"
#define REC_INFO_FILE "info.txt"

typedef enum
{
    REC_TX = 0,     // sent audio (microphone)
    REC_RX = 1      // received audio (network)
} rec_stream_t;

// Time alignment
//
// tx.wav and rx.wav must share one time line, or mix.wav puts the peer's
// voice at the wrong moment. Problems without alignment:
//   - rx starts only when the peer's first packet arrives (peer started late)
//   - while no packets arrive (peer paused, network gap) nothing is written
// recording_set_call_start() stores the call start time in the parent.
// Children inherit it through fork(). Before each frame, recording_write()
// compares "frames written" with "time elapsed since call start" and fills
// the gap with silence when it is larger than REC_SYNC_SLACK_FRAMES.
// If it is never called, no time-based padding is done.
#define REC_SYNC_SLACK_FRAMES 10        // ~0.32 s tolerated network jitter

// WAV header is refreshed every this many frames (~1 s) so the file stays
// playable even if the process is killed without recording_stop()
#define REC_HEADER_SYNC_FRAMES (SAMPLE_RATE / FRAME_SIZE)

void recording_set_call_start(void);

// Open tx.wav or rx.wav in session_dir
int recording_start(rec_stream_t stream, const char *session_dir);

// Append one frame (FRAME_SIZE samples); does nothing if not started
int recording_write(rec_stream_t stream, const int16_t *frame);

// Append silent frames, e.g. for lost packets so rx stays in time with tx
int recording_write_silence(rec_stream_t stream, uint32_t frames);

// Frames written to the stream so far
uint32_t recording_frames(rec_stream_t stream);

// Finish the WAV header and close the file
int recording_stop(rec_stream_t stream);

// Mix two WAV files sample by sample (with clipping) into out_path.
// The shorter file is padded with silence. A missing input counts as silence.
int recording_mix(const char *tx_path, const char *rx_path,
                  const char *out_path);

// After the call: create mix.wav and info.txt in session_dir.
// peer may be NULL (e.g. "loopback").
int recording_finalize(const char *session_dir, const char *peer);

#endif
