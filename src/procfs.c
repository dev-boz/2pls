#include "2pls/procfs.h"
#include "2pls/util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fs.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int cmp_pid(const void *lhs, const void *rhs) {
    const pid_t *a = lhs;
    const pid_t *b = rhs;
    if (*a < *b) {
        return -1;
    }
    if (*a > *b) {
        return 1;
    }
    return 0;
}

int twopls_procfs_list_threads(pid_t pid, struct twopls_thread_list *out) {
    char path[TWOPLS_MAX_PATH];
    DIR *dir;
    struct dirent *entry;
    struct twopls_thread_list list = {0};

    if (snprintf(path, sizeof(path), "/proc/%ld/task", (long) pid) >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    dir = opendir(path);
    if (dir == NULL) {
        return -1;
    }

    while ((entry = readdir(dir)) != NULL) {
        char *end = NULL;
        long tid;
        pid_t *items;

        if (entry->d_name[0] == '.') {
            continue;
        }

        tid = strtol(entry->d_name, &end, 10);
        if (end == NULL || *end != '\0') {
            continue;
        }

        items = realloc(list.items, sizeof(*items) * (list.count + 1));
        if (items == NULL) {
            closedir(dir);
            free(list.items);
            return -1;
        }

        list.items = items;
        list.items[list.count++] = (pid_t) tid;
    }

    closedir(dir);
    qsort(list.items, list.count, sizeof(*list.items), cmp_pid);
    *out = list;
    return 0;
}

void twopls_thread_list_free(struct twopls_thread_list *list) {
    if (list == NULL) {
        return;
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

int twopls_procfs_count_children(pid_t pid, size_t *count_out) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    size_t count = 0;

    if (snprintf(path, sizeof(path), "/proc/%ld/task/%ld/children", (long) pid, (long) pid) >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    stream = fopen(path, "r");
    if (stream == NULL) {
        return -1;
    }

    for (;;) {
        long child;
        if (fscanf(stream, "%ld", &child) != 1) {
            break;
        }
        count += 1;
    }

    fclose(stream);
    *count_out = count;
    return 0;
}

int twopls_procfs_read_maps(pid_t pid, struct twopls_map_list *out) {
    char path[TWOPLS_MAX_PATH];
    FILE *stream;
    struct twopls_map_list list = {0};
    char *line = NULL;
    size_t line_cap = 0;
    ssize_t line_len;

    if (snprintf(path, sizeof(path), "/proc/%ld/maps", (long) pid) >= (int) sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    stream = fopen(path, "r");
    if (stream == NULL) {
        return -1;
    }

    while ((line_len = getline(&line, &line_cap, stream)) != -1) {
        struct twopls_map_region region = {0};
        char path_part[TWOPLS_MAX_PATH] = "";
        struct twopls_map_region *items;

        if (sscanf(line, "%llx-%llx %4s %llx %15s %lu %4095[^\n]",
                   (unsigned long long *) &region.start,
                   (unsigned long long *) &region.end,
                   region.perms,
                   (unsigned long long *) &region.offset,
                   region.dev,
                   &region.inode,
                   path_part) < 6) {
            continue;
        }

        if (path_part[0] != '\0') {
            while (path_part[0] == ' ') {
                memmove(path_part, path_part + 1, strlen(path_part));
            }
            snprintf(region.path, sizeof(region.path), "%s", path_part);
        } else {
            region.path[0] = '\0';
        }

        items = realloc(list.items, sizeof(*items) * (list.count + 1));
        if (items == NULL) {
            fclose(stream);
            free(line);
            twopls_map_list_free(&list);
            return -1;
        }

        list.items = items;
        list.items[list.count++] = region;
    }

    fclose(stream);
    free(line);
    *out = list;
    return 0;
}

void twopls_map_list_free(struct twopls_map_list *list) {
    if (list == NULL) {
        return;
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

static enum twopls_fd_kind classify_fd_target(const char *target) {
    if (strncmp(target, "socket:", 7) == 0) {
        return TWOPLS_FD_SOCKET;
    }
    if (strncmp(target, "pipe:", 5) == 0) {
        return TWOPLS_FD_PIPE;
    }
    if (strncmp(target, "anon_inode:[eventpoll]", 22) == 0) {
        return TWOPLS_FD_EVENTPOLL;
    }
    if (strncmp(target, "anon_inode:[signalfd]", 22) == 0) {
        return TWOPLS_FD_SIGNALFD;
    }
    if (strncmp(target, "anon_inode:[timerfd]", 21) == 0) {
        return TWOPLS_FD_TIMERFD;
    }
    if (strncmp(target, "anon_inode:[eventfd]", 21) == 0) {
        return TWOPLS_FD_EVENTFD;
    }
    if (strncmp(target, "anon_inode:", 11) == 0) {
        return TWOPLS_FD_ANON_INODE;
    }
    if (strncmp(target, "/dev/pts/", 9) == 0 || strncmp(target, "/dev/tty", 8) == 0 || strcmp(target, "/dev/ptmx") == 0) {
        return TWOPLS_FD_TTY;
    }
    if (strstr(target, "memfd:") != NULL) {
        return TWOPLS_FD_MEMFD;
    }
    return TWOPLS_FD_REGULAR;
}

int twopls_procfs_read_fds(pid_t pid, struct twopls_fd_list *out) {
    char dir_path[TWOPLS_MAX_PATH];
    DIR *dir;
    struct dirent *entry;
    struct twopls_fd_list list = {0};

    if (snprintf(dir_path, sizeof(dir_path), "/proc/%ld/fd", (long) pid) >= (int) sizeof(dir_path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    dir = opendir(dir_path);
    if (dir == NULL) {
        return -1;
    }

    while ((entry = readdir(dir)) != NULL) {
        char fd_path[TWOPLS_MAX_PATH];
        char target[TWOPLS_MAX_PATH];
        char *end = NULL;
        long fd_number;
        struct twopls_fd_entry *items;

        if (entry->d_name[0] == '.') {
            continue;
        }

        fd_number = strtol(entry->d_name, &end, 10);
        if (end == NULL || *end != '\0') {
            continue;
        }

        if (snprintf(fd_path, sizeof(fd_path), "%s/%s", dir_path, entry->d_name) >= (int) sizeof(fd_path)) {
            closedir(dir);
            twopls_fd_list_free(&list);
            errno = ENAMETOOLONG;
            return -1;
        }

        if (twopls_readlinkf(fd_path, target, sizeof(target)) != 0) {
            continue;
        }

        items = realloc(list.items, sizeof(*items) * (list.count + 1));
        if (items == NULL) {
            closedir(dir);
            twopls_fd_list_free(&list);
            return -1;
        }

        list.items = items;
        list.items[list.count].fd = (int) fd_number;
        list.items[list.count].kind = classify_fd_target(target);
        snprintf(list.items[list.count].target, sizeof(list.items[list.count].target), "%s", target);
        list.count += 1;
    }

    closedir(dir);
    *out = list;
    return 0;
}

void twopls_fd_list_free(struct twopls_fd_list *list) {
    if (list == NULL) {
        return;
    }
    free(list->items);
    list->items = NULL;
    list->count = 0;
}

bool twopls_procfs_self_soft_dirty_supported(void) {
    int fd = open("/proc/self/clear_refs", O_WRONLY);
    bool supported = false;
    if (fd < 0) {
        return false;
    }
    if (write(fd, "4", 1) == 1) {
        supported = true;
    }
    close(fd);
    return supported;
}

bool twopls_procfs_self_pagemap_readable(void) {
    int fd = open("/proc/self/pagemap", O_RDONLY);
    unsigned char buffer[8];
    bool readable = false;
    if (fd < 0) {
        return false;
    }
    if (read(fd, buffer, sizeof(buffer)) == (ssize_t) sizeof(buffer)) {
        readable = true;
    }
    close(fd);
    return readable;
}

bool twopls_procfs_likely_static(pid_t pid) {
    struct twopls_map_list maps = {0};
    bool dynamic = false;
    size_t i;

    if (twopls_procfs_read_maps(pid, &maps) != 0) {
        return false;
    }

    for (i = 0; i < maps.count; ++i) {
        const char *path = maps.items[i].path;
        if (strstr(path, "libc.so") != NULL || strstr(path, "ld-linux") != NULL || strstr(path, "ld-musl") != NULL) {
            dynamic = true;
            break;
        }
    }

    twopls_map_list_free(&maps);
    return !dynamic;
}

uint64_t twopls_procfs_estimated_checkpoint_bytes(const struct twopls_map_list *maps) {
    size_t i;
    uint64_t total = 0;

    if (maps == NULL) {
        return 0;
    }

    for (i = 0; i < maps->count; ++i) {
        const struct twopls_map_region *region = &maps->items[i];
        if (strchr(region->perms, 'r') != NULL && region->end > region->start) {
            total += region->end - region->start;
        }
    }

    return total;
}

const char *twopls_fd_kind_name(enum twopls_fd_kind kind) {
    switch (kind) {
        case TWOPLS_FD_REGULAR:
            return "regular";
        case TWOPLS_FD_DIRECTORY:
            return "directory";
        case TWOPLS_FD_TTY:
            return "tty";
        case TWOPLS_FD_PIPE:
            return "pipe";
        case TWOPLS_FD_SOCKET:
            return "socket";
        case TWOPLS_FD_ANON_INODE:
            return "anon_inode";
        case TWOPLS_FD_EVENTPOLL:
            return "eventpoll";
        case TWOPLS_FD_SIGNALFD:
            return "signalfd";
        case TWOPLS_FD_TIMERFD:
            return "timerfd";
        case TWOPLS_FD_EVENTFD:
            return "eventfd";
        case TWOPLS_FD_MEMFD:
            return "memfd";
        case TWOPLS_FD_UNKNOWN:
            return "unknown";
    }
    return "unknown";
}
