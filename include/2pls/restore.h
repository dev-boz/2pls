#ifndef TWOPLS_RESTORE_H
#define TWOPLS_RESTORE_H

#include "2pls/common.h"

#include <stdbool.h>

struct twopls_restore_options {
    const char *archive_path;
    const char *relay_endpoint;
    bool keep_temp;
};

int twopls_restore_archive(const struct twopls_restore_options *options, pid_t *restored_pid_out);

#endif
