#include "2pls/restore.h"

#include "2pls/log.h"
#include "2pls/procfs.h"
#include "2pls/relay_proto.h"
#include "2pls/store.h"
#include "2pls/util.h"

#include <asm-generic/mman-common.h>
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <limits.h>
#include <netdb.h>
#include <sched.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

struct restore_region {
    size_t index;
    uint64_t start;
    uint64_t end;
    uint64_t offset;
    char perms[5];
    char dev[16];
    unsigned long inode;
    char path[TWOPLS_MAX_PATH];
    char data_path[TWOPLS_MAX_PATH];
    bool has_data;
};

struct restore_epoll_watch;

struct restore_fd {
    int fd;
    char kind[32];
    char target[TWOPLS_MAX_PATH];
    char payload_path[TWOPLS_MAX_PATH];
    unsigned long flags;
    long long pos;
    bool have_flags;
    bool have_pos;
    bool has_payload;
    unsigned long long eventfd_count;
    bool have_eventfd_count;
    bool eventfd_semaphore;
    struct restore_epoll_watch *epoll_watches;
    size_t epoll_watch_count;
};

struct restore_epoll_watch {
    int tfd;
    uint32_t events;
    uint64_t data;
};

struct restore_relay_mapping {
    int fd;
    char session_id[TWOPLS_RELAY_SESSION_ID_LEN + 1u];
    char host[NI_MAXHOST];
    char service[NI_MAXSERV];
};

struct restore_thread {
    pid_t tid;
    pid_t live_tid;
    struct user_regs_struct regs;
    struct user_fpregs_struct fpregs;
    bool have_regs;
    bool have_fpregs;
    uint64_t clear_tid;
    uint64_t robust_head;
    size_t robust_len;
    uint64_t sigmask_bits;
    bool have_sigmask;
};

struct restore_archive {
    char root[TWOPLS_MAX_PATH];
    pid_t pid;
    char cwd[TWOPLS_MAX_PATH];
    char exe[TWOPLS_MAX_PATH];
    size_t thread_count;
    size_t child_count;
    struct restore_thread *threads;
    size_t loaded_threads;
    struct restore_region *regions;
    size_t region_count;
    struct restore_fd *fds;
    size_t fd_count;
    struct restore_relay_mapping *relay_mappings;
    size_t relay_mapping_count;
};

struct remote_ctx {
    pid_t pid;
    int mem_fd;
    uint64_t scratch_code;
    uint64_t scratch_stack;
    size_t page_size;
    struct user_regs_struct base_regs;
};

static int ensure_parent_dir(const char *path) {
    char tmp[TWOPLS_MAX_PATH];
    char *slash;

    snprintf(tmp, sizeof(tmp), "%s", path);
    slash = strrchr(tmp, '/');
    if (slash == NULL) {
        return 0;
    }
    *slash = '\0';
    if (tmp[0] == '\0') {
        return 0;
    }
    return twopls_ensure_dir(tmp);
}

static int remove_tree(const char *path) {
    struct stat st = {0};

    if (lstat(path, &st) != 0) {
        return -1;
    }
    if (S_ISDIR(st.st_mode)) {
        DIR *dir = opendir(path);
        struct dirent *entry;

        if (dir == NULL) {
            return -1;
        }
        while ((entry = readdir(dir)) != NULL) {
            char child_path[TWOPLS_MAX_PATH];

            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }
            if (twopls_join_path(child_path, sizeof(child_path), path, entry->d_name) != 0 ||
                remove_tree(child_path) != 0) {
                int saved_errno = errno;
                closedir(dir);
                errno = saved_errno;
                return -1;
            }
        }
        closedir(dir);
        return rmdir(path);
    }
    return unlink(path);
}

static int copy_store_entry_to_file(struct twopls_store_reader *reader, const char *path, uint64_t size) {
    int fd = -1;
    char buffer[16384];
    uint64_t remaining = size;

    if (ensure_parent_dir(path) != 0) {
        return -1;
    }

    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        return -1;
    }

    while (remaining > 0) {
        size_t chunk = remaining > sizeof(buffer) ? sizeof(buffer) : (size_t) remaining;
        ssize_t rc = twopls_store_read_entry_data(reader, buffer, chunk);
        if (rc <= 0) {
            close(fd);
            return -1;
        }
        if (twopls_write_all(fd, buffer, (size_t) rc) != 0) {
            close(fd);
            return -1;
        }
        remaining -= (uint64_t) rc;
    }

    return close(fd);
}

static int extract_archive(const char *archive_path, char *root_out, size_t root_out_size) {
    struct twopls_store_reader reader = {0};
    struct twopls_store_entry entry = {0};
    char tmp_template[] = "/tmp/2pls-restore-XXXXXX";
    char root[TWOPLS_MAX_PATH];
    int rc = -1;

    if (mkdtemp(tmp_template) == NULL) {
        return -1;
    }

    snprintf(root, sizeof(root), "%s", tmp_template);

    if (twopls_store_open_reader(&reader, archive_path) != 0) {
        remove_tree(root);
        return -1;
    }

    for (;;) {
        int next_rc = twopls_store_next_entry(&reader, &entry);
        char entry_path[TWOPLS_MAX_PATH];

        if (next_rc == 1) {
            rc = 0;
            break;
        }
        if (next_rc != 0) {
            break;
        }

        if (twopls_join_path(entry_path, sizeof(entry_path), root, entry.path) != 0) {
            break;
        }
        if (copy_store_entry_to_file(&reader, entry_path, entry.size) != 0) {
            break;
        }
    }

    twopls_store_close_reader(&reader);
    if (rc == 0) {
        snprintf(root_out, root_out_size, "%s", root);
    } else {
        remove_tree(root);
    }
    return rc;
}

static int parse_manifest(struct restore_archive *archive) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    char line[8192];

    if (twopls_join_path(path, sizeof(path), archive->root, "manifest.txt") != 0) {
        return -1;
    }
    stream = fopen(path, "r");
    if (stream == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        char *eq = strchr(line, '=');
        char *value;
        if (eq == NULL) {
            continue;
        }
        *eq = '\0';
        value = eq + 1;
        value[strcspn(value, "\r\n")] = '\0';

        if (strcmp(line, "pid") == 0) {
            archive->pid = (pid_t) strtol(value, NULL, 10);
        } else if (strcmp(line, "cwd") == 0) {
            snprintf(archive->cwd, sizeof(archive->cwd), "%s", value);
        } else if (strcmp(line, "exe") == 0) {
            snprintf(archive->exe, sizeof(archive->exe), "%s", value);
        } else if (strcmp(line, "threads") == 0) {
            archive->thread_count = (size_t) strtoull(value, NULL, 10);
        } else if (strcmp(line, "children") == 0) {
            archive->child_count = (size_t) strtoull(value, NULL, 10);
        }
    }

    fclose(stream);
    return 0;
}

static int cmp_restore_thread(const void *lhs, const void *rhs) {
    const struct restore_thread *a = lhs;
    const struct restore_thread *b = rhs;
    if (a->tid < b->tid) {
        return -1;
    }
    if (a->tid > b->tid) {
        return 1;
    }
    return 0;
}

static struct restore_thread *find_or_add_thread(struct restore_archive *archive, pid_t tid) {
    struct restore_thread *items;

    for (size_t i = 0; i < archive->loaded_threads; ++i) {
        if (archive->threads[i].tid == tid) {
            return &archive->threads[i];
        }
    }

    items = realloc(archive->threads, sizeof(*items) * (archive->loaded_threads + 1u));
    if (items == NULL) {
        return NULL;
    }
    archive->threads = items;
    memset(&archive->threads[archive->loaded_threads], 0, sizeof(*archive->threads));
    archive->threads[archive->loaded_threads].tid = tid;
    archive->threads[archive->loaded_threads].live_tid = -1;
    archive->loaded_threads += 1u;
    return &archive->threads[archive->loaded_threads - 1u];
}

