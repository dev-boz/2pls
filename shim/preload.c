#include "2pls/relay_proto.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/random.h>
#include <unistd.h>

struct fd_mapping {
    int fd;
    socklen_t addr_len;
    struct sockaddr_storage addr;
    char session_id[TWOPLS_RELAY_SESSION_ID_LEN + 1u];
    struct fd_mapping *next;
};

static int (*real_connect_fn)(int, const struct sockaddr *, socklen_t);
static int (*real_getpeername_fn)(int, struct sockaddr *, socklen_t *);
static int (*real_close_fn)(int);
static int (*real_dup_fn)(int);
static int (*real_dup2_fn)(int, int);
static int (*real_dup3_fn)(int, int, int);
static int (*real_fcntl_fn)(int, int, ...);

static pthread_mutex_t mapping_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct fd_mapping *mapping_head;
static __thread int in_hook = 0;

static int write_all_local(int out_fd, const void *buf, size_t len);
static int read_all_local(int in_fd, void *buf, size_t len);

static void resolve_symbols(void) {
    if (real_connect_fn != NULL) {
        return;
    }
    real_connect_fn = dlsym(RTLD_NEXT, "connect");
    real_getpeername_fn = dlsym(RTLD_NEXT, "getpeername");
    real_close_fn = dlsym(RTLD_NEXT, "close");
    real_dup_fn = dlsym(RTLD_NEXT, "dup");
    real_dup2_fn = dlsym(RTLD_NEXT, "dup2");
    real_dup3_fn = dlsym(RTLD_NEXT, "dup3");
    real_fcntl_fn = dlsym(RTLD_NEXT, "fcntl");
}

static bool is_loopback_addr(const struct sockaddr *addr) {
    if (addr->sa_family == AF_INET) {
        const struct sockaddr_in *in = (const struct sockaddr_in *) addr;
        return (ntohl(in->sin_addr.s_addr) >> 24) == 127;
    }
    if (addr->sa_family == AF_INET6) {
        const struct sockaddr_in6 *in6 = (const struct sockaddr_in6 *) addr;
        return IN6_IS_ADDR_LOOPBACK(&in6->sin6_addr);
    }
    return false;
}

static struct fd_mapping *find_mapping(int fd) {
    struct fd_mapping *cursor = mapping_head;
    while (cursor != NULL) {
        if (cursor->fd == fd) {
            return cursor;
        }
        cursor = cursor->next;
    }
    return NULL;
}

static void copy_mapping_locked(int from_fd, int to_fd) {
    struct fd_mapping *current = find_mapping(from_fd);
    struct fd_mapping *copy;

    if (current == NULL) {
        return;
    }

    copy = calloc(1, sizeof(*copy));
    if (copy == NULL) {
        return;
    }

    *copy = *current;
    copy->fd = to_fd;
    copy->next = mapping_head;
    mapping_head = copy;
}

static void remove_mapping_locked(int fd) {
    struct fd_mapping **cursor = &mapping_head;
    while (*cursor != NULL) {
        if ((*cursor)->fd == fd) {
            struct fd_mapping *victim = *cursor;
            *cursor = victim->next;
            free(victim);
            return;
        }
        cursor = &(*cursor)->next;
    }
}

