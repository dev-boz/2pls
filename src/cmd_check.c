#include "2pls/log.h"
#include "2pls/procfs.h"
#include "2pls/util.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/utsname.h>
#include <unistd.h>

static int ptrace_probe(pid_t pid) {
    if (pid == getpid()) {
        return 0;
    }
    if (ptrace(PTRACE_SEIZE, pid, NULL, NULL) != 0) {
        return -1;
    }
    if (ptrace(PTRACE_DETACH, pid, NULL, NULL) != 0) {
        return -1;
    }
    return 0;
}

int twopls_cmd_check(int argc, char **argv) {
    pid_t pid = getpid();
    struct twopls_thread_list threads = {0};
    struct twopls_map_list maps = {0};
    struct twopls_fd_list fds = {0};
    struct utsname uts = {0};
    size_t child_count = 0;
    uint64_t estimate = 0;
    size_t exotic_fd_count = 0;
    size_t socket_fd_count = 0;
    size_t shared_file_count = 0;
    size_t writable_shared_file_count = 0;
    int exit_code = 0;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--pid") == 0 && i + 1 < argc) {
            pid = (pid_t) strtol(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "usage: 2pls check [--pid PID]\n");
            return 2;
        }
    }

    if (uname(&uts) != 0 ||
        twopls_procfs_list_threads(pid, &threads) != 0 ||
        twopls_procfs_count_children(pid, &child_count) != 0 ||
        twopls_procfs_read_maps(pid, &maps) != 0 ||
        twopls_procfs_read_fds(pid, &fds) != 0) {
        perror("check");
        twopls_thread_list_free(&threads);
        twopls_map_list_free(&maps);
        twopls_fd_list_free(&fds);
        return 1;
    }

    estimate = twopls_procfs_estimated_checkpoint_bytes(&maps);
    for (size_t i = 0; i < fds.count; ++i) {
        switch (fds.items[i].kind) {
            case TWOPLS_FD_SOCKET:
                socket_fd_count += 1;
                break;
            case TWOPLS_FD_SIGNALFD:
            case TWOPLS_FD_TIMERFD:
            case TWOPLS_FD_ANON_INODE:
            case TWOPLS_FD_UNKNOWN:
                exotic_fd_count += 1;
                break;
            default:
                break;
        }
    }
    for (size_t i = 0; i < maps.count; ++i) {
        const struct twopls_map_region *region = &maps.items[i];
        bool anonymous = region->path[0] == '\0' ||
                         region->path[0] == '[' ||
                         strstr(region->path, "(deleted)") != NULL;
        if (region->perms[3] == 's' && !anonymous) {
            shared_file_count += 1;
            if (strchr(region->perms, 'w') != NULL) {
                writable_shared_file_count += 1;
            }
        }
    }

    printf("2pls check for pid %ld\n", (long) pid);
    printf("kernel               %s %s\n", uts.release, uts.machine);
    printf("soft-dirty           %s\n", twopls_procfs_self_soft_dirty_supported() ? "yes" : "no");
    printf("pagemap readable     %s\n", twopls_procfs_self_pagemap_readable() ? "yes" : "no");
    printf("ptrace attach        %s\n", ptrace_probe(pid) == 0 ? "yes" : "no");
    printf("threads              %zu\n", threads.count);
    printf("children             %zu\n", child_count);
    printf("memory regions       %zu\n", maps.count);
    printf("open fds             %zu\n", fds.count);
    printf("socket fds           %zu\n", socket_fd_count);
    printf("exotic fds           %zu\n", exotic_fd_count);
    printf("shared file maps     %zu\n", shared_file_count);
    printf("writable shared maps %zu\n", writable_shared_file_count);
    printf("likely static        %s\n", twopls_procfs_likely_static(pid) ? "yes" : "no");

    {
        char estimate_buf[32];
        twopls_format_bytes(estimate, estimate_buf, sizeof(estimate_buf));
        printf("checkpoint estimate  %s (full dump)\n", estimate_buf);
    }

    if (child_count > 0) {
        printf("warning              child-process trees are not restored yet\n");
        exit_code = 1;
    }
    if (exotic_fd_count > 0) {
        printf("warning              exotic FDs need explicit restore support\n");
        exit_code = 1;
    }
    if (socket_fd_count > 0) {
        printf("warning              active TCP sockets require relay-backed restore\n");
    }
    if (shared_file_count > writable_shared_file_count) {
        printf("note                 read-only shared file mappings require matching files on the restore host\n");
    }
    if (writable_shared_file_count > 0) {
        printf("warning              writable shared file mappings are not restored safely yet\n");
        exit_code = 1;
    }

    twopls_thread_list_free(&threads);
    twopls_map_list_free(&maps);
    twopls_fd_list_free(&fds);
    return exit_code;
}
