#ifndef TWOPLS_TRANSPORT_H
#define TWOPLS_TRANSPORT_H

#include "2pls/common.h"

#include <stdint.h>

#define TWOPLS_MAX_FRAME_PAYLOAD (4u * 1024u * 1024u)

enum twopls_frame_type {
    TWOPLS_FRAME_HELLO = 1,
    TWOPLS_FRAME_SNAPSHOT_BEGIN = 2,
    TWOPLS_FRAME_SNAPSHOT_CHUNK = 3,
    TWOPLS_FRAME_SNAPSHOT_END = 4,
    TWOPLS_FRAME_ACK = 5,
    TWOPLS_FRAME_NACK = 6,
    TWOPLS_FRAME_HEARTBEAT = 7,
};

int twopls_transport_listen(const char *host, uint16_t port, int backlog);
int twopls_transport_connect(const char *host, uint16_t port);
int twopls_transport_send_frame(int fd, uint8_t type, const void *payload, uint32_t len);
int twopls_transport_recv_frame(int fd, uint8_t *type_out, void **payload_out, uint32_t *len_out);

#endif