static int parse_thread_tid_filename(const char *name, const char *suffix, pid_t *tid_out) {
    char tid_text[64];
    size_t suffix_len = strlen(suffix);
    size_t name_len = strlen(name);
    char *end = NULL;
    long tid;

    if (name_len <= suffix_len || strcmp(name + name_len - suffix_len, suffix) != 0) {
        errno = EINVAL;
        return -1;
    }
    if (name_len - suffix_len >= sizeof(tid_text)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    memcpy(tid_text, name, name_len - suffix_len);
    tid_text[name_len - suffix_len] = '\0';
    tid = strtol(tid_text, &end, 10);
    if (end == NULL || *end != '\0') {
        errno = EINVAL;
        return -1;
    }
    *tid_out = (pid_t) tid;
    return 0;
}

static uint64_t parse_sigmask_text(const char *text) {
    return strtoull(text, NULL, 16);
}

static int parse_thread_status_file(struct restore_thread *thread, const char *path) {
    FILE *stream = fopen(path, "r");
    char line[512];

    if (stream == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        if (strncmp(line, "SigBlk:", 7) == 0) {
            char *value = line + 7;
            while (*value == ' ' || *value == '\t') {
                value += 1;
            }
            value[strcspn(value, "\r\n")] = '\0';
            thread->sigmask_bits = parse_sigmask_text(value);
            thread->have_sigmask = true;
        }
    }

    fclose(stream);
    return 0;
}

static int parse_thread_meta_file(struct restore_thread *thread, const char *path) {
    FILE *stream = fopen(path, "r");
    char line[512];

    if (stream == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        char *eq = strchr(line, '=');
        char *value;
        if (eq == NULL) {
            continue;
        }
        *eq = '\0';
        value = eq + 1;
        value[strcspn(value, "\r\n")] = '\0';

        if (strcmp(line, "clear_tid") == 0) {
            thread->clear_tid = strtoull(value, NULL, 0);
        } else if (strcmp(line, "robust_head") == 0) {
            thread->robust_head = strtoull(value, NULL, 0);
        } else if (strcmp(line, "robust_len") == 0) {
            thread->robust_len = (size_t) strtoull(value, NULL, 10);
        }
    }

    fclose(stream);
    return 0;
}

static int load_thread_state(struct restore_archive *archive) {
    char threads_dir[TWOPLS_MAX_PATH];
    DIR *dir;
    struct dirent *entry;
    int rc = -1;

    if (twopls_join_path(threads_dir, sizeof(threads_dir), archive->root, "threads") != 0) {
        return -1;
    }

    dir = opendir(threads_dir);
    if (dir == NULL) {
        return -1;
    }

    while ((entry = readdir(dir)) != NULL) {
        char path[TWOPLS_MAX_PATH];
        pid_t tid;
        struct restore_thread *thread;

        if (entry->d_name[0] == '.') {
            continue;
        }
        if (strstr(entry->d_name, ".regs.bin") != NULL) {
            FILE *stream;
            if (parse_thread_tid_filename(entry->d_name, ".regs.bin", &tid) != 0) {
                continue;
            }
            thread = find_or_add_thread(archive, tid);
            if (thread == NULL) {
                closedir(dir);
                return -1;
            }
            if (twopls_join_path(path, sizeof(path), threads_dir, entry->d_name) != 0) {
                continue;
            }
            stream = fopen(path, "rb");
            if (stream == NULL) {
                continue;
            }
            thread->have_regs = fread(&thread->regs, 1, sizeof(thread->regs), stream) == sizeof(thread->regs);
            fclose(stream);
        } else if (strstr(entry->d_name, ".fpregs.bin") != NULL) {
            FILE *stream;
            if (parse_thread_tid_filename(entry->d_name, ".fpregs.bin", &tid) != 0) {
                continue;
            }
            thread = find_or_add_thread(archive, tid);
            if (thread == NULL) {
                closedir(dir);
                return -1;
            }
            if (twopls_join_path(path, sizeof(path), threads_dir, entry->d_name) != 0) {
                continue;
            }
            stream = fopen(path, "rb");
            if (stream == NULL) {
                continue;
            }
            thread->have_fpregs = fread(&thread->fpregs, 1, sizeof(thread->fpregs), stream) == sizeof(thread->fpregs);
            fclose(stream);
        } else if (strstr(entry->d_name, ".status.txt") != NULL) {
            if (parse_thread_tid_filename(entry->d_name, ".status.txt", &tid) != 0) {
                continue;
            }
            thread = find_or_add_thread(archive, tid);
            if (thread == NULL) {
                closedir(dir);
                return -1;
            }
            if (twopls_join_path(path, sizeof(path), threads_dir, entry->d_name) == 0) {
                parse_thread_status_file(thread, path);
            }
        } else if (strstr(entry->d_name, ".meta.txt") != NULL) {
            if (parse_thread_tid_filename(entry->d_name, ".meta.txt", &tid) != 0) {
                continue;
            }
            thread = find_or_add_thread(archive, tid);
            if (thread == NULL) {
                closedir(dir);
                return -1;
            }
            if (twopls_join_path(path, sizeof(path), threads_dir, entry->d_name) == 0) {
                parse_thread_meta_file(thread, path);
            }
        }
    }

    closedir(dir);
    if (archive->loaded_threads > 0) {
        qsort(archive->threads, archive->loaded_threads, sizeof(*archive->threads), cmp_restore_thread);
    }
    rc = archive->loaded_threads > 0 ? 0 : -1;
    return rc;
}

static struct restore_thread *find_thread_by_tid(struct restore_archive *archive, pid_t tid) {
    for (size_t i = 0; i < archive->loaded_threads; ++i) {
        if (archive->threads[i].tid == tid) {
            return &archive->threads[i];
        }
    }
    return NULL;
}

static struct restore_thread *leader_thread(struct restore_archive *archive) {
    struct restore_thread *leader = NULL;

    if (archive->pid > 0) {
        leader = find_thread_by_tid(archive, archive->pid);
    }
    if (leader == NULL && archive->loaded_threads > 0) {
        leader = &archive->threads[0];
    }
    return leader;
}

static int parse_regions(struct restore_archive *archive) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    char line[8192];

    if (twopls_join_path(path, sizeof(path), archive->root, "regions.tsv") != 0) {
        return -1;
    }

    stream = fopen(path, "r");
    if (stream == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        struct restore_region region = {0};
        char *fields[8] = {0};
        char *cursor = line;
        size_t field_count = 0;
        struct restore_region *items;

        while (field_count < 8 && cursor != NULL) {
            fields[field_count++] = cursor;
            cursor = strchr(cursor, '\t');
            if (cursor != NULL) {
                *cursor = '\0';
                cursor += 1;
            }
        }

        if (field_count != 8) {
            continue;
        }

        fields[7][strcspn(fields[7], "\r\n")] = '\0';
        region.index = (size_t) strtoull(fields[0], NULL, 10);
        region.start = strtoull(fields[1], NULL, 0);
        region.end = strtoull(fields[2], NULL, 0);
        snprintf(region.perms, sizeof(region.perms), "%s", fields[3]);
        region.offset = strtoull(fields[4], NULL, 0);
        snprintf(region.dev, sizeof(region.dev), "%s", fields[5]);
        region.inode = strtoul(fields[6], NULL, 10);
        if (strcmp(fields[7], "-") != 0) {
            snprintf(region.path, sizeof(region.path), "%s", fields[7]);
        }

        {
            char rel_path[64];
            snprintf(rel_path, sizeof(rel_path), "regions/%04zu.bin", region.index);
            if (twopls_join_path(region.data_path, sizeof(region.data_path), archive->root, rel_path) == 0 &&
                access(region.data_path, R_OK) == 0) {
                region.has_data = true;
            }
        }

        items = realloc(archive->regions, sizeof(*items) * (archive->region_count + 1));
        if (items == NULL) {
            fclose(stream);
            return -1;
        }
        archive->regions = items;
        archive->regions[archive->region_count++] = region;
    }

    fclose(stream);
    return 0;
}

