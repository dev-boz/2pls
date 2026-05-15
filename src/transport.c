#include "2pls/transport.h"
#include "2pls/util.h"

#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int open_socket(const char *host, uint16_t port, bool passive, int backlog) {
    char port_text[16];
    struct addrinfo hints = {0};
    struct addrinfo *addresses = NULL;
    struct addrinfo *cursor;
    int fd = -1;
    int rc;

    snprintf(port_text, sizeof(port_text), "%u", (unsigned) port);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = passive ? AI_PASSIVE : 0;

    rc = getaddrinfo(host, port_text, &hints, &addresses);
    if (rc != 0) {
        errno = EINVAL;
        return -1;
    }

    for (cursor = addresses; cursor != NULL; cursor = cursor->ai_next) {
        int one = 1;
        fd = socket(cursor->ai_family, cursor->ai_socktype | SOCK_CLOEXEC, cursor->ai_protocol);
        if (fd < 0) {
            continue;
        }
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        if (passive) {
            if (bind(fd, cursor->ai_addr, cursor->ai_addrlen) == 0 && listen(fd, backlog) == 0) {
                break;
            }
        } else if (connect(fd, cursor->ai_addr, cursor->ai_addrlen) == 0) {
            break;
        }

        close(fd);
        fd = -1;
    }

    freeaddrinfo(addresses);
    return fd;
}

int twopls_transport_listen(const char *host, uint16_t port, int backlog) {
    return open_socket(host, port, true, backlog);
}

int twopls_transport_connect(const char *host, uint16_t port) {
    return open_socket(host, port, false, 0);
}

int twopls_transport_send_frame(int fd, uint8_t type, const void *payload, uint32_t len) {
    uint32_t frame_len_be;

    if (len > UINT32_MAX - 1u) {
        errno = EMSGSIZE;
        return -1;
    }

    frame_len_be = htonl(len + 1u);

    if (twopls_write_all(fd, &frame_len_be, sizeof(frame_len_be)) != 0) {
        return -1;
    }
    if (twopls_write_all(fd, &type, sizeof(type)) != 0) {
        return -1;
    }
    if (len != 0 && payload != NULL && twopls_write_all(fd, payload, len) != 0) {
        return -1;
    }

    return 0;
}

int twopls_transport_recv_frame(int fd, uint8_t *type_out, void **payload_out, uint32_t *len_out) {
    uint32_t frame_len_be;
    uint32_t frame_len;
    uint8_t type;
    void *payload = NULL;

    if (twopls_read_all(fd, &frame_len_be, sizeof(frame_len_be)) != 0) {
        return -1;
    }

    frame_len = ntohl(frame_len_be);
    if (frame_len == 0 || frame_len - 1u > TWOPLS_MAX_FRAME_PAYLOAD) {
        errno = EMSGSIZE;
        return -1;
    }

    if (twopls_read_all(fd, &type, sizeof(type)) != 0) {
        return -1;
    }

    if (frame_len > 1) {
        payload = malloc(frame_len - 1u);
        if (payload == NULL) {
            return -1;
        }
        if (twopls_read_all(fd, payload, frame_len - 1u) != 0) {
            free(payload);
            return -1;
        }
    }

    *type_out = type;
    *payload_out = payload;
    *len_out = frame_len - 1u;
    return 0;
}