static void store_mapping_file(int fd, const char *session_id, const struct sockaddr *addr, socklen_t addr_len) {
    const char *path = getenv("TWOPLS_RELAY_MAP_FILE");
    int map_fd;
    char host[NI_MAXHOST];
    char service[NI_MAXSERV];
    char line[2048];

    if (path == NULL || path[0] == '\0') {
        return;
    }

    if (getnameinfo(addr, addr_len, host, sizeof(host), service, sizeof(service),
                    NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
        return;
    }

    map_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (map_fd < 0) {
        return;
    }

    if (snprintf(line, sizeof(line), "%d\t%s\t%s\t%s\n", fd, session_id, host, service) > 0) {
        ssize_t ignored = write(map_fd, line, strlen(line));
        (void) ignored;
    }
    close(map_fd);
}

static int generate_session_id(char *session_id, size_t session_id_size) {
    unsigned char raw[16];
    static const char hex[] = "0123456789abcdef";

    if (session_id_size < (sizeof(raw) * 2u) + 1u) {
        errno = EINVAL;
        return -1;
    }
    if (getrandom(raw, sizeof(raw), 0) != (ssize_t) sizeof(raw)) {
        return -1;
    }
    for (size_t i = 0; i < sizeof(raw); ++i) {
        session_id[i * 2u] = hex[(raw[i] >> 4) & 0x0f];
        session_id[(i * 2u) + 1u] = hex[raw[i] & 0x0f];
    }
    session_id[sizeof(raw) * 2u] = '\0';
    return 0;
}

static int connect_to_relay(int fd, const struct sockaddr *addr, socklen_t addr_len, const char *session_id, uint8_t mode) {
    const char *relay_host = getenv("TWOPLS_RELAY_HOST");
    const char *relay_port = getenv("TWOPLS_RELAY_PORT");
    struct addrinfo hints = {0};
    struct addrinfo *addresses = NULL;
    struct addrinfo *cursor;
    struct twopls_relay_header header = {0};
    unsigned char reply = 1;
    int flags = -1;
    bool restore_nonblock = false;
    int rc;

    if (relay_host == NULL || relay_port == NULL) {
        errno = ENOENT;
        return -1;
    }

    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    rc = getaddrinfo(relay_host, relay_port, &hints, &addresses);
    if (rc != 0) {
        errno = EINVAL;
        return -1;
    }

    flags = real_fcntl_fn(fd, F_GETFL);
    if (flags >= 0 && (flags & O_NONBLOCK) != 0) {
        if (real_fcntl_fn(fd, F_SETFL, flags & ~O_NONBLOCK) != 0) {
            freeaddrinfo(addresses);
            return -1;
        }
        restore_nonblock = true;
    }

    for (cursor = addresses; cursor != NULL; cursor = cursor->ai_next) {
        if (real_connect_fn(fd, cursor->ai_addr, cursor->ai_addrlen) == 0) {
            break;
        }
    }

    freeaddrinfo(addresses);
    if (cursor == NULL) {
        if (restore_nonblock) {
            real_fcntl_fn(fd, F_SETFL, flags);
        }
        return -1;
    }

    memcpy(header.magic, "2PLSRLY", 7);
    header.version = TWOPLS_RELAY_PROTOCOL_VERSION;
    header.mode = mode;
    header.family_be = htons((uint16_t) addr->sa_family);
    header.addr_len_be = htons((uint16_t) addr_len);
    memcpy(header.session_id, session_id, TWOPLS_RELAY_SESSION_ID_LEN);

    if (write_all_local(fd, &header, sizeof(header)) != 0 ||
        write_all_local(fd, addr, addr_len) != 0 ||
        read_all_local(fd, &reply, sizeof(reply)) != 0 ||
        reply != 0) {
        int saved_errno = errno;
        if (restore_nonblock) {
            real_fcntl_fn(fd, F_SETFL, flags);
        }
        errno = saved_errno;
        return -1;
    }

    pthread_mutex_lock(&mapping_mutex);
    remove_mapping_locked(fd);
    {
        struct fd_mapping *mapping = calloc(1, sizeof(*mapping));
        if (mapping != NULL) {
            mapping->fd = fd;
            mapping->addr_len = addr_len;
            memcpy(&mapping->addr, addr, addr_len);
            snprintf(mapping->session_id, sizeof(mapping->session_id), "%s", session_id);
            mapping->next = mapping_head;
            mapping_head = mapping;
        }
    }
    pthread_mutex_unlock(&mapping_mutex);
    store_mapping_file(fd, session_id, addr, addr_len);
    if (restore_nonblock) {
        real_fcntl_fn(fd, F_SETFL, flags);
    }
    return 0;
}

static int write_all_local(int out_fd, const void *buf, size_t len) {
    const char *cursor = buf;
    size_t remaining = len;

    while (remaining > 0) {
        ssize_t rc = write(out_fd, cursor, remaining);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        cursor += rc;
        remaining -= (size_t) rc;
    }

    return 0;
}

static int read_all_local(int in_fd, void *buf, size_t len) {
    char *cursor = buf;
    size_t remaining = len;

    while (remaining > 0) {
        ssize_t rc = read(in_fd, cursor, remaining);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (rc == 0) {
            errno = EPIPE;
            return -1;
        }
        cursor += rc;
        remaining -= (size_t) rc;
    }

    return 0;
}

int connect(int fd, const struct sockaddr *addr, socklen_t addr_len) {
    char session_id[TWOPLS_RELAY_SESSION_ID_LEN + 1u];

    resolve_symbols();
    if (in_hook || addr == NULL || (addr->sa_family != AF_INET && addr->sa_family != AF_INET6) || is_loopback_addr(addr)) {
        return real_connect_fn(fd, addr, addr_len);
    }
    if (generate_session_id(session_id, sizeof(session_id)) != 0) {
        return -1;
    }

    in_hook = 1;
    {
        int rc = connect_to_relay(fd, addr, addr_len, session_id, TWOPLS_RELAY_MODE_OPEN);
        in_hook = 0;
        return rc;
    }
}

int getpeername(int fd, struct sockaddr *addr, socklen_t *addr_len) {
    struct fd_mapping *mapping;

    resolve_symbols();
    if (addr == NULL || addr_len == NULL) {
        return real_getpeername_fn(fd, addr, addr_len);
    }
    pthread_mutex_lock(&mapping_mutex);
    mapping = find_mapping(fd);
    if (mapping != NULL) {
        socklen_t actual = mapping->addr_len;
        socklen_t copy_len = *addr_len < actual ? *addr_len : actual;
        memcpy(addr, &mapping->addr, copy_len);
        *addr_len = actual;
        pthread_mutex_unlock(&mapping_mutex);
        return 0;
    }
    pthread_mutex_unlock(&mapping_mutex);
    return real_getpeername_fn(fd, addr, addr_len);
}

int close(int fd) {
    int rc;
    resolve_symbols();
    pthread_mutex_lock(&mapping_mutex);
    remove_mapping_locked(fd);
    pthread_mutex_unlock(&mapping_mutex);
    rc = real_close_fn(fd);
    return rc;
}

int dup(int oldfd) {
    int newfd;
    resolve_symbols();
    newfd = real_dup_fn(oldfd);
    if (newfd >= 0) {
        pthread_mutex_lock(&mapping_mutex);
        copy_mapping_locked(oldfd, newfd);
        pthread_mutex_unlock(&mapping_mutex);
    }
    return newfd;
}

int dup2(int oldfd, int newfd) {
    int rc;
    resolve_symbols();
    if (oldfd == newfd) {
        return real_dup2_fn(oldfd, newfd);
    }
    rc = real_dup2_fn(oldfd, newfd);
    if (rc >= 0) {
        pthread_mutex_lock(&mapping_mutex);
        remove_mapping_locked(newfd);
        copy_mapping_locked(oldfd, newfd);
        pthread_mutex_unlock(&mapping_mutex);
    }
    return rc;
}

int dup3(int oldfd, int newfd, int flags) {
    int rc;
    resolve_symbols();
    if (oldfd == newfd) {
        return real_dup3_fn(oldfd, newfd, flags);
    }
    rc = real_dup3_fn(oldfd, newfd, flags);
    if (rc >= 0) {
        pthread_mutex_lock(&mapping_mutex);
        remove_mapping_locked(newfd);
        copy_mapping_locked(oldfd, newfd);
        pthread_mutex_unlock(&mapping_mutex);
    }
    return rc;
}
