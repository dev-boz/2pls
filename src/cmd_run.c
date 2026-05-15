#include "2pls/log.h"
#include "2pls/snapshot.h"
#include "2pls/status.h"
#include "2pls/transport.h"
#include "2pls/util.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_run_stop = 0;

static void stop_handler(int signo) {
    (void) signo;
    g_run_stop = 1;
}

static int derive_preload_path(char *buf, size_t buf_size) {
    char exe[TWOPLS_MAX_PATH];
    char *slash;

    if (twopls_readlinkf("/proc/self/exe", exe, sizeof(exe)) != 0) {
        return -1;
    }
    slash = strrchr(exe, '/');
    if (slash == NULL) {
        errno = EINVAL;
        return -1;
    }
    *slash = '\0';
    return twopls_join_path(buf, buf_size, exe, "2pls-preload.so");
}

static int parse_hello_payload(const void *payload, uint32_t len, uint16_t *relay_port_out, uint32_t *epoch_out) {
    char *buffer = NULL;
    char *line;
    char *saveptr = NULL;
    int rc = -1;

    buffer = calloc(1, (size_t) len + 1u);
    if (buffer == NULL) {
        return -1;
    }
    memcpy(buffer, payload, len);

    for (line = strtok_r(buffer, "\n", &saveptr); line != NULL; line = strtok_r(NULL, "\n", &saveptr)) {
        if (strncmp(line, "relay_port=", 11) == 0) {
            unsigned long port = strtoul(line + 11, NULL, 10);
            if (port != 0 && port <= 65535u) {
                *relay_port_out = (uint16_t) port;
                rc = 0;
            }
        } else if (strncmp(line, "epoch=", 6) == 0 && epoch_out != NULL) {
            *epoch_out = (uint32_t) strtoul(line + 6, NULL, 10);
        }
    }

    free(buffer);
    return rc;
}

static int connect_peer_and_handshake(const char *host,
                                      uint16_t port,
                                      int *peer_fd_out,
                                      uint16_t *relay_port_out,
                                      uint32_t *epoch_out) {
    uint8_t type = 0;
    void *payload = NULL;
    uint32_t len = 0;
    int peer_fd = twopls_transport_connect(host, port);

    if (peer_fd < 0) {
        return -1;
    }
    if (twopls_transport_recv_frame(peer_fd, &type, &payload, &len) != 0 || type != TWOPLS_FRAME_HELLO) {
        int saved_errno = errno;
        free(payload);
        close(peer_fd);
        errno = saved_errno == 0 ? EPROTO : saved_errno;
        return -1;
    }
    if (parse_hello_payload(payload, len, relay_port_out, epoch_out) != 0) {
        int saved_errno = errno;
        free(payload);
        close(peer_fd);
        errno = saved_errno == 0 ? EPROTO : saved_errno;
        return -1;
    }
    free(payload);
    *peer_fd_out = peer_fd;
    return 0;
}

static int send_snapshot_archive(int peer_fd, const struct twopls_snapshot_result *snapshot) {
    char begin_payload[128];
    struct stat st;
    int archive_fd = -1;
    char chunk[256 * 1024];
    off_t offset = 0;
    int rc = -1;

    if (stat(snapshot->archive_path, &st) != 0) {
        return -1;
    }

    snprintf(begin_payload, sizeof(begin_payload), "id=%s\nsize=%llu\n",
             snapshot->snapshot_id, (unsigned long long) st.st_size);
    if (twopls_transport_send_frame(peer_fd, TWOPLS_FRAME_SNAPSHOT_BEGIN, begin_payload, (uint32_t) strlen(begin_payload)) != 0) {
        return -1;
    }

    archive_fd = open(snapshot->archive_path, O_RDONLY);
    if (archive_fd < 0) {
        return -1;
    }

    for (;;) {
        ssize_t nread = read(archive_fd, chunk + sizeof(uint64_t), sizeof(chunk) - sizeof(uint64_t));
        if (nread == 0) {
            break;
        }
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            goto cleanup;
        }

        {
            uint64_t offset_be = htobe64((uint64_t) offset);
            memcpy(chunk, &offset_be, sizeof(offset_be));
        }
        if (twopls_transport_send_frame(peer_fd, TWOPLS_FRAME_SNAPSHOT_CHUNK, chunk, (uint32_t) (sizeof(uint64_t) + nread)) != 0) {
            goto cleanup;
        }
        offset += nread;
    }

    if (twopls_transport_send_frame(peer_fd, TWOPLS_FRAME_SNAPSHOT_END, snapshot->snapshot_id, (uint32_t) strlen(snapshot->snapshot_id)) != 0) {
        goto cleanup;
    }

    for (;;) {
        uint8_t type = 0;
        void *payload = NULL;
        uint32_t len = 0;

        if (twopls_transport_recv_frame(peer_fd, &type, &payload, &len) != 0) {
            goto cleanup;
        }
        free(payload);
        if (type == TWOPLS_FRAME_ACK) {
            rc = 0;
            break;
        }
        if (type == TWOPLS_FRAME_NACK) {
            errno = EPROTO;
            break;
        }
    }

