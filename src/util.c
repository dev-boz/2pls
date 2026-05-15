#include "2pls/util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

uint64_t twopls_now_millis(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return ((uint64_t) tv.tv_sec * 1000u) + (uint64_t) (tv.tv_usec / 1000u);
}

int twopls_parse_host_port(const char *input, char *host, size_t host_size, uint16_t *port_out) {
    const char *colon;
    unsigned long port;
    char *end = NULL;

    if (input == NULL || host == NULL || port_out == NULL) {
        errno = EINVAL;
        return -1;
    }

    colon = strrchr(input, ':');
    if (colon == NULL || colon == input || colon[1] == '\0') {
        errno = EINVAL;
        return -1;
    }

    if ((size_t) (colon - input) >= host_size) {
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(host, input, (size_t) (colon - input));
    host[colon - input] = '\0';

    port = strtoul(colon + 1, &end, 10);
    if (end == NULL || *end != '\0' || port == 0 || port > 65535) {
        errno = EINVAL;
        return -1;
    }

    *port_out = (uint16_t) port;
    return 0;
}

static int ensure_dir_one(const char *path) {
    if (mkdir(path, 0755) == 0) {
        return 0;
    }
    if (errno == EEXIST) {
        return 0;
    }
    return -1;
}

int twopls_ensure_dir(const char *path) {
    char tmp[TWOPLS_MAX_PATH];
    size_t i;

    if (path == NULL) {
        errno = EINVAL;
        return -1;
    }

    if (strlen(path) >= sizeof(tmp)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    strcpy(tmp, path);

    for (i = 1; tmp[i] != '\0'; ++i) {
        if (tmp[i] == '/') {
            tmp[i] = '\0';
            if (tmp[0] != '\0' && ensure_dir_one(tmp) != 0) {
                return -1;
            }
            tmp[i] = '/';
        }
    }

    return ensure_dir_one(tmp);
}

int twopls_join_path(char *dst, size_t dst_size, const char *a, const char *b) {
    int written;

    if (dst == NULL || a == NULL || b == NULL) {
        errno = EINVAL;
        return -1;
    }

    written = snprintf(dst, dst_size, "%s%s%s", a, (a[0] != '\0' && a[strlen(a) - 1] == '/') ? "" : "/", b);
    if (written < 0 || (size_t) written >= dst_size) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

int twopls_read_all(int fd, void *buf, size_t len) {
    char *cursor = buf;
    size_t remaining = len;

    while (remaining > 0) {
        ssize_t rc = read(fd, cursor, remaining);
        if (rc == 0) {
            errno = EPIPE;
            return -1;
        }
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

int twopls_write_all(int fd, const void *buf, size_t len) {
    const char *cursor = buf;
    size_t remaining = len;

    while (remaining > 0) {
        ssize_t rc = write(fd, cursor, remaining);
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

int twopls_read_file(const char *path, char **data_out, size_t *size_out) {
    FILE *stream;
    char *buffer = NULL;
    size_t size = 0;
    size_t capacity = 0;

    if (path == NULL || data_out == NULL || size_out == NULL) {
        errno = EINVAL;
        return -1;
    }

    stream = fopen(path, "rb");
    if (stream == NULL) {
        return -1;
    }

    for (;;) {
        size_t space;
        size_t nread;

        if (size == capacity) {
            size_t new_capacity = capacity == 0 ? 4096 : capacity * 2;
            char *new_buffer = realloc(buffer, new_capacity);
            if (new_buffer == NULL) {
                fclose(stream);
                free(buffer);
                return -1;
            }
            buffer = new_buffer;
            capacity = new_capacity;
        }

        space = capacity - size;
        nread = fread(buffer + size, 1, space, stream);
        size += nread;
        if (nread < space) {
            if (ferror(stream)) {
                fclose(stream);
                free(buffer);
                return -1;
            }
            break;
        }
    }

    fclose(stream);
    *data_out = buffer;
    *size_out = size;
    return 0;
}

int twopls_read_proc_file(pid_t pid, const char *name, char **data_out, size_t *size_out) {
    char path[TWOPLS_MAX_PATH];

    if (snprintf(path, sizeof(path), "/proc/%ld/%s", (long) pid, name) >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return twopls_read_file(path, data_out, size_out);
}

int twopls_readlinkf(const char *path, char *buf, size_t buf_size) {
    ssize_t len = readlink(path, buf, buf_size - 1);
    if (len < 0) {
        return -1;
    }
    buf[len] = '\0';
    return 0;
}

int twopls_pid_link(pid_t pid, const char *name, char *buf, size_t buf_size) {
    char path[TWOPLS_MAX_PATH];

    if (snprintf(path, sizeof(path), "/proc/%ld/%s", (long) pid, name) >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return twopls_readlinkf(path, buf, buf_size);
}

int twopls_copy_fd_to_stream(FILE *stream, int fd) {
    char buffer[8192];
    ssize_t nread;

    for (;;) {
        nread = read(fd, buffer, sizeof(buffer));
        if (nread == 0) {
            return 0;
        }
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (fwrite(buffer, 1, (size_t) nread, stream) != (size_t) nread) {
            return -1;
        }
    }
}

void twopls_format_bytes(uint64_t bytes, char *buf, size_t buf_size) {
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = (double) bytes;
    size_t unit = 0;

    while (value >= 1024.0 && unit + 1 < TWOPLS_ARRAY_LEN(units)) {
        value /= 1024.0;
        unit += 1;
    }

    snprintf(buf, buf_size, unit == 0 ? "%.0f %s" : "%.2f %s", value, units[unit]);
}

int twopls_copy_file(const char *src, const char *dst) {
    int in_fd = -1;
    int out_fd = -1;
    char buffer[8192];

    in_fd = open(src, O_RDONLY);
    if (in_fd < 0) {
        return -1;
    }

    out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        close(in_fd);
        return -1;
    }

    for (;;) {
        ssize_t rc = read(in_fd, buffer, sizeof(buffer));
        if (rc == 0) {
            break;
        }
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(in_fd);
            close(out_fd);
            return -1;
        }
        if (twopls_write_all(out_fd, buffer, (size_t) rc) != 0) {
            close(in_fd);
            close(out_fd);
            return -1;
        }
    }

    close(in_fd);
    close(out_fd);
    return 0;
}
