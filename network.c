#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <arpa/inet.h>

#include "config.h"
#include "network.h"


// Put a 32-bit value into a buffer in network byte order
static void put_u32(uint8_t *dst, uint32_t value)
{
    value = htonl(value);
    memcpy(dst, &value, sizeof(value));
}


// Read a 32-bit network byte order value from a buffer
static uint32_t get_u32(const uint8_t *src)
{
    uint32_t value;

    memcpy(&value, src, sizeof(value));

    return ntohl(value);
}


// Open a UDP socket that sends to peer_ip:peer_port
int net_sender_open(net_sender_t *sender,
                    const char *peer_ip, int peer_port)
{
    memset(sender, 0, sizeof(*sender));

    sender->sockfd = socket(AF_INET, SOCK_DGRAM, 0);

    if (sender->sockfd == -1)
    {
        perror("Sender socket error");
        return -1;
    }

    sender->peer.sin_family = AF_INET;
    sender->peer.sin_port = htons((uint16_t)peer_port);

    if (inet_pton(AF_INET, peer_ip, &sender->peer.sin_addr) != 1)
    {
        fprintf(stderr, "Invalid peer IP address: %s\n", peer_ip);
        close(sender->sockfd);
        sender->sockfd = -1;
        return -1;
    }

    return 0;
}


// Send one audio frame with its sequence number
// Returns 0 on success or a transient error, -1 on a fatal error
int net_send_frame(net_sender_t *sender, const int16_t *frame)
{
    uint8_t packet[NET_PACKET_BYTES];
    ssize_t result;

    put_u32(packet, NET_MAGIC);
    put_u32(packet + 4, sender->next_seq);

    // Samples go out big-endian so byte order never depends on the host
    for (int i = 0; i < FRAME_SIZE; i++)
    {
        uint16_t sample = htons((uint16_t)frame[i]);
        memcpy(packet + NET_HEADER_BYTES + i * 2, &sample, 2);
    }

    // The sequence number advances even if sending fails,
    // so the receiver sees the gap as packet loss
    sender->next_seq++;

    result = sendto(sender->sockfd, packet, sizeof(packet), 0,
                    (struct sockaddr *)&sender->peer,
                    sizeof(sender->peer));

    if (result == (ssize_t)sizeof(packet))
    {
        sender->sent++;
        return 0;
    }

    sender->send_errors++;

    // Peer not reachable yet, or local buffer full: keep the call alive
    if (result == -1 &&
        (errno == EINTR || errno == ENOBUFS || errno == EAGAIN ||
         errno == EHOSTUNREACH || errno == ENETUNREACH ||
         errno == EHOSTDOWN || errno == ECONNREFUSED))
    {
        if (sender->send_errors == 1)
            perror("Send warning");

        return 0;
    }

    perror("Send error");
    return -1;
}


// Close the sender socket
void net_sender_close(net_sender_t *sender)
{
    if (sender->sockfd != -1)
    {
        close(sender->sockfd);
        sender->sockfd = -1;
    }
}


// Open a UDP socket that receives on local_port
int net_receiver_open(net_receiver_t *receiver, int local_port)
{
    struct sockaddr_in addr;
    struct timeval timeout;
    int reuse = 1;

    memset(receiver, 0, sizeof(*receiver));

    receiver->sockfd = socket(AF_INET, SOCK_DGRAM, 0);

    if (receiver->sockfd == -1)
    {
        perror("Receiver socket error");
        return -1;
    }

    // Allow an immediate restart on the same port
    setsockopt(receiver->sockfd, SOL_SOCKET, SO_REUSEADDR,
               &reuse, sizeof(reuse));

    // Wake up periodically so the receiver can notice shutdown
    timeout.tv_sec = 0;
    timeout.tv_usec = NET_RECV_TIMEOUT_MS * 1000;

    if (setsockopt(receiver->sockfd, SOL_SOCKET, SO_RCVTIMEO,
                   &timeout, sizeof(timeout)) == -1)
    {
        perror("Receiver timeout error");
        close(receiver->sockfd);
        receiver->sockfd = -1;
        return -1;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)local_port);

    if (bind(receiver->sockfd, (struct sockaddr *)&addr,
             sizeof(addr)) == -1)
    {
        perror("Receiver bind error");
        close(receiver->sockfd);
        receiver->sockfd = -1;
        return -1;
    }

    return 0;
}


// Receive one audio frame and update loss statistics
// Returns NET_OK, NET_TIMEOUT, NET_SKIP (late or invalid packet)
// or NET_ERROR
int net_recv_frame(net_receiver_t *receiver, int16_t *frame)
{
    // One extra byte detects oversized datagrams
    uint8_t packet[NET_PACKET_BYTES + 1];
    ssize_t result;
    uint32_t seq;
    int32_t diff;

    result = recvfrom(receiver->sockfd, packet, sizeof(packet), 0,
                      NULL, NULL);

    if (result == -1)
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
            return NET_TIMEOUT;

        perror("Receive error");
        return NET_ERROR;
    }

    if (result != NET_PACKET_BYTES ||
        get_u32(packet) != NET_MAGIC)
    {
        receiver->invalid++;
        return NET_SKIP;
    }

    seq = get_u32(packet + 4);

    if (!receiver->started)
    {
        receiver->started = 1;
        receiver->expected_seq = seq;
    }

    // Signed difference handles sequence wrap-around
    diff = (int32_t)(seq - receiver->expected_seq);

    if (diff < -NET_RESYNC_FRAMES)
    {
        // Peer restarted and its sequence started over
        printf("[RECEIVER] Sequence reset (%u -> %u), resyncing\n",
               receiver->expected_seq, seq);
        diff = 0;
    }
    else if (diff < 0)
    {
        // Arrived after a newer frame was already played
        receiver->late++;
        return NET_SKIP;
    }

    if (diff > 0)
        receiver->lost += (uint32_t)diff;

    receiver->expected_seq = seq + 1;
    receiver->last_seq = seq;
    receiver->received++;

    for (int i = 0; i < FRAME_SIZE; i++)
    {
        uint16_t sample;
        memcpy(&sample, packet + NET_HEADER_BYTES + i * 2, 2);
        frame[i] = (int16_t)ntohs(sample);
    }

    return NET_OK;
}


// Print frame number and packet loss statistics
void net_receiver_print_stats(const net_receiver_t *receiver)
{
    uint32_t total = receiver->received + receiver->lost;
    double loss_rate = 0.0;

    if (total > 0)
        loss_rate = 100.0 * receiver->lost / total;

    printf("[RECEIVER] Last frame: %u, Received: %u, Lost: %u "
           "(%.2f%%), Late: %u, Invalid: %u\n",
           receiver->last_seq, receiver->received, receiver->lost,
           loss_rate, receiver->late, receiver->invalid);
}


// Close the receiver socket
void net_receiver_close(net_receiver_t *receiver)
{
    if (receiver->sockfd != -1)
    {
        close(receiver->sockfd);
        receiver->sockfd = -1;
    }
}