static int append_epoll_watch(struct restore_fd *fd, int tfd, uint32_t events, uint64_t data) {
    struct restore_epoll_watch *items =
        realloc(fd->epoll_watches, sizeof(*items) * (fd->epoll_watch_count + 1u));
    if (items == NULL) {
        return -1;
    }
    fd->epoll_watches = items;
    fd->epoll_watches[fd->epoll_watch_count].tfd = tfd;
    fd->epoll_watches[fd->epoll_watch_count].events = events;
    fd->epoll_watches[fd->epoll_watch_count].data = data;
    fd->epoll_watch_count += 1u;
    return 0;
}

static void parse_fdinfo(struct restore_fd *fd, const char *path) {
    FILE *stream = fopen(path, "r");
    char line[512];

    if (stream == NULL) {
        return;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        if (strncmp(line, "pos:", 4) == 0) {
            fd->pos = strtoll(line + 4, NULL, 10);
            fd->have_pos = true;
        } else if (strncmp(line, "flags:", 6) == 0) {
            fd->flags = strtoul(line + 6, NULL, 8);
            fd->have_flags = true;
        } else if (strncmp(line, "eventfd-count:", 14) == 0) {
            fd->eventfd_count = strtoull(line + 14, NULL, 10);
            fd->have_eventfd_count = true;
        } else if (strncmp(line, "eventfd-semaphore:", 18) == 0) {
            fd->eventfd_semaphore = strtoul(line + 18, NULL, 10) != 0;
        } else if (strncmp(line, "tfd:", 4) == 0) {
            int tfd = -1;
            unsigned long long events = 0;
            unsigned long long data = 0;
            if (sscanf(line, "tfd:%d events:%llx data:%llx", &tfd, &events, &data) == 3) {
                (void) append_epoll_watch(fd, tfd, (uint32_t) events, (uint64_t) data);
            }
        }
    }

    fclose(stream);
}

static int parse_fds(struct restore_archive *archive) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    char line[8192];

    if (twopls_join_path(path, sizeof(path), archive->root, "fds.tsv") != 0) {
        return -1;
    }

    stream = fopen(path, "r");
    if (stream == NULL) {
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        char *fd_text;
        char *kind;
        char *target;
        struct restore_fd fd = {0};
        struct restore_fd *items;
        char info_rel[64];
        char info_path[TWOPLS_MAX_PATH];

        fd_text = strtok(line, "\t");
        kind = strtok(NULL, "\t");
        target = strtok(NULL, "\n");
        if (fd_text == NULL || kind == NULL || target == NULL) {
            continue;
        }

        fd.fd = (int) strtol(fd_text, NULL, 10);
        snprintf(fd.kind, sizeof(fd.kind), "%s", kind);
        snprintf(fd.target, sizeof(fd.target), "%s", target);

        snprintf(info_rel, sizeof(info_rel), "fdinfo/%d.txt", fd.fd);
        if (twopls_join_path(info_path, sizeof(info_path), archive->root, info_rel) == 0) {
            parse_fdinfo(&fd, info_path);
        }
        snprintf(info_rel, sizeof(info_rel), "fdpayload/%d.bin", fd.fd);
        if (twopls_join_path(fd.payload_path, sizeof(fd.payload_path), archive->root, info_rel) == 0 &&
            access(fd.payload_path, R_OK) == 0) {
            fd.has_payload = true;
        } else {
            fd.payload_path[0] = '\0';
        }

        items = realloc(archive->fds, sizeof(*items) * (archive->fd_count + 1));
        if (items == NULL) {
            fclose(stream);
            return -1;
        }
        archive->fds = items;
        archive->fds[archive->fd_count++] = fd;
    }

    fclose(stream);
    return 0;
}

static int parse_relay_map(struct restore_archive *archive) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    char line[2048];

    if (twopls_join_path(path, sizeof(path), archive->root, "relay.map") != 0) {
        return -1;
    }
    stream = fopen(path, "r");
    if (stream == NULL) {
        if (errno == ENOENT) {
            return 0;
        }
        return -1;
    }

    while (fgets(line, sizeof(line), stream) != NULL) {
        char *fd_text = strtok(line, "\t");
        char *session_id = strtok(NULL, "\t");
        char *host = strtok(NULL, "\t");
        char *service = strtok(NULL, "\n");
        struct restore_relay_mapping mapping = {0};
        struct restore_relay_mapping *items;

        if (fd_text == NULL || session_id == NULL || host == NULL || service == NULL) {
            continue;
        }

        mapping.fd = (int) strtol(fd_text, NULL, 10);
        snprintf(mapping.session_id, sizeof(mapping.session_id), "%s", session_id);
        snprintf(mapping.host, sizeof(mapping.host), "%s", host);
        snprintf(mapping.service, sizeof(mapping.service), "%s", service);

        items = realloc(archive->relay_mappings, sizeof(*items) * (archive->relay_mapping_count + 1));
        if (items == NULL) {
            fclose(stream);
            return -1;
        }
        archive->relay_mappings = items;
        archive->relay_mappings[archive->relay_mapping_count++] = mapping;
    }

    fclose(stream);
    return 0;
}

static bool region_contains(const struct restore_region *region, uint64_t addr, uint64_t length) {
    return !(addr + length <= region->start || addr >= region->end);
}

static uint64_t choose_scratch_base(const struct restore_archive *archive, size_t page_size) {
    uint64_t candidates[] = {
        0x600000000000ull,
        0x5f0000000000ull,
        0x5e0000000000ull,
        0x580000000000ull,
    };

    for (size_t i = 0; i < TWOPLS_ARRAY_LEN(candidates); ++i) {
        bool overlap = false;
        for (size_t j = 0; j < archive->region_count; ++j) {
            if (region_contains(&archive->regions[j], candidates[i], page_size * 2u)) {
                overlap = true;
                break;
            }
        }
        if (!overlap) {
            return candidates[i];
        }
    }
    return 0;
}

static int wait_for_stop_signal(pid_t pid, int signal_number) {
    int status = 0;

    if (waitpid(pid, &status, __WALL) < 0) {
        return -1;
    }
    if (!WIFSTOPPED(status) || WSTOPSIG(status) != signal_number) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

static int wait_for_sigtrap(pid_t pid) {
    return wait_for_stop_signal(pid, SIGTRAP);
}

static int write_child_mem(int mem_fd, uint64_t remote_addr, const void *buf, size_t len) {
    const char *cursor = buf;
    size_t remaining = len;

    while (remaining > 0) {
        ssize_t rc = pwrite(mem_fd, cursor, remaining, (off_t) remote_addr);
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        cursor += rc;
        remote_addr += (uint64_t) rc;
        remaining -= (size_t) rc;
    }

    return 0;
}

static long remote_syscall_bootstrap(pid_t pid,
                                     int mem_fd,
                                     struct user_regs_struct *saved_regs,
                                     long nr,
                                     long a1,
                                     long a2,
                                     long a3,
                                     long a4,
                                     long a5,
                                     long a6) {
    unsigned char original[3];
    const unsigned char trampoline[3] = {0x0f, 0x05, 0xcc};
    struct user_regs_struct regs;
    long result;

    if (ptrace(PTRACE_GETREGS, pid, NULL, saved_regs) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "bootstrap getregs failed: %s", strerror(errno));
        return -1;
    }
    if (pread(mem_fd, original, sizeof(original), (off_t) saved_regs->rip) != (ssize_t) sizeof(original)) {
        twopls_log(TWOPLS_LOG_WARN, "bootstrap read rip bytes failed at 0x%llx: %s",
                   (unsigned long long) saved_regs->rip, strerror(errno));
        return -1;
    }
    if (write_child_mem(mem_fd, saved_regs->rip, trampoline, sizeof(trampoline)) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "bootstrap patch rip failed at 0x%llx: %s",
                   (unsigned long long) saved_regs->rip, strerror(errno));
        return -1;
    }

    regs = *saved_regs;
    regs.rax = (unsigned long long) nr;
    regs.rdi = (unsigned long long) a1;
    regs.rsi = (unsigned long long) a2;
    regs.rdx = (unsigned long long) a3;
    regs.r10 = (unsigned long long) a4;
    regs.r8 = (unsigned long long) a5;
    regs.r9 = (unsigned long long) a6;

    if (ptrace(PTRACE_SETREGS, pid, NULL, &regs) != 0 ||
        ptrace(PTRACE_CONT, pid, NULL, NULL) != 0 ||
        wait_for_sigtrap(pid) != 0 ||
        ptrace(PTRACE_GETREGS, pid, NULL, &regs) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "bootstrap remote syscall control path failed: %s", strerror(errno));
        write_child_mem(mem_fd, saved_regs->rip, original, sizeof(original));
        ptrace(PTRACE_SETREGS, pid, NULL, saved_regs);
        return -1;
    }

    result = (long) regs.rax;
    if (write_child_mem(mem_fd, saved_regs->rip, original, sizeof(original)) != 0 ||
        ptrace(PTRACE_SETREGS, pid, NULL, saved_regs) != 0) {
        return -1;
    }

    return result;
}

