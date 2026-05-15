#include "2pls/relay.h"
#include "2pls/relay_proto.h"
#include "2pls/log.h"
#include "2pls/transport.h"
#include "2pls/util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define RELAY_BUFFER_CAPACITY (1024u * 1024u)
#define RELAY_DETACH_GRACE_MS 30000u
#define RELAY_HANDSHAKE_TIMEOUT_SEC 10

struct relay_session {
    char session_id[TWOPLS_RELAY_SESSION_ID_LEN + 1u];
    int remote_fd;
    int client_fd;
    unsigned char buffer[RELAY_BUFFER_CAPACITY];
    size_t buffer_len;
    uint64_t detached_since_ms;
    pthread_mutex_t mutex;
    struct relay_session *next;
};

static pthread_mutex_t g_sessions_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct relay_session *g_sessions = NULL;

static int relay_open_remote(const struct sockaddr *addr, socklen_t len) {
    int fd = socket(addr->sa_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    if (connect(fd, addr, len) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static struct relay_session *find_session_locked(const char *session_id) {
    struct relay_session *cursor = g_sessions;
    while (cursor != NULL) {
        if (strncmp(cursor->session_id, session_id, sizeof(cursor->session_id)) == 0) {
            return cursor;
        }
        cursor = cursor->next;
    }
    return NULL;
}

static void remove_session_locked(struct relay_session *session) {
    struct relay_session **cursor = &g_sessions;
    while (*cursor != NULL) {
        if (*cursor == session) {
            *cursor = session->next;
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static int send_reply(int fd, unsigned char status) {
    return twopls_write_all(fd, &status, sizeof(status));
}

static void detach_client_locked(struct relay_session *session) {
    if (session->client_fd >= 0) {
        close(session->client_fd);
        session->client_fd = -1;
    }
    session->detached_since_ms = twopls_now_millis();
}

static int append_buffer_locked(struct relay_session *session, const void *data, size_t len) {
    if (len > sizeof(session->buffer) - session->buffer_len) {
        errno = ENOBUFS;
        return -1;
    }
    memcpy(session->buffer + session->buffer_len, data, len);
    session->buffer_len += len;
    return 0;
}

static int flush_buffer_locked(struct relay_session *session) {
    while (session->client_fd >= 0 && session->buffer_len > 0) {
        ssize_t rc = write(session->client_fd, session->buffer, session->buffer_len);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            detach_client_locked(session);
            return -1;
        }
        if (rc == 0) {
            detach_client_locked(session);
            return -1;
        }
        memmove(session->buffer, session->buffer + rc, session->buffer_len - (size_t) rc);
        session->buffer_len -= (size_t) rc;
    }
    return 0;
}

static void *relay_session_thread(void *arg) {
    struct relay_session *session = arg;
    char buffer[16384];

    for (;;) {
        struct pollfd fds[2];
        nfds_t nfds = 1;
        int client_fd = -1;

        pthread_mutex_lock(&session->mutex);
        (void) flush_buffer_locked(session);
        client_fd = session->client_fd;
        fds[0].fd = session->remote_fd;
        fds[0].events = POLLIN;
        if (client_fd >= 0) {
            fds[1].fd = client_fd;
            fds[1].events = POLLIN;
            nfds = 2;
        }
        pthread_mutex_unlock(&session->mutex);

        if (poll(fds, nfds, 500) < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }

        pthread_mutex_lock(&session->mutex);
        if (session->client_fd < 0 &&
            session->detached_since_ms != 0 &&
            twopls_now_millis() - session->detached_since_ms > RELAY_DETACH_GRACE_MS) {
            pthread_mutex_unlock(&session->mutex);
            break;
        }
        pthread_mutex_unlock(&session->mutex);

        if ((fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            break;
        }
        if ((fds[0].revents & POLLIN) != 0) {
            ssize_t nread = read(session->remote_fd, buffer, sizeof(buffer));
            if (nread <= 0) {
                break;
            }

            pthread_mutex_lock(&session->mutex);
            if (session->client_fd >= 0) {
                ssize_t wrc = write(session->client_fd, buffer, (size_t) nread);
                if (wrc < 0 || wrc != nread) {
                    size_t written = wrc > 0 ? (size_t) wrc : 0u;
                    if (written < (size_t) nread) {
                        if (append_buffer_locked(session, buffer + written, (size_t) nread - written) != 0) {
                            twopls_log(TWOPLS_LOG_ERROR,
                                       "relay buffer overflow for session %s while detaching client",
                                       session->session_id);
                            pthread_mutex_unlock(&session->mutex);
                            break;
                        }
                    }
                    detach_client_locked(session);
                }
            } else if (append_buffer_locked(session, buffer, (size_t) nread) != 0) {
                twopls_log(TWOPLS_LOG_ERROR,
                           "relay buffer overflow for session %s while client is detached",
                           session->session_id);
                pthread_mutex_unlock(&session->mutex);
                break;
            }
            pthread_mutex_unlock(&session->mutex);
        }

        if (nfds == 2 && (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            pthread_mutex_lock(&session->mutex);
            detach_client_locked(session);
            pthread_mutex_unlock(&session->mutex);
        } else if (nfds == 2 && (fds[1].revents & POLLIN) != 0) {
            ssize_t nread = read(client_fd, buffer, sizeof(buffer));
            if (nread <= 0) {
                pthread_mutex_lock(&session->mutex);
                detach_client_locked(session);
                pthread_mutex_unlock(&session->mutex);
            } else if (twopls_write_all(session->remote_fd, buffer, (size_t) nread) != 0) {
                break;
            }
        }
    }

    pthread_mutex_lock(&g_sessions_mutex);
    remove_session_locked(session);
    pthread_mutex_unlock(&g_sessions_mutex);

    pthread_mutex_lock(&session->mutex);
    if (session->client_fd >= 0) {
        close(session->client_fd);
    }
    pthread_mutex_unlock(&session->mutex);
    close(session->remote_fd);
    pthread_mutex_destroy(&session->mutex);
    free(session);
    return NULL;
}

static int read_header(int client_fd, struct twopls_relay_header *header, struct sockaddr_storage *remote_addr, socklen_t *remote_len) {
    memset(header, 0, sizeof(*header));
    if (twopls_read_all(client_fd, header, sizeof(*header)) != 0) {
        return -1;
    }
    if (memcmp(header->magic, "2PLSRLY", 7) != 0 || header->version != TWOPLS_RELAY_PROTOCOL_VERSION) {
        errno = EPROTO;
        return -1;
    }

    *remote_len = ntohs(header->addr_len_be);
    if (*remote_len == 0 || *remote_len > sizeof(*remote_addr)) {
        errno = EINVAL;
        return -1;
    }
    if (twopls_read_all(client_fd, remote_addr, *remote_len) != 0) {
        return -1;
    }
    return 0;
}

static int handle_open(int client_fd, const struct twopls_relay_header *header, const struct sockaddr_storage *remote_addr, socklen_t remote_len) {
    struct relay_session *session = NULL;
    pthread_t thread;
    int remote_fd = -1;

    pthread_mutex_lock(&g_sessions_mutex);
    if (find_session_locked(header->session_id) != NULL) {
        pthread_mutex_unlock(&g_sessions_mutex);
        errno = EEXIST;
        return -1;
    }
    pthread_mutex_unlock(&g_sessions_mutex);

    remote_fd = relay_open_remote((const struct sockaddr *) remote_addr, remote_len);
    if (remote_fd < 0) {
        return -1;
    }

    session = calloc(1, sizeof(*session));
    if (session == NULL) {
        close(remote_fd);
        return -1;
    }
    snprintf(session->session_id, sizeof(session->session_id), "%.*s", TWOPLS_RELAY_SESSION_ID_LEN, header->session_id);
    session->remote_fd = remote_fd;
    session->client_fd = client_fd;
    pthread_mutex_init(&session->mutex, NULL);

    if (send_reply(client_fd, 0) != 0) {
        close(remote_fd);
        pthread_mutex_destroy(&session->mutex);
        free(session);
        return -1;
    }

    pthread_mutex_lock(&g_sessions_mutex);
    session->next = g_sessions;
    g_sessions = session;
    pthread_mutex_unlock(&g_sessions_mutex);

    if (pthread_create(&thread, NULL, relay_session_thread, session) != 0) {
        pthread_mutex_lock(&g_sessions_mutex);
        remove_session_locked(session);
        pthread_mutex_unlock(&g_sessions_mutex);
        close(remote_fd);
        pthread_mutex_destroy(&session->mutex);
        free(session);
        return -1;
    }
    pthread_detach(thread);
    twopls_log(TWOPLS_LOG_INFO, "relay opened session %s", session->session_id);
    return 0;
}

static int handle_resume(int client_fd, const struct twopls_relay_header *header) {
    struct relay_session *session;

    pthread_mutex_lock(&g_sessions_mutex);
    session = find_session_locked(header->session_id);
    if (session == NULL) {
        pthread_mutex_unlock(&g_sessions_mutex);
        errno = ENOENT;
        return -1;
    }

    pthread_mutex_lock(&session->mutex);
    pthread_mutex_unlock(&g_sessions_mutex);
    if (session->client_fd >= 0) {
        pthread_mutex_unlock(&session->mutex);
        errno = EBUSY;
        return -1;
    }
    if (send_reply(client_fd, 0) != 0) {
        pthread_mutex_unlock(&session->mutex);
        return -1;
    }
    session->client_fd = client_fd;
    session->detached_since_ms = 0;
    (void) flush_buffer_locked(session);
    pthread_mutex_unlock(&session->mutex);
    twopls_log(TWOPLS_LOG_INFO, "relay resumed session %s", session->session_id);
    return 0;
}

int twopls_relay_serve(const char *host, uint16_t port) {
    int listen_fd = twopls_transport_listen(host, port, 64);
    if (listen_fd < 0) {
        return -1;
    }

    twopls_log(TWOPLS_LOG_INFO, "relay listening on %s:%u", host, (unsigned) port);

    for (;;) {
        int client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        struct twopls_relay_header header;
        struct sockaddr_storage remote_addr;
        socklen_t remote_len = 0;
        struct timeval timeout = { .tv_sec = RELAY_HANDSHAKE_TIMEOUT_SEC, .tv_usec = 0 };

        if (client_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(listen_fd);
            return -1;
        }

        (void) setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        (void) setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        if (read_header(client_fd, &header, &remote_addr, &remote_len) != 0) {
            (void) send_reply(client_fd, 1);
            close(client_fd);
            continue;
        }

        timeout.tv_sec = 0;
        (void) setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        (void) setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

        if (header.mode == TWOPLS_RELAY_MODE_OPEN) {
            if (handle_open(client_fd, &header, &remote_addr, remote_len) == 0) {
                continue;
            }
            close(client_fd);
            continue;
        }
        if (header.mode == TWOPLS_RELAY_MODE_RESUME) {
            if (handle_resume(client_fd, &header) == 0) {
                continue;
            }
            close(client_fd);
            continue;
        }

        (void) send_reply(client_fd, 1);
        close(client_fd);
    }
}
