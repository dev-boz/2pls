#include "2pls/log.h"
#include "2pls/relay.h"
#include "2pls/restore.h"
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
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t g_standby_stop = 0;

static void standby_stop_handler(int signo) {
    (void) signo;
    g_standby_stop = 1;
}

static int write_latest(const char *restore_dir, const char *tmp_path, const char *snapshot_id) {
    char final_path[TWOPLS_MAX_PATH];
    char latest_path[TWOPLS_MAX_PATH];

    snprintf(final_path, sizeof(final_path), "%s/%s.2pls", restore_dir, snapshot_id);
    snprintf(latest_path, sizeof(latest_path), "%s/latest.2pls", restore_dir);

    if (rename(tmp_path, final_path) != 0) {
        return -1;
    }
    return twopls_copy_file(final_path, latest_path);
}

static int parse_begin_payload(const void *payload, uint32_t len, char *snapshot_id, size_t snapshot_id_size) {
    char *buffer = calloc(1, (size_t) len + 1u);
    char *line;
    char *saveptr = NULL;
    int rc = -1;

    if (buffer == NULL) {
        return -1;
    }
    memcpy(buffer, payload, len);

    for (line = strtok_r(buffer, "\n", &saveptr); line != NULL; line = strtok_r(NULL, "\n", &saveptr)) {
        if (strncmp(line, "id=", 3) == 0) {
            strncpy(snapshot_id, line + 3, snapshot_id_size - 1);
            rc = 0;
        }
    }

    free(buffer);
    return rc;
}

static int load_epoch(const char *restore_dir, uint32_t *epoch_out) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    unsigned long value = 0;

    snprintf(path, sizeof(path), "%s/epoch.txt", restore_dir);
    stream = fopen(path, "r");
    if (stream == NULL) {
        if (errno == ENOENT) {
            *epoch_out = 0;
            return 0;
        }
        return -1;
    }
    if (fscanf(stream, "%lu", &value) != 1) {
        fclose(stream);
        errno = EINVAL;
        return -1;
    }
    fclose(stream);
    *epoch_out = (uint32_t) value;
    return 0;
}