static long remote_syscall(struct remote_ctx *ctx, long nr, long a1, long a2, long a3, long a4, long a5, long a6) {
    struct user_regs_struct regs = ctx->base_regs;

    regs.rax = (unsigned long long) nr;
    regs.rdi = (unsigned long long) a1;
    regs.rsi = (unsigned long long) a2;
    regs.rdx = (unsigned long long) a3;
    regs.r10 = (unsigned long long) a4;
    regs.r8 = (unsigned long long) a5;
    regs.r9 = (unsigned long long) a6;

    if (ptrace(PTRACE_SETREGS, ctx->pid, NULL, &regs) != 0 ||
        ptrace(PTRACE_CONT, ctx->pid, NULL, NULL) != 0 ||
        wait_for_sigtrap(ctx->pid) != 0 ||
        ptrace(PTRACE_GETREGS, ctx->pid, NULL, &regs) != 0) {
        return -1;
    }

    return (long) regs.rax;
}

static int remote_syscall_checked(struct remote_ctx *ctx, long nr, long a1, long a2, long a3, long a4, long a5, long a6, long *result_out) {
    long rc = remote_syscall(ctx, nr, a1, a2, a3, a4, a5, a6);
    if (rc < 0 && rc >= -4095) {
        errno = (int) -rc;
        return -1;
    }
    *result_out = rc;
    return 0;
}

static int remote_syscall_checked_tid(struct remote_ctx *ctx,
                                      pid_t tid,
                                      long nr,
                                      long a1,
                                      long a2,
                                      long a3,
                                      long a4,
                                      long a5,
                                      long a6,
                                      long *result_out) {
    struct user_regs_struct saved_regs;
    struct user_regs_struct regs;
    long rc;

    if (ptrace(PTRACE_GETREGS, tid, NULL, &saved_regs) != 0) {
        return -1;
    }

    regs = saved_regs;
    regs.rip = (unsigned long long) ctx->scratch_code;
    regs.rsp = (unsigned long long) (ctx->scratch_stack + ctx->page_size - 0x80u);
    regs.rax = (unsigned long long) nr;
    regs.rdi = (unsigned long long) a1;
    regs.rsi = (unsigned long long) a2;
    regs.rdx = (unsigned long long) a3;
    regs.r10 = (unsigned long long) a4;
    regs.r8 = (unsigned long long) a5;
    regs.r9 = (unsigned long long) a6;

    if (ptrace(PTRACE_SETREGS, tid, NULL, &regs) != 0 ||
        ptrace(PTRACE_CONT, tid, NULL, NULL) != 0 ||
        wait_for_sigtrap(tid) != 0 ||
        ptrace(PTRACE_GETREGS, tid, NULL, &regs) != 0) {
        int saved_errno = errno;
        (void) ptrace(PTRACE_SETREGS, tid, NULL, &saved_regs);
        errno = saved_errno;
        return -1;
    }

    rc = (long) regs.rax;
    if (ptrace(PTRACE_SETREGS, tid, NULL, &saved_regs) != 0) {
        return -1;
    }
    if (rc < 0 && rc >= -4095) {
        errno = (int) -rc;
        return -1;
    }

    *result_out = rc;
    return 0;
}

static int start_vessel(const struct restore_archive *archive, struct remote_ctx *ctx) {
    pid_t child;
    struct user_regs_struct saved_regs;
    uint64_t scratch_base;
    long code_addr;
    long stack_addr;
    char mem_path[TWOPLS_MAX_PATH];
    const unsigned char trampoline[3] = {0x0f, 0x05, 0xcc};
    int status = 0;

    memset(ctx, 0, sizeof(*ctx));
    ctx->mem_fd = -1;
    ctx->page_size = (size_t) sysconf(_SC_PAGESIZE);
    scratch_base = choose_scratch_base(archive, ctx->page_size);
    if (scratch_base == 0) {
        errno = ENOMEM;
        return -1;
    }

    child = fork();
    if (child < 0) {
        return -1;
    }
    if (child == 0) {
        if (ptrace(PTRACE_TRACEME, 0, NULL, NULL) != 0) {
            _exit(127);
        }
        raise(SIGSTOP);
        pause();
        _exit(0);
    }

    if (waitpid(child, &status, 0) < 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return -1;
    }
    if (!WIFSTOPPED(status)) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        errno = EPROTO;
        return -1;
    }
    if (ptrace(PTRACE_SETOPTIONS, child, NULL, (void *) (uintptr_t) PTRACE_O_TRACECLONE) != 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return -1;
    }
    ctx->pid = child;
    twopls_log(TWOPLS_LOG_INFO, "restore child %ld stopped with signal %d", (long) child, WSTOPSIG(status));

    snprintf(mem_path, sizeof(mem_path), "/proc/%ld/mem", (long) child);
    ctx->mem_fd = open(mem_path, O_RDWR);
    if (ctx->mem_fd < 0) {
        twopls_log(TWOPLS_LOG_WARN, "failed to open %s: %s", mem_path, strerror(errno));
        goto fail;
    }

    {
        long probe = remote_syscall_bootstrap(child, ctx->mem_fd, &saved_regs, SYS_getpid, 0, 0, 0, 0, 0, 0);
        if (probe < 0 && probe >= -4095) {
            errno = (int) -probe;
            twopls_log(TWOPLS_LOG_WARN, "bootstrap getpid probe failed: %s", strerror(errno));
            goto fail;
        }
        twopls_log(TWOPLS_LOG_INFO, "bootstrap getpid probe returned %ld", probe);
    }

    code_addr = remote_syscall_bootstrap(child, ctx->mem_fd, &saved_regs, SYS_mmap,
                                         (long) scratch_base,
                                         (long) ctx->page_size,
                                         PROT_READ | PROT_WRITE | PROT_EXEC,
                                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                                         -1,
                                         0);
    if (code_addr < 0 && code_addr >= -4095) {
        errno = (int) -code_addr;
        twopls_log(TWOPLS_LOG_WARN, "bootstrap mmap for scratch code failed: %s", strerror(errno));
        goto fail;
    }
    twopls_log(TWOPLS_LOG_INFO, "scratch code mapped at 0x%lx", code_addr);

    stack_addr = remote_syscall_bootstrap(child, ctx->mem_fd, &saved_regs, SYS_mmap,
                                          (long) (scratch_base + ctx->page_size),
                                          (long) ctx->page_size,
                                          PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                                           -1,
                                           0);
    if (stack_addr < 0 && stack_addr >= -4095) {
        errno = (int) -stack_addr;
        twopls_log(TWOPLS_LOG_WARN, "bootstrap mmap for scratch stack failed: %s", strerror(errno));
        goto fail;
    }
    twopls_log(TWOPLS_LOG_INFO, "scratch stack mapped at 0x%lx", stack_addr);

    if (write_child_mem(ctx->mem_fd, (uint64_t) code_addr, trampoline, sizeof(trampoline)) != 0) {
        goto fail;
    }

    ctx->pid = child;
    ctx->scratch_code = (uint64_t) code_addr;
    ctx->scratch_stack = (uint64_t) stack_addr;
    ctx->base_regs = saved_regs;
    ctx->base_regs.rip = (unsigned long long) ctx->scratch_code;
    ctx->base_regs.rsp = (unsigned long long) (ctx->scratch_stack + ctx->page_size - 0x80u);
    return 0;

