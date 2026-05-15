#ifndef TWOPLS_SNAPSHOT_H
#define TWOPLS_SNAPSHOT_H

#include "2pls/common.h"

#include <stdbool.h>

struct twopls_snapshot_options {
    pid_t pid;
    const char *checkpoint_dir;
    const char *relay_map_path;
    bool clear_soft_dirty;
};

struct twopls_snapshot_result {
    char archive_path[TWOPLS_MAX_PATH];
    char snapshot_id[64];
    size_t thread_count;
    size_t child_count;
    size_t fd_count;
    size_t region_count;
    uint64_t archive_bytes;
    uint64_t captured_memory_bytes;
};

int twopls_snapshot_capture(const struct twopls_snapshot_options *options, struct twopls_snapshot_result *result);

#endif