static int save_epoch(const char *restore_dir, uint32_t epoch) {
    char path[TWOPLS_MAX_PATH];
    char tmp_path[TWOPLS_MAX_PATH];
    FILE *stream;

    snprintf(path, sizeof(path), "%s/epoch.txt", restore_dir);
    if (strlen(path) + strlen(".tmp") >= sizeof(tmp_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    strcpy(tmp_path, path);
    strcat(tmp_path, ".tmp");
    stream = fopen(tmp_path, "w");
    if (stream == NULL) {
        return -1;
    }
    fprintf(stream, "%u\n", (unsigned) epoch);
    if (fclose(stream) != 0) {
        unlink(tmp_path);
        return -1;
    }
    return rename(tmp_path, path);
}

static void update_standby_status(const char *state_path,
                                  const char *listen_arg,
                                  const char *restore_dir,
                                  uint16_t relay_port,
                                  uint32_t epoch,
                                  bool auto_restore,
                                  size_t snapshot_count,
                                  const char *last_snapshot_id,
                                  const char *state_name,
                                  pid_t restored_pid) {
    char *text = NULL;
    size_t size = 0;
    FILE *stream = open_memstream(&text, &size);

    if (stream == NULL) {
        free(text);
        return;
    }

    fprintf(stream,
            "role=standby\nstate=%s\nlisten=%s\nrestore_dir=%s\nrelay_port=%u\ngeneration_epoch=%u\nauto_restore=%s\nsnapshot_count=%zu\n",
            state_name,
            listen_arg,
            restore_dir,
            (unsigned) relay_port,
            (unsigned) epoch,
            auto_restore ? "yes" : "no",
            snapshot_count);
    if (last_snapshot_id != NULL && last_snapshot_id[0] != '\0') {
        fprintf(stream, "last_snapshot_id=%s\n", last_snapshot_id);
    }
    if (restored_pid > 0) {
        fprintf(stream, "restored_pid=%ld\n", (long) restored_pid);
    }

    if (fclose(stream) == 0) {
        twopls_status_write_text(state_path, text);
    }
    free(text);
}

int twopls_cmd_standby(int argc, char **argv) {
    const char *listen_arg = TWOPLS_DEFAULT_LISTEN;
    const char *restore_dir = "/var/tmp/2pls-standby";
    bool auto_restore = false;
    uint16_t relay_port = TWOPLS_DEFAULT_RELAY_PORT;
    char listen_host[256] = "";
    uint16_t listen_port = 0;
    int listen_fd = -1;
    pid_t relay_pid = -1;
    pid_t status_pid = -1;
    char status_dir[TWOPLS_MAX_PATH] = "";
    char status_socket_path[TWOPLS_MAX_PATH] = "";
    char status_state_path[TWOPLS_MAX_PATH] = "";
    uint32_t current_epoch = 0;
    size_t snapshot_count = 0;
    char last_snapshot_id[64] = "";
    pid_t restored_pid = -1;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
            listen_arg = argv[++i];
        } else if (strcmp(argv[i], "--restore-dir") == 0 && i + 1 < argc) {
            restore_dir = argv[++i];
        } else if (strcmp(argv[i], "--auto-restore") == 0) {
            auto_restore = true;
        } else if (strcmp(argv[i], "--relay-listen") == 0 && i + 1 < argc) {
            relay_port = (uint16_t) strtoul(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "usage: 2pls standby [--listen ADDR:PORT] [--restore-dir DIR] [--auto-restore] [--relay-listen PORT]\n");
            return 2;
        }
    }

    if (twopls_parse_host_port(listen_arg, listen_host, sizeof(listen_host), &listen_port) != 0) {
        perror("parse listen");
        return 1;
    }
    if (twopls_ensure_dir(restore_dir) != 0) {
        perror("restore dir");
        return 1;
    }
    if (load_epoch(restore_dir, &current_epoch) != 0) {
        perror("load epoch");
        return 1;
    }

    signal(SIGINT, standby_stop_handler);
    signal(SIGTERM, standby_stop_handler);

    relay_pid = fork();
    if (relay_pid < 0) {
        perror("fork relay");
        return 1;
    }
    if (relay_pid == 0) {
        int rc = twopls_relay_serve(listen_host, relay_port);
        _exit(rc == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }

    listen_fd = twopls_transport_listen(listen_host, listen_port, 16);
    if (listen_fd < 0) {
        perror("listen");
        kill(relay_pid, SIGTERM);
        return 1;
    }

    if (twopls_status_prepare_paths(status_dir, sizeof(status_dir),
                                    status_socket_path, sizeof(status_socket_path),
                                    status_state_path, sizeof(status_state_path)) == 0) {
        update_standby_status(status_state_path, listen_arg, restore_dir, relay_port, current_epoch, auto_restore, 0, "", "starting", -1);
        status_pid = twopls_status_spawn_server(status_socket_path, status_state_path);
    }

    twopls_log(TWOPLS_LOG_INFO, "standby listening on %s:%u, restore dir %s", listen_host, (unsigned) listen_port, restore_dir);
    if (auto_restore) {
        twopls_log(TWOPLS_LOG_INFO, "auto-restore enabled");
    }
    update_standby_status(status_state_path, listen_arg, restore_dir, relay_port, current_epoch, auto_restore, 0, "", "listening", -1);

    while (!g_standby_stop) {
        int runner_fd = accept4(listen_fd, NULL, NULL, SOCK_CLOEXEC);
        if (runner_fd < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("accept");
            break;
        }

        {
            char hello[96];
            snprintf(hello, sizeof(hello), "version=%u\nrelay_port=%u\nepoch=%u\n",
                     TWOPLS_PROTOCOL_VERSION, (unsigned) relay_port, (unsigned) current_epoch);
            if (twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_HELLO, hello, (uint32_t) strlen(hello)) != 0) {
                close(runner_fd);
                continue;
            }
        }

        {
            char snapshot_id[64] = "";
            char tmp_path[TWOPLS_MAX_PATH] = "";
            int snapshot_fd = -1;

            for (;;) {
                uint8_t type = 0;
                void *payload = NULL;
                uint32_t len = 0;

                if (twopls_transport_recv_frame(runner_fd, &type, &payload, &len) != 0) {
                    free(payload);
                    break;
                }

                if (type == TWOPLS_FRAME_SNAPSHOT_BEGIN) {
                    if (parse_begin_payload(payload, len, snapshot_id, sizeof(snapshot_id)) != 0) {
                        free(payload);
                        twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_NACK, "bad begin", 9);
                        break;
                    }
                    snprintf(tmp_path, sizeof(tmp_path), "%s/%s.part", restore_dir, snapshot_id);
                    snapshot_fd = open(tmp_path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
                    if (snapshot_fd < 0) {
                        free(payload);
                        twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_NACK, "open failed", 11);
                        break;
                    }
                } else if (type == TWOPLS_FRAME_SNAPSHOT_CHUNK) {
                    uint64_t offset;
                    if (snapshot_fd < 0 || len < sizeof(offset)) {
                        free(payload);
                        twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_NACK, "unexpected chunk", 16);
                        break;
                    }
                    memcpy(&offset, payload, sizeof(offset));
                    offset = be64toh(offset);
                    if (pwrite(snapshot_fd, (char *) payload + sizeof(offset), len - sizeof(offset), (off_t) offset) != (ssize_t) (len - sizeof(offset))) {
                        free(payload);
                        twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_NACK, "write failed", 12);
                        break;
                    }
                } else if (type == TWOPLS_FRAME_SNAPSHOT_END) {
                    if (snapshot_fd >= 0) {
                        close(snapshot_fd);
                        snapshot_fd = -1;
                    }
                    if (write_latest(restore_dir, tmp_path, snapshot_id) != 0) {
                        free(payload);
                        twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_NACK, "finalize failed", 15);
                        break;
                    }
                     twopls_log(TWOPLS_LOG_INFO, "stored snapshot %s", snapshot_id);
                     snprintf(last_snapshot_id, sizeof(last_snapshot_id), "%s", snapshot_id);
                     snapshot_count += 1;
                    update_standby_status(status_state_path, listen_arg, restore_dir, relay_port, current_epoch, auto_restore, snapshot_count, last_snapshot_id, "receiving", -1);
                    twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_ACK, snapshot_id, (uint32_t) strlen(snapshot_id));
                } else if (type == TWOPLS_FRAME_HEARTBEAT) {
                    twopls_transport_send_frame(runner_fd, TWOPLS_FRAME_HEARTBEAT, NULL, 0);
                }

                free(payload);
            }

            if (snapshot_fd >= 0) {
                close(snapshot_fd);
            }
        }

        close(runner_fd);

        if (auto_restore && snapshot_count > 0) {
            char latest_path[TWOPLS_MAX_PATH];
            char relay_endpoint[64];
            snprintf(latest_path, sizeof(latest_path), "%s/latest.2pls", restore_dir);
            snprintf(relay_endpoint, sizeof(relay_endpoint), "127.0.0.1:%u", (unsigned) relay_port);
            current_epoch += 1u;
            if (save_epoch(restore_dir, current_epoch) != 0) {
                twopls_log(TWOPLS_LOG_ERROR, "failed to persist epoch %u: %s",
                           (unsigned) current_epoch, strerror(errno));
            }
            if (twopls_restore_archive(&(struct twopls_restore_options) {
                                           .archive_path = latest_path,
                                           .relay_endpoint = relay_endpoint,
                                           .keep_temp = false,
                                        },
                                        &restored_pid) == 0) {
                twopls_log(TWOPLS_LOG_INFO, "auto-restored pid %ld from %s", (long) restored_pid, latest_path);
                update_standby_status(status_state_path, listen_arg, restore_dir, relay_port, current_epoch, auto_restore, snapshot_count, last_snapshot_id, "restored", restored_pid);
            } else {
                twopls_log(TWOPLS_LOG_ERROR, "auto-restore failed: %s", strerror(errno));
                update_standby_status(status_state_path, listen_arg, restore_dir, relay_port, current_epoch, auto_restore, snapshot_count, last_snapshot_id, "restore-failed", -1);
            }
        }
    }

    close(listen_fd);
    if (relay_pid > 0) {
        kill(relay_pid, SIGTERM);
        waitpid(relay_pid, NULL, 0);
    }
    update_standby_status(status_state_path, listen_arg, restore_dir, relay_port, current_epoch, auto_restore, snapshot_count, last_snapshot_id, "stopped", restored_pid);
    twopls_status_stop_server(status_pid, status_socket_path);
    return 0;
}