fail:
    {
        int saved_errno = errno;
        if (ctx->mem_fd >= 0) {
            close(ctx->mem_fd);
            ctx->mem_fd = -1;
        }
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        ctx->pid = 0;
        errno = saved_errno;
    }
    return -1;
}

static bool region_is_anonymous(const struct restore_region *region) {
    return region->path[0] == '\0' ||
           region->path[0] == '[' ||
           strstr(region->path, "(deleted)") != NULL;
}

static int region_prot_flags(const struct restore_region *region) {
    int prot = 0;
    if (region->perms[0] == 'r') {
        prot |= PROT_READ;
    }
    if (region->perms[1] == 'w') {
        prot |= PROT_WRITE;
    }
    if (region->perms[2] == 'x') {
        prot |= PROT_EXEC;
    }
    return prot;
}

static int region_mmap_flags(const struct restore_region *region) {
    int flags = MAP_FIXED;
    if (region->perms[3] == 's') {
        flags |= MAP_SHARED;
    } else {
        flags |= MAP_PRIVATE;
    }
    if (region_is_anonymous(region)) {
        flags |= MAP_ANONYMOUS;
    }
    return flags;
}

static int remote_write_string(struct remote_ctx *ctx, uint64_t remote_addr, const char *text) {
    size_t len = strlen(text) + 1u;

    if (remote_addr >= ctx->scratch_code && remote_addr < ctx->scratch_code + ctx->page_size) {
        size_t offset = (size_t) (remote_addr - ctx->scratch_code);
        if (len > ctx->page_size - offset) {
            errno = ENAMETOOLONG;
            return -1;
        }
    }

    return write_child_mem(ctx->mem_fd, remote_addr, text, len);
}

static int remote_open_path(struct remote_ctx *ctx, const char *path, int flags, mode_t mode, long *fd_out) {
    long remote_fd;
    uint64_t str_addr = ctx->scratch_code + 0x100u;

    if (remote_write_string(ctx, str_addr, path) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "remote path staging failed for %s: %s", path, strerror(errno));
        return -1;
    }
    if (remote_syscall_checked(ctx, SYS_openat, AT_FDCWD, (long) str_addr, flags, mode, 0, 0, &remote_fd) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "remote open failed for %s: %s", path, strerror(errno));
        return -1;
    }
    *fd_out = remote_fd;
    return 0;
}

static const struct restore_relay_mapping *find_relay_mapping(const struct restore_archive *archive, int fd) {
    for (size_t i = 0; i < archive->relay_mapping_count; ++i) {
        if (archive->relay_mappings[i].fd == fd) {
            return &archive->relay_mappings[i];
        }
    }
    return NULL;
}

static int resolve_socket_address(const char *endpoint, struct sockaddr_storage *addr, socklen_t *addr_len) {
    char host[256];
    uint16_t port = 0;
    char service[16];
    struct addrinfo hints = {0};
    struct addrinfo *addresses = NULL;
    int rc;

    if (twopls_parse_host_port(endpoint, host, sizeof(host), &port) != 0) {
        return -1;
    }
    snprintf(service, sizeof(service), "%u", (unsigned) port);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    rc = getaddrinfo(host, service, &hints, &addresses);
    if (rc != 0) {
        errno = EINVAL;
        return -1;
    }

    memcpy(addr, addresses->ai_addr, addresses->ai_addrlen);
    *addr_len = (socklen_t) addresses->ai_addrlen;
    freeaddrinfo(addresses);
    return 0;
}

