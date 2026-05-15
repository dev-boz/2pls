#include "2pls/status.h"

#include "2pls/util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_status_stop = 0;

static void status_signal_handler(int signo) {
    (void) signo;
    g_status_stop = 1;
}

int twopls_status_prepare_paths(char *dir_path,
                                size_t dir_path_size,
                                char *socket_path,
                                size_t socket_path_size,
                                char *state_path,
                                size_t state_path_size) {
    const char *env_socket = getenv("TWOPLS_STATUS_SOCK");
    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");

    if (env_socket != NULL && env_socket[0] != '\0') {
        char tmp[TWOPLS_MAX_PATH];
        char *slash;

        snprintf(socket_path, socket_path_size, "%s", env_socket);
        snprintf(tmp, sizeof(tmp), "%s", env_socket);
        slash = strrchr(tmp, '/');
        if (slash == NULL) {
            errno = EINVAL;
            return -1;
        }
        *slash = '\0';
        snprintf(dir_path, dir_path_size, "%s", tmp);
        if (twopls_join_path(state_path, state_path_size, dir_path, "status.txt") != 0) {
            return -1;
        }
    } else {
        if (runtime_dir == NULL || runtime_dir[0] == '\0') {
            runtime_dir = "/tmp";
        }
        if (twopls_join_path(dir_path, dir_path_size, runtime_dir, "2pls") != 0 ||
            twopls_join_path(socket_path, socket_path_size, dir_path, "status.sock") != 0 ||
            twopls_join_path(state_path, state_path_size, dir_path, "status.txt") != 0) {
            return -1;
        }
    }

    return twopls_ensure_dir(dir_path);
}

static int write_state_to_client(int client_fd, const char *state_path) {
    char *data = NULL;
    size_t size = 0;
    int rc = -1;

    if (twopls_read_file(state_path, &data, &size) != 0) {
        return -1;
    }
    rc = twopls_write_all(client_fd, data, size);
    free(data);
    return rc;
}

pid_t twopls_status_spawn_server(const char *socket_path, const char *state_path) {
    pid_t child = fork();
    if (child < 0) {
        return -1;
    }
    if (child == 0) {
        int listen_fd = -1;
        struct sockaddr_un addr = {0};

        signal(SIGTERM, status_signal_handler);
        signal(SIGINT, status_signal_handler);

        unlink(socket_path);
        listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd < 0) {
            _exit(1);
        }

        addr.sun_family = AF_UNIX;
        if (strlen(socket_path) >= sizeof(addr.sun_path)) {
            close(listen_fd);
            _exit(1);
        }
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
        if (bind(listen_fd, (struct sockaddr *) &addr, offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1u) != 0 ||
            listen(listen_fd, 8) != 0) {
            close(listen_fd);
            _exit(1);
        }

        while (!g_status_stop) {
            int client_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (client_fd < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            write_state_to_client(client_fd, state_path);
            close(client_fd);
        }

        close(listen_fd);
        unlink(socket_path);
        _exit(0);
    }

    return child;
}

void twopls_status_stop_server(pid_t pid, const char *socket_path) {
    if (pid > 0) {
        if (socket_path != NULL && socket_path[0] != '\0') {
            int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
            if (fd >= 0) {
                struct sockaddr_un addr = {0};
                addr.sun_family = AF_UNIX;
                if (strlen(socket_path) < sizeof(addr.sun_path)) {
                    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
                    connect(fd, (struct sockaddr *) &addr, offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1u);
                }
                close(fd);
            }
        }
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
    }
    if (socket_path != NULL) {
        unlink(socket_path);
    }
}

int twopls_status_write_text(const char *state_path, const char *text) {
    char tmp_path[TWOPLS_MAX_PATH];
    int fd;

    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", state_path);
    fd = open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        return -1;
    }
    if (twopls_write_all(fd, text, strlen(text)) != 0) {
        close(fd);
        unlink(tmp_path);
        return -1;
    }
    if (close(fd) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return rename(tmp_path, state_path);
}

int twopls_status_request(FILE *out) {
    char dir_path[TWOPLS_MAX_PATH];
    char socket_path[TWOPLS_MAX_PATH];
    char state_path[TWOPLS_MAX_PATH];
    int fd = -1;
    struct sockaddr_un addr = {0};
    char buffer[8192];

    if (twopls_status_prepare_paths(dir_path, sizeof(dir_path), socket_path, sizeof(socket_path), state_path, sizeof(state_path)) != 0) {
        return -1;
    }

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0) {
        addr.sun_family = AF_UNIX;
        if (strlen(socket_path) >= sizeof(addr.sun_path)) {
            close(fd);
            errno = ENAMETOOLONG;
            return -1;
        }
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
        if (connect(fd, (struct sockaddr *) &addr, offsetof(struct sockaddr_un, sun_path) + strlen(addr.sun_path) + 1u) == 0) {
            for (;;) {
                ssize_t rc = read(fd, buffer, sizeof(buffer));
                if (rc == 0) {
                    close(fd);
                    return 0;
                }
                if (rc < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    close(fd);
                    return -1;
                }
                if (fwrite(buffer, 1, (size_t) rc, out) != (size_t) rc) {
                    close(fd);
                    return -1;
                }
            }
        }
        close(fd);
    }

    {
        char *data = NULL;
        size_t size = 0;
        if (twopls_read_file(state_path, &data, &size) != 0) {
            return -1;
        }
        if (fwrite(data, 1, size, out) != size) {
            free(data);
            return -1;
        }
        free(data);
    }
    return 0;
}
