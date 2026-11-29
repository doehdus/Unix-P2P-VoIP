#ifndef NETWORK_H
#define NETWORK_H

#include <stdint.h>
#include <netinet/in.h>

#include "config.h"

// Packet layout (all fields in network byte order)
//   [0..3]  magic  "VCHT"
//   [4..7]  sequence number (frame number)
//   [8.. ]  PCM payload, FRAME_SIZE int16 samples
#define NET_MAGIC 0x56434854u
#define NET_HEADER_BYTES 8
#define NET_PACKET_BYTES (NET_HEADER_BYTES + FRAME_BYTES)

// recvfrom timeout, so the receiver can check for shutdown
#define NET_RECV_TIMEOUT_MS 200

// A sequence jump further back than this is treated as a peer restart
#define NET_RESYNC_FRAMES 100

// net_recv_frame() results
#define NET_ERROR -1
#define NET_OK 0
#define NET_TIMEOUT 1
#define NET_SKIP 2

// Sender state
typedef struct
{
    int sockfd;
    struct sockaddr_in peer;
    uint32_t next_seq;
    uint32_t sent;
    uint32_t send_errors;
} net_sender_t;

// Receiver state and packet loss statistics
typedef struct
{
    int sockfd;
    int started;
    uint32_t expected_seq;
    uint32_t last_seq;
    uint32_t received;
    uint32_t lost;
    uint32_t late;
    uint32_t invalid;
} net_receiver_t;

// Network function declarations
int net_sender_open(net_sender_t *sender,
                    const char *peer_ip, int peer_port);
int net_send_frame(net_sender_t *sender, const int16_t *frame);
void net_sender_close(net_sender_t *sender);

int net_receiver_open(net_receiver_t *receiver, int local_port);
int net_recv_frame(net_receiver_t *receiver, int16_t *frame);
void net_receiver_print_stats(const net_receiver_t *receiver);
void net_receiver_close(net_receiver_t *receiver);

#endif