static int remote_resume_relay_socket(struct remote_ctx *ctx,
                                      const char *relay_endpoint,
                                      const struct restore_relay_mapping *mapping,
                                      int target_fd) {
    struct sockaddr_storage relay_addr = {0};
    socklen_t relay_len = 0;
    struct twopls_relay_header header = {0};
    unsigned char reply = 1;
    uint64_t addr_buf = ctx->scratch_code + 0x100u;
    uint64_t header_buf = ctx->scratch_code + 0x300u;
    uint64_t reply_buf = ctx->scratch_code + 0x380u;
    long sock_fd = -1;
    long ignored = 0;

    if (resolve_socket_address(relay_endpoint, &relay_addr, &relay_len) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "failed to resolve relay endpoint %s: %s", relay_endpoint, strerror(errno));
        return -1;
    }

    if (remote_syscall_checked(ctx, SYS_socket, relay_addr.ss_family, SOCK_STREAM, 0, 0, 0, 0, &sock_fd) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "remote socket() for relay failed: %s", strerror(errno));
        return -1;
    }
    if (write_child_mem(ctx->mem_fd, addr_buf, &relay_addr, relay_len) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "failed to write relay sockaddr into child: %s", strerror(errno));
        return -1;
    }
    if (remote_syscall_checked(ctx, SYS_connect, sock_fd, (long) addr_buf, relay_len, 0, 0, 0, &ignored) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "remote connect() to relay failed for session %s: %s", mapping->session_id, strerror(errno));
        return -1;
    }

    memset(&header, 0, sizeof(header));
    memcpy(header.magic, "2PLSRLY", 7);
    header.version = TWOPLS_RELAY_PROTOCOL_VERSION;
    header.mode = TWOPLS_RELAY_MODE_RESUME;
    header.family_be = htons((uint16_t) relay_addr.ss_family);
    header.addr_len_be = htons((uint16_t) relay_len);
    memcpy(header.session_id, mapping->session_id, TWOPLS_RELAY_SESSION_ID_LEN);

    if (write_child_mem(ctx->mem_fd, header_buf, &header, sizeof(header)) != 0 ||
        write_child_mem(ctx->mem_fd, addr_buf, &relay_addr, relay_len) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "failed to stage relay resume handshake for session %s: %s", mapping->session_id, strerror(errno));
        return -1;
    }
    if (remote_syscall_checked(ctx, SYS_write, sock_fd, (long) header_buf, sizeof(header), 0, 0, 0, &ignored) != 0 ||
        remote_syscall_checked(ctx, SYS_write, sock_fd, (long) addr_buf, relay_len, 0, 0, 0, &ignored) != 0 ||
        remote_syscall_checked(ctx, SYS_read, sock_fd, (long) reply_buf, 1, 0, 0, 0, &ignored) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "relay resume I/O failed for session %s: %s", mapping->session_id, strerror(errno));
        return -1;
    }
    if (pread(ctx->mem_fd, &reply, sizeof(reply), (off_t) reply_buf) != (ssize_t) sizeof(reply) || reply != 0) {
        twopls_log(TWOPLS_LOG_WARN, "relay resume reply rejected for session %s", mapping->session_id);
        errno = ECONNRESET;
        return -1;
    }
    if (sock_fd != target_fd) {
        if (remote_syscall_checked(ctx, SYS_dup2, sock_fd, target_fd, 0, 0, 0, 0, &ignored) != 0 ||
            remote_syscall_checked(ctx, SYS_close, sock_fd, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }
    return 0;
}

static int remote_restore_eventfd(struct remote_ctx *ctx, const struct restore_fd *fd) {
    long event_fd = -1;
    long ignored = 0;
    int flags = 0;

    if (fd->have_flags) {
        if ((fd->flags & O_NONBLOCK) != 0) {
            flags |= EFD_NONBLOCK;
        }
        if ((fd->flags & O_CLOEXEC) != 0) {
            flags |= EFD_CLOEXEC;
        }
    }
    if (fd->eventfd_semaphore) {
        flags |= EFD_SEMAPHORE;
    }

    if (remote_syscall_checked(ctx, SYS_eventfd2, 0, flags, 0, 0, 0, 0, &event_fd) != 0) {
        return -1;
    }
    if (fd->have_eventfd_count && fd->eventfd_count != 0) {
        uint64_t count = (uint64_t) fd->eventfd_count;
        uint64_t count_addr = ctx->scratch_code + 0x880u;
        if (write_child_mem(ctx->mem_fd, count_addr, &count, sizeof(count)) != 0 ||
            remote_syscall_checked(ctx, SYS_write, event_fd, (long) count_addr, sizeof(count), 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }
    if (event_fd != fd->fd) {
        if (remote_syscall_checked(ctx, SYS_dup2, event_fd, fd->fd, 0, 0, 0, 0, &ignored) != 0 ||
            remote_syscall_checked(ctx, SYS_close, event_fd, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }
    return 0;
}

static int remote_restore_epoll(struct remote_ctx *ctx, const struct restore_fd *fd) {
    long epoll_fd = -1;
    long ignored = 0;
    int flags = 0;

    if (fd->have_flags && (fd->flags & O_CLOEXEC) != 0) {
        flags |= EPOLL_CLOEXEC;
    }

    if (remote_syscall_checked(ctx, SYS_epoll_create1, flags, 0, 0, 0, 0, 0, &epoll_fd) != 0) {
        return -1;
    }

    for (size_t i = 0; i < fd->epoll_watch_count; ++i) {
        struct epoll_event event = {
            .events = fd->epoll_watches[i].events & ~(uint32_t) (EPOLLERR | EPOLLHUP),
        };
        uint64_t event_addr = ctx->scratch_code + 0x900u;

        event.data.u64 = fd->epoll_watches[i].data;
        if (write_child_mem(ctx->mem_fd, event_addr, &event, sizeof(event)) != 0 ||
            remote_syscall_checked(ctx, SYS_epoll_ctl, epoll_fd, EPOLL_CTL_ADD,
                                   fd->epoll_watches[i].tfd, (long) event_addr, 0, 0, &ignored) != 0) {
            return -1;
        }
    }

    if (epoll_fd != fd->fd) {
        if (remote_syscall_checked(ctx, SYS_dup2, epoll_fd, fd->fd, 0, 0, 0, 0, &ignored) != 0 ||
            remote_syscall_checked(ctx, SYS_close, epoll_fd, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }
    return 0;
}

static void derive_memfd_name(const struct restore_fd *fd, char *name, size_t name_size) {
    const char *source = fd->target;
    const char *start = source;
    const char *end = NULL;

    if (strncmp(source, "memfd:", 6) == 0) {
        start = source + 6;
        end = strstr(start, " (deleted)");
        if (end == NULL) {
            end = start + strlen(start);
        }
    } else {
        const char *slash = strrchr(source, '/');
        start = slash != NULL ? slash + 1 : source;
        end = strstr(start, " (deleted)");
        if (end == NULL) {
            end = start + strlen(start);
        }
    }

    if (end <= start) {
        snprintf(name, name_size, "2pls-fd-%d", fd->fd);
        return;
    }
    snprintf(name, name_size, "%.*s", (int) (end - start), start);
}

static int remote_write_fd_payload(struct remote_ctx *ctx, long remote_fd, const char *payload_path) {
    int host_fd = open(payload_path, O_RDONLY);
    char buffer[2048];
    uint64_t remote_buf = ctx->scratch_stack;
    long ignored = 0;

    if (host_fd < 0) {
        return -1;
    }

    for (;;) {
        ssize_t nread = read(host_fd, buffer, sizeof(buffer));
        if (nread == 0) {
            break;
        }
        if (nread < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(host_fd);
            return -1;
        }
        if (write_child_mem(ctx->mem_fd, remote_buf, buffer, (size_t) nread) != 0 ||
            remote_syscall_checked(ctx, SYS_write, remote_fd, (long) remote_buf, nread, 0, 0, 0, &ignored) != 0) {
            close(host_fd);
            return -1;
        }
    }

    close(host_fd);
    return 0;
}

static int remote_restore_payload_fd(struct remote_ctx *ctx, const struct restore_fd *fd) {
    char name[128];
    uint64_t name_addr = ctx->scratch_code + 0xb00u;
    long memfd = -1;
    long ignored = 0;
    unsigned flags = 0;

    if (!fd->has_payload) {
        errno = ENOTSUP;
        return -1;
    }

    if (fd->have_flags && (fd->flags & O_CLOEXEC) != 0) {
        flags |= MFD_CLOEXEC;
    }

    derive_memfd_name(fd, name, sizeof(name));
    if (remote_write_string(ctx, name_addr, name) != 0 ||
        remote_syscall_checked(ctx, SYS_memfd_create, (long) name_addr, flags, 0, 0, 0, 0, &memfd) != 0 ||
        remote_write_fd_payload(ctx, memfd, fd->payload_path) != 0) {
        return -1;
    }

    if (fd->have_pos &&
        remote_syscall_checked(ctx, SYS_lseek, memfd, fd->pos, SEEK_SET, 0, 0, 0, &ignored) != 0) {
        return -1;
    }
    if (memfd != fd->fd) {
        if (remote_syscall_checked(ctx, SYS_dup2, memfd, fd->fd, 0, 0, 0, 0, &ignored) != 0 ||
            remote_syscall_checked(ctx, SYS_close, memfd, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }
    return 0;
}

static int restore_fd_entry(struct remote_ctx *ctx,
                            const struct restore_archive *archive,
                            const char *relay_endpoint,
                            const struct restore_fd *fd) {
    long opened_fd = -1;
    bool keep_existing = false;

    if (strcmp(fd->kind, "socket") == 0) {
        const struct restore_relay_mapping *mapping = find_relay_mapping(archive, fd->fd);
        if (relay_endpoint == NULL || mapping == NULL) {
            errno = ENOTSUP;
            return -1;
        }
        return remote_resume_relay_socket(ctx, relay_endpoint, mapping, fd->fd);
    }
    if (strcmp(fd->kind, "memfd") == 0 || strstr(fd->target, "(deleted)") != NULL) {
        return remote_restore_payload_fd(ctx, fd);
    }

    if (strcmp(fd->kind, "pipe") == 0 ||
        strcmp(fd->kind, "anon_inode") == 0 ||
        strcmp(fd->kind, "signalfd") == 0 ||
        strcmp(fd->kind, "timerfd") == 0) {
        errno = ENOTSUP;
        return -1;
    }
    if (strcmp(fd->kind, "eventfd") == 0) {
        return remote_restore_eventfd(ctx, fd);
    }
    if (strcmp(fd->kind, "eventpoll") == 0) {
        return 0;
    }

    if (fd->fd >= 0 && fd->fd <= 2 && (strcmp(fd->kind, "tty") == 0 || strcmp(fd->kind, "regular") == 0 || strcmp(fd->kind, "unknown") == 0)) {
        keep_existing = true;
    }

    if (!keep_existing || access(fd->target, F_OK) == 0) {
        int open_flags = fd->have_flags ? (int) fd->flags : O_RDONLY;
        if (remote_open_path(ctx, fd->target, open_flags, 0644, &opened_fd) != 0) {
            if (!keep_existing) {
                return -1;
            }
        }
    }

    if (opened_fd >= 0 && opened_fd != fd->fd) {
        long ignored = 0;
        if (remote_syscall_checked(ctx, SYS_dup2, opened_fd, fd->fd, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
        if (remote_syscall_checked(ctx, SYS_close, opened_fd, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }

    if (fd->have_pos && opened_fd >= 0 &&
        (strcmp(fd->kind, "regular") == 0 || strcmp(fd->kind, "directory") == 0) &&
        strncmp(fd->target, "/dev/", 5) != 0) {
        long ignored = 0;
        if (remote_syscall_checked(ctx, SYS_lseek, fd->fd, fd->pos, SEEK_SET, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }

    return 0;
}

static int restore_fds(struct remote_ctx *ctx, const struct restore_archive *archive, const char *relay_endpoint) {
    for (size_t i = 0; i < archive->fd_count; ++i) {
        if (strcmp(archive->fds[i].kind, "eventpoll") == 0) {
            continue;
        }
        if (restore_fd_entry(ctx, archive, relay_endpoint, &archive->fds[i]) != 0) {
            twopls_log(TWOPLS_LOG_ERROR, "restore does not support fd %d (%s -> %s): %s",
                       archive->fds[i].fd, archive->fds[i].kind, archive->fds[i].target, strerror(errno));
            return -1;
        }
    }

    for (size_t i = 0; i < archive->fd_count; ++i) {
        if (strcmp(archive->fds[i].kind, "eventpoll") != 0) {
            continue;
        }
        if (remote_restore_epoll(ctx, &archive->fds[i]) != 0) {
            twopls_log(TWOPLS_LOG_ERROR, "restore does not support fd %d (%s -> %s): %s",
                       archive->fds[i].fd, archive->fds[i].kind, archive->fds[i].target, strerror(errno));
            return -1;
        }
    }
    return 0;
}

static int restore_regions(struct remote_ctx *ctx, const struct restore_archive *archive) {
    for (size_t i = 0; i < archive->region_count; ++i) {
        const struct restore_region *region = &archive->regions[i];
        uint64_t size = region->end > region->start ? region->end - region->start : 0;
        int prot = region_prot_flags(region);
        int flags = region_mmap_flags(region);
        bool anonymous = region_is_anonymous(region);
        long map_fd = -1;
        long map_offset = anonymous ? 0 : (long) region->offset;
        long ignored = 0;

        if (size == 0 ||
            strstr(region->path, "[vsyscall]") != NULL ||
            strstr(region->path, "[vvar") != NULL) {
            continue;
        }

        if (!anonymous && region->perms[3] == 's' && strchr(region->perms, 'w') != NULL) {
            errno = ENOTSUP;
            twopls_log(TWOPLS_LOG_ERROR,
                       "restore does not support writable shared mapping %s",
                       region->path);
            return -1;
        }

        if (!anonymous) {
            int open_flags = (flags & MAP_SHARED) && (prot & PROT_WRITE) ? O_RDWR : O_RDONLY;
            if (remote_open_path(ctx, region->path, open_flags, 0, &map_fd) != 0) {
                twopls_log(TWOPLS_LOG_ERROR, "failed to open mapping %s: %s", region->path, strerror(errno));
                return -1;
            }
        }

        if (remote_syscall_checked(ctx, SYS_mmap,
                                   (long) region->start,
                                   (long) size,
                                   prot,
                                   flags,
                                    map_fd >= 0 ? map_fd : -1,
                                   map_offset,
                                   &ignored) != 0) {
            twopls_log(TWOPLS_LOG_ERROR, "failed to mmap region 0x%llx-0x%llx (%s): %s",
                       (unsigned long long) region->start,
                       (unsigned long long) region->end,
                       region->path[0] != '\0' ? region->path : "anonymous",
                       strerror(errno));
            return -1;
        }

        if (map_fd >= 0 && remote_syscall_checked(ctx, SYS_close, map_fd, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }

        if (region->has_data && !(region->perms[3] == 's' && strchr(region->perms, 'w') == NULL && !anonymous)) {
            int data_fd = open(region->data_path, O_RDONLY);
            char buffer[65536];
            uint64_t remote = region->start;

            if (data_fd < 0) {
                return -1;
            }
            for (;;) {
                ssize_t nread = read(data_fd, buffer, sizeof(buffer));
                if (nread == 0) {
                    break;
                }
                if (nread < 0) {
                    if (errno == EINTR) {
                        continue;
                    }
                    close(data_fd);
                    return -1;
                }
                if (write_child_mem(ctx->mem_fd, remote, buffer, (size_t) nread) != 0) {
                    twopls_log(TWOPLS_LOG_WARN, "failed to write region %zu at 0x%llx: %s",
                               region->index,
                               (unsigned long long) remote,
                               strerror(errno));
                    close(data_fd);
                    return -1;
                }
                remote += (uint64_t) nread;
            }
            close(data_fd);
        }

        if (strcmp(region->path, "[heap]") == 0) {
            if (remote_syscall_checked(ctx, SYS_brk, (long) region->end, 0, 0, 0, 0, 0, &ignored) != 0) {
                return -1;
            }
        }
    }

    return 0;
}

static int apply_process_metadata(struct remote_ctx *ctx, const struct restore_archive *archive) {
    long ignored = 0;

    if (archive->cwd[0] != '\0') {
        uint64_t str_addr = ctx->scratch_code + 0x400u;
        if (remote_write_string(ctx, str_addr, archive->cwd) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "remote cwd staging failed for %s: %s", archive->cwd, strerror(errno));
            return -1;
        }
        if (remote_syscall_checked(ctx, SYS_chdir, (long) str_addr, 0, 0, 0, 0, 0, &ignored) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "remote chdir failed for %s: %s", archive->cwd, strerror(errno));
            return -1;
        }
    }

    return 0;
}

static int restore_thread_kernel_state(struct remote_ctx *ctx, const struct restore_thread *thread) {
    long ignored = 0;

    if (thread->live_tid <= 0) {
        errno = EINVAL;
        return -1;
    }

    if (thread->clear_tid != 0) {
        if (remote_syscall_checked_tid(ctx, thread->live_tid, SYS_set_tid_address,
                                       (long) thread->clear_tid, 0, 0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
        {
            int tid_value = thread->live_tid;
            if (write_child_mem(ctx->mem_fd, thread->clear_tid, &tid_value, sizeof(tid_value)) != 0) {
                twopls_log(TWOPLS_LOG_WARN, "failed to seed clear_tid for thread %ld: %s",
                           (long) thread->live_tid, strerror(errno));
            }
        }
    }

    if (thread->robust_head != 0 && thread->robust_len != 0) {
        if (remote_syscall_checked_tid(ctx, thread->live_tid, SYS_set_robust_list,
                                       (long) thread->robust_head, (long) thread->robust_len,
                                       0, 0, 0, 0, &ignored) != 0) {
            return -1;
        }
    }

    if (thread->have_sigmask) {
        uint64_t sigmask_addr = ctx->scratch_code + 0x700u;
        if (write_child_mem(ctx->mem_fd, sigmask_addr, &thread->sigmask_bits, sizeof(thread->sigmask_bits)) != 0) {
            return -1;
        }
        if (remote_syscall_checked_tid(ctx, thread->live_tid, SYS_rt_sigprocmask,
                                       SIG_SETMASK, (long) sigmask_addr, 0,
                                       sizeof(thread->sigmask_bits), 0, 0, &ignored) != 0) {
            return -1;
        }
    }

    return 0;
}

static int clone_restored_thread(struct remote_ctx *ctx, const struct restore_thread *thread, pid_t *new_tid_out) {
    struct user_regs_struct regs = ctx->base_regs;
    unsigned long new_tid = 0;
    bool leader_done = false;
    bool thread_stopped = false;
    unsigned long flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_SYSVSEM | CLONE_THREAD;
    long parent_tid = 0;
    long child_tid = 0;

    if (thread->have_regs && thread->regs.fs_base != 0) {
        flags |= CLONE_SETTLS;
    }
    if (thread->clear_tid != 0) {
        flags |= CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID;
        parent_tid = (long) thread->clear_tid;
        child_tid = (long) thread->clear_tid;
    }

    regs.rax = SYS_clone;
    regs.rdi = flags;
    regs.rsi = (unsigned long long) thread->regs.rsp;
    regs.rdx = (unsigned long long) parent_tid;
    regs.r10 = (unsigned long long) child_tid;
    regs.r8 = (unsigned long long) thread->regs.fs_base;
    regs.r9 = 0;

    if (ptrace(PTRACE_SETREGS, ctx->pid, NULL, &regs) != 0 ||
        ptrace(PTRACE_CONT, ctx->pid, NULL, NULL) != 0) {
        return -1;
    }

    while (!leader_done || !thread_stopped || new_tid == 0) {
        int status = 0;
        pid_t got = waitpid(-1, &status, __WALL);

        if (got < 0) {
            return -1;
        }

        if (got == ctx->pid &&
            WIFSTOPPED(status) &&
            ((unsigned) status >> 16) == PTRACE_EVENT_CLONE) {
            if (ptrace(PTRACE_GETEVENTMSG, ctx->pid, NULL, &new_tid) != 0 ||
                ptrace(PTRACE_CONT, ctx->pid, NULL, NULL) != 0) {
                return -1;
            }
            continue;
        }

        if (new_tid != 0 && got == (pid_t) new_tid) {
            if (!WIFSTOPPED(status)) {
                errno = EPROTO;
                return -1;
            }
            thread_stopped = true;
            continue;
        }

        if (got == ctx->pid) {
            if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGTRAP) {
                errno = EPROTO;
                return -1;
            }
            leader_done = true;
            continue;
        }

        errno = EPROTO;
        return -1;
    }

    *new_tid_out = (pid_t) new_tid;
    return 0;
}

static int restore_threads(struct remote_ctx *ctx, struct restore_archive *archive) {
    struct restore_thread *leader = leader_thread(archive);

    if (leader == NULL || !leader->have_regs) {
        errno = EINVAL;
        return -1;
    }

    leader->live_tid = ctx->pid;
    if (restore_thread_kernel_state(ctx, leader) != 0) {
        return -1;
    }

    for (size_t i = 0; i < archive->loaded_threads; ++i) {
        struct restore_thread *thread = &archive->threads[i];
        pid_t new_tid = -1;

        if (thread == leader) {
            continue;
        }
        if (!thread->have_regs) {
            errno = EINVAL;
            return -1;
        }
        if (clone_restored_thread(ctx, thread, &new_tid) != 0) {
            twopls_log(TWOPLS_LOG_ERROR, "failed to clone restored thread %ld: %s",
                       (long) thread->tid, strerror(errno));
            return -1;
        }
        thread->live_tid = new_tid;
        if (restore_thread_kernel_state(ctx, thread) != 0) {
            twopls_log(TWOPLS_LOG_ERROR, "failed to restore kernel state for thread %ld: %s",
                       (long) thread->tid, strerror(errno));
            return -1;
        }
    }

    return 0;
}

static int detach_restored_process(struct remote_ctx *ctx, const struct restore_archive *archive) {
    size_t leader_index = SIZE_MAX;

    for (size_t i = 0; i < archive->loaded_threads; ++i) {
        if (archive->threads[i].live_tid == ctx->pid || archive->threads[i].tid == archive->pid) {
            leader_index = i;
            break;
        }
    }
    if (leader_index == SIZE_MAX && archive->loaded_threads > 0) {
        leader_index = 0;
    }

    for (size_t i = 0; i < archive->loaded_threads; ++i) {
        const struct restore_thread *thread = &archive->threads[i];
        if (i == leader_index || thread->live_tid <= 0) {
            continue;
        }
        if (thread->have_fpregs && ptrace(PTRACE_SETFPREGS, thread->live_tid, NULL, &thread->fpregs) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "PTRACE_SETFPREGS failed for thread %ld: %s",
                       (long) thread->live_tid, strerror(errno));
            return -1;
        }
        if (ptrace(PTRACE_SETREGS, thread->live_tid, NULL, &thread->regs) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "PTRACE_SETREGS failed for thread %ld: %s",
                       (long) thread->live_tid, strerror(errno));
            return -1;
        }
    }

    if (leader_index < archive->loaded_threads) {
        const struct restore_thread *leader = &archive->threads[leader_index];
        if (leader->have_fpregs && ptrace(PTRACE_SETFPREGS, leader->live_tid, NULL, &leader->fpregs) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "PTRACE_SETFPREGS failed for leader: %s", strerror(errno));
            return -1;
        }
        if (ptrace(PTRACE_SETREGS, leader->live_tid, NULL, &leader->regs) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "PTRACE_SETREGS failed for leader: %s", strerror(errno));
            return -1;
        }
    }

    for (size_t i = 0; i < archive->loaded_threads; ++i) {
        const struct restore_thread *thread = &archive->threads[i];
        if (i == leader_index || thread->live_tid <= 0) {
            continue;
        }
        if (ptrace(PTRACE_DETACH, thread->live_tid, NULL, NULL) != 0) {
            twopls_log(TWOPLS_LOG_WARN, "PTRACE_DETACH failed for thread %ld: %s",
                       (long) thread->live_tid, strerror(errno));
            return -1;
        }
    }

    if (leader_index < archive->loaded_threads &&
        ptrace(PTRACE_DETACH, archive->threads[leader_index].live_tid, NULL, NULL) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "PTRACE_DETACH failed for leader: %s", strerror(errno));
        return -1;
    }
    return 0;
}

static void free_archive(struct restore_archive *archive) {
    free(archive->threads);
    for (size_t i = 0; i < archive->fd_count; ++i) {
        free(archive->fds[i].epoll_watches);
    }
    free(archive->regions);
    free(archive->fds);
    free(archive->relay_mappings);
}

static void cleanup_archive_root(const struct twopls_restore_options *options, const struct restore_archive *archive) {
    if (options != NULL &&
        !options->keep_temp &&
        archive != NULL &&
        archive->root[0] != '\0' &&
        remove_tree(archive->root) != 0) {
        twopls_log(TWOPLS_LOG_WARN, "failed to remove restore temp %s: %s", archive->root, strerror(errno));
    }
}

int twopls_restore_archive(const struct twopls_restore_options *options, pid_t *restored_pid_out) {
    struct restore_archive archive = {0};
    struct remote_ctx ctx = {0};
    const char *relay_endpoint = NULL;

    if (options == NULL || options->archive_path == NULL) {
        errno = EINVAL;
        return -1;
    }

    relay_endpoint = (options->relay_endpoint != NULL && options->relay_endpoint[0] != '\0') ?
                     options->relay_endpoint :
                     "127.0.0.1:4702";

    if (extract_archive(options->archive_path, archive.root, sizeof(archive.root)) != 0 ||
        parse_manifest(&archive) != 0 ||
        load_thread_state(&archive) != 0 ||
        parse_regions(&archive) != 0 ||
        parse_fds(&archive) != 0 ||
        parse_relay_map(&archive) != 0) {
        int saved_errno = errno;
        free_archive(&archive);
        cleanup_archive_root(options, &archive);
        errno = saved_errno;
        return -1;
    }

    if (archive.child_count > 0) {
        int saved_errno = ENOTSUP;
        free_archive(&archive);
        cleanup_archive_root(options, &archive);
        errno = saved_errno;
        return -1;
    }

    if (start_vessel(&archive, &ctx) != 0) {
        int saved_errno = errno;
        twopls_log(TWOPLS_LOG_ERROR, "restore failed while starting vessel: %s", strerror(errno));
        free_archive(&archive);
        cleanup_archive_root(options, &archive);
        errno = saved_errno;
        return -1;
    }

    twopls_log(TWOPLS_LOG_INFO, "restore vessel pid %ld ready", (long) ctx.pid);

    if (restore_fds(&ctx, &archive, relay_endpoint) != 0 ||
        restore_regions(&ctx, &archive) != 0 ||
        apply_process_metadata(&ctx, &archive) != 0 ||
        restore_threads(&ctx, &archive) != 0 ||
        detach_restored_process(&ctx, &archive) != 0) {
        int saved_errno = errno;
        twopls_log(TWOPLS_LOG_ERROR, "restore failed after vessel start: %s", strerror(saved_errno));
        if (ctx.pid > 0) {
            kill(ctx.pid, SIGKILL);
            waitpid(ctx.pid, NULL, 0);
        }
        if (ctx.mem_fd >= 0) {
            close(ctx.mem_fd);
        }
        free_archive(&archive);
        cleanup_archive_root(options, &archive);
        errno = saved_errno;
        return -1;
    }

    if (ctx.mem_fd >= 0) {
        close(ctx.mem_fd);
    }

    if (restored_pid_out != NULL) {
        *restored_pid_out = ctx.pid;
    }

    free_archive(&archive);
    cleanup_archive_root(options, &archive);
    return 0;
}