cleanup:
    if (archive_fd >= 0) {
        close(archive_fd);
    }
    return rc;
}

static void update_run_status(const char *state_path,
                              const char *peer,
                              const char *checkpoint_dir,
                              pid_t target_pid,
                              uint32_t epoch,
                              size_t snapshot_count,
                              const struct twopls_snapshot_result *snapshot,
                              const char *state_name) {
    char *text = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&text, &size);

    if (stream == NULL) {
        free(text);
        return;
    }

    fprintf(stream,
            "role=runner\nstate=%s\ntarget_pid=%ld\npeer=%s\ncheckpoint_dir=%s\ngeneration_epoch=%u\nsnapshot_count=%zu\n",
            state_name,
            (long) target_pid,
            peer != NULL ? peer : "-",
            checkpoint_dir,
            (unsigned) epoch,
            snapshot_count);
    if (snapshot != NULL) {
        fprintf(stream,
                "last_snapshot_id=%s\nlast_snapshot_bytes=%llu\nlast_thread_count=%zu\nlast_fd_count=%zu\n",
                snapshot->snapshot_id,
                (unsigned long long) snapshot->archive_bytes,
                snapshot->thread_count,
                snapshot->fd_count);
    }

    if (fclose(stream) == 0) {
        twopls_status_write_text(state_path, text);
    }
    free(text);
}

