#ifndef TWOPLS_PROCFS_H
#define TWOPLS_PROCFS_H

#include "2pls/common.h"

struct twopls_thread_list {
    pid_t *items;
    size_t count;
};

struct twopls_map_region {
    uint64_t start;
    uint64_t end;
    uint64_t offset;
    char perms[5];
    char dev[16];
    unsigned long inode;
    char path[TWOPLS_MAX_PATH];
};

struct twopls_map_list {
    struct twopls_map_region *items;
    size_t count;
};

enum twopls_fd_kind {
    TWOPLS_FD_REGULAR,
    TWOPLS_FD_DIRECTORY,
    TWOPLS_FD_TTY,
    TWOPLS_FD_PIPE,
    TWOPLS_FD_SOCKET,
    TWOPLS_FD_ANON_INODE,
    TWOPLS_FD_EVENTPOLL,
    TWOPLS_FD_SIGNALFD,
    TWOPLS_FD_TIMERFD,
    TWOPLS_FD_EVENTFD,
    TWOPLS_FD_MEMFD,
    TWOPLS_FD_UNKNOWN,
};

struct twopls_fd_entry {
    int fd;
    enum twopls_fd_kind kind;
    char target[TWOPLS_MAX_PATH];
};

struct twopls_fd_list {
    struct twopls_fd_entry *items;
    size_t count;
};

int twopls_procfs_list_threads(pid_t pid, struct twopls_thread_list *out);
void twopls_thread_list_free(struct twopls_thread_list *list);

int twopls_procfs_count_children(pid_t pid, size_t *count_out);

int twopls_procfs_read_maps(pid_t pid, struct twopls_map_list *out);
void twopls_map_list_free(struct twopls_map_list *list);

int twopls_procfs_read_fds(pid_t pid, struct twopls_fd_list *out);
void twopls_fd_list_free(struct twopls_fd_list *list);

bool twopls_procfs_self_soft_dirty_supported(void);
bool twopls_procfs_self_pagemap_readable(void);
bool twopls_procfs_likely_static(pid_t pid);
uint64_t twopls_procfs_estimated_checkpoint_bytes(const struct twopls_map_list *maps);
const char *twopls_fd_kind_name(enum twopls_fd_kind kind);

#endif