int twopls_cmd_run(int argc, char **argv) {
    const char *peer = NULL;
    const char *checkpoint_dir_arg = NULL;
    const char *attach_pid_arg = NULL;
    unsigned interval_ms = TWOPLS_DEFAULT_INTERVAL_MS;
    bool no_relay = false;
    pid_t target_pid = -1;
    char peer_host[256] = "";
    uint16_t peer_port = 0;
    int peer_fd = -1;
    uint16_t relay_port = 0;
    uint32_t peer_epoch = 0;
    const char *command_start = NULL;
    size_t command_index = 0;
    char checkpoint_dir[TWOPLS_MAX_PATH] = "";
    char relay_map_path[TWOPLS_MAX_PATH] = "";
    char preload_path[TWOPLS_MAX_PATH] = "";
    char status_dir[TWOPLS_MAX_PATH] = "";
    char status_socket_path[TWOPLS_MAX_PATH] = "";
    char status_state_path[TWOPLS_MAX_PATH] = "";
    pid_t status_pid = -1;
    bool spawned_child = false;
    size_t snapshot_count = 0;
    const char *final_state = "finished";
    uint64_t last_reconnect_attempt_ms = 0;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--peer") == 0 && i + 1 < argc) {
            peer = argv[++i];
        } else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc) {
            char *interval_end = NULL;
            double seconds = strtod(argv[++i], &interval_end);
            if (interval_end == argv[i] || seconds < 0.0 || seconds > 86400.0) {
                fprintf(stderr, "--interval must be a non-negative number of seconds (<= 86400)\n");
                return 2;
            }
            interval_ms = (unsigned) (seconds * 1000.0);
            if (interval_ms == 0) {
                interval_ms = TWOPLS_DEFAULT_INTERVAL_MS;
            }
        } else if (strcmp(argv[i], "--checkpoint-dir") == 0 && i + 1 < argc) {
            checkpoint_dir_arg = argv[++i];
        } else if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            attach_pid_arg = argv[++i];
        } else if (strcmp(argv[i], "--no-relay") == 0) {
            no_relay = true;
        } else if (strcmp(argv[i], "--chain-depth") == 0 && i + 1 < argc) {
            ++i;
        } else if (strcmp(argv[i], "--") == 0) {
            command_index = (size_t) i + 1u;
            command_start = argv[i + 1];
            break;
        } else {
            fprintf(stderr, "usage: 2pls run [--peer HOST:PORT] [--interval SECONDS] [--checkpoint-dir DIR] [--pid PID] [--no-relay] -- COMMAND [ARGS...]\n");
            return 2;
        }
    }

    if (attach_pid_arg != NULL && command_start != NULL) {
        fprintf(stderr, "--pid and command mode are mutually exclusive\n");
        return 2;
    }
    if (attach_pid_arg == NULL && command_start == NULL) {
        fprintf(stderr, "missing target command; use 2pls run -- COMMAND ...\n");
        return 2;
    }

    if (checkpoint_dir_arg != NULL && twopls_ensure_dir(checkpoint_dir_arg) != 0) {
        perror("checkpoint dir");
        return 1;
    }

    if (peer != NULL) {
        if (twopls_parse_host_port(peer, peer_host, sizeof(peer_host), &peer_port) != 0) {
            perror("parse peer");
            return 1;
        }

        if (connect_peer_and_handshake(peer_host, peer_port, &peer_fd, &relay_port, &peer_epoch) != 0) {
            perror("connect peer");
            return 1;
        }
        if (relay_port == 0) {
            fprintf(stderr, "peer hello missing relay_port\n");
            close(peer_fd);
            return 1;
        }
    }

    signal(SIGINT, stop_handler);
    signal(SIGTERM, stop_handler);

    if (attach_pid_arg != NULL) {
        char *pid_end = NULL;
        long parsed = strtol(attach_pid_arg, &pid_end, 10);
        if (pid_end == attach_pid_arg || *pid_end != '\0' || parsed <= 0) {
            fprintf(stderr, "--pid expects a positive integer, got %s\n", attach_pid_arg);
            if (peer_fd >= 0) {
                close(peer_fd);
            }
            return 2;
        }
        target_pid = (pid_t) parsed;
    } else {
        pid_t child = fork();
        if (child < 0) {
            perror("fork");
            close(peer_fd);
            return 1;
        }

        if (child == 0) {
            if (checkpoint_dir_arg != NULL) {
                snprintf(checkpoint_dir, sizeof(checkpoint_dir), "%s", checkpoint_dir_arg);
            } else {
                snprintf(checkpoint_dir, sizeof(checkpoint_dir), "/var/tmp/2pls/%ld", (long) getpid());
            }
            snprintf(relay_map_path, sizeof(relay_map_path), "%s/relay.map", checkpoint_dir);

            if (!no_relay && peer != NULL) {
                char preload_value[TWOPLS_MAX_PATH * 2];
                const char *existing = getenv("LD_PRELOAD");

                if (derive_preload_path(preload_path, sizeof(preload_path)) != 0) {
                    _exit(127);
                }

                setenv("TWOPLS_RELAY_HOST", peer_host, 1);
                {
                    char relay_port_text[16];
                    snprintf(relay_port_text, sizeof(relay_port_text), "%u", (unsigned) relay_port);
                    setenv("TWOPLS_RELAY_PORT", relay_port_text, 1);
                }
                setenv("TWOPLS_RELAY_MAP_FILE", relay_map_path, 1);

                if (existing != NULL && existing[0] != '\0') {
                    snprintf(preload_value, sizeof(preload_value), "%s:%s", preload_path, existing);
                } else {
                    snprintf(preload_value, sizeof(preload_value), "%s", preload_path);
                }
                setenv("LD_PRELOAD", preload_value, 1);
            }

            if (peer_fd >= 0) {
                close(peer_fd);
            }

            execvp(argv[command_index], &argv[command_index]);
            perror("execvp");
            _exit(127);
        }

        target_pid = child;
        spawned_child = true;
    }

    if (checkpoint_dir_arg != NULL) {
        snprintf(checkpoint_dir, sizeof(checkpoint_dir), "%s", checkpoint_dir_arg);
    } else {
        snprintf(checkpoint_dir, sizeof(checkpoint_dir), "/var/tmp/2pls/%ld", (long) target_pid);
    }
    snprintf(relay_map_path, sizeof(relay_map_path), "%s/relay.map", checkpoint_dir);

    if (twopls_ensure_dir(checkpoint_dir) != 0) {
        perror("checkpoint dir");
        close(peer_fd);
        return 1;
    }

    if (twopls_status_prepare_paths(status_dir, sizeof(status_dir),
                                    status_socket_path, sizeof(status_socket_path),
                                    status_state_path, sizeof(status_state_path)) == 0) {
        update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, 0, NULL, "starting");
        status_pid = twopls_status_spawn_server(status_socket_path, status_state_path);
    }

    twopls_log(TWOPLS_LOG_INFO, "checkpointing pid %ld into %s", (long) target_pid, checkpoint_dir);
    update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, 0, NULL, "running");

    while (!g_run_stop) {
        if (peer != NULL && peer_fd < 0) {
            uint64_t now_ms = twopls_now_millis();
            if (last_reconnect_attempt_ms == 0 || now_ms - last_reconnect_attempt_ms >= 1000u) {
                uint16_t hello_relay_port = relay_port;
                uint32_t hello_epoch = peer_epoch;
                last_reconnect_attempt_ms = now_ms;
                if (connect_peer_and_handshake(peer_host, peer_port, &peer_fd, &hello_relay_port, &hello_epoch) == 0) {
                    relay_port = hello_relay_port;
                    if (hello_epoch > peer_epoch) {
                        twopls_log(TWOPLS_LOG_WARN,
                                   "standby epoch advanced from %u to %u; stopping local target to avoid split brain",
                                   (unsigned) peer_epoch, (unsigned) hello_epoch);
                        if (target_pid > 0) {
                            kill(target_pid, SIGKILL);
                        }
                        peer_epoch = hello_epoch;
                        update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, snapshot_count, NULL, "stale-epoch");
                        final_state = "stale-epoch";
                        break;
                    }
                    peer_epoch = hello_epoch;
                    update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, snapshot_count, NULL, "peer-reconnected");
                }
            }
        }

        if (spawned_child) {
            int status = 0;
            pid_t waited = waitpid(target_pid, &status, WNOHANG);
            if (waited == target_pid) {
                twopls_log(TWOPLS_LOG_INFO, "target exited");
                update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, snapshot_count, NULL, "exited");
                final_state = "exited";
                break;
            }
        }

        struct twopls_snapshot_options options = {
            .pid = target_pid,
            .checkpoint_dir = checkpoint_dir,
            .relay_map_path = relay_map_path,
            .clear_soft_dirty = false,
        };
        struct twopls_snapshot_result snapshot = {0};
        char bytes_buf[32];

        if (twopls_snapshot_capture(&options, &snapshot) != 0) {
            if (spawned_child && errno == ESRCH) {
                twopls_log(TWOPLS_LOG_INFO, "target exited before next snapshot");
                final_state = "exited";
                break;
            }
            perror("snapshot");
            break;
        }

        twopls_format_bytes(snapshot.archive_bytes, bytes_buf, sizeof(bytes_buf));
        twopls_log(TWOPLS_LOG_INFO,
                   "snapshot %s captured: threads=%zu fds=%zu regions=%zu bytes=%s",
                   snapshot.snapshot_id,
                   snapshot.thread_count,
                   snapshot.fd_count,
                   snapshot.region_count,
                   bytes_buf);
        snapshot_count += 1;
        update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, snapshot_count, &snapshot, "running");

        if (peer_fd >= 0) {
            if (send_snapshot_archive(peer_fd, &snapshot) != 0) {
                twopls_log(TWOPLS_LOG_WARN, "snapshot transfer failed: %s", strerror(errno));
                close(peer_fd);
                peer_fd = -1;
                update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, snapshot_count, &snapshot, "peer-disconnected");
            }
        }
        for (unsigned elapsed = 0; elapsed < interval_ms && !g_run_stop; elapsed += 100u) {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 100000000L};
            nanosleep(&ts, NULL);
        }
    }

    if (spawned_child && !g_run_stop) {
        int status = 0;
        waitpid(target_pid, &status, 0);
    }
    if (peer_fd >= 0) {
        close(peer_fd);
    }
    if (g_run_stop && strcmp(final_state, "finished") == 0) {
        final_state = "stopped";
    }
    update_run_status(status_state_path, peer, checkpoint_dir, target_pid, peer_epoch, snapshot_count, NULL, final_state);
    twopls_status_stop_server(status_pid, status_socket_path);
    return 0;
}
