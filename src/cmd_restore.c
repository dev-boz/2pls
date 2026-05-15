#include "2pls/restore.h"

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int twopls_cmd_restore(int argc, char **argv) {
    const char *archive_path = NULL;
    const char *relay_endpoint = NULL;
    bool keep_temp = false;
    pid_t restored_pid = -1;

    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--from") == 0 && i + 1 < argc) {
            archive_path = argv[++i];
        } else if (strcmp(argv[i], "--relay") == 0 && i + 1 < argc) {
            relay_endpoint = argv[++i];
        } else if (strcmp(argv[i], "--keep-temp") == 0) {
            keep_temp = true;
        } else {
            fprintf(stderr, "usage: 2pls restore --from FILE.2pls [--relay HOST:PORT] [--keep-temp]\n");
            return 2;
        }
    }

    if (archive_path == NULL) {
        fprintf(stderr, "missing --from FILE.2pls\n");
        return 2;
    }

    if (twopls_restore_archive(&(struct twopls_restore_options) {
                                   .archive_path = archive_path,
                                   .relay_endpoint = relay_endpoint,
                                   .keep_temp = keep_temp,
                               },
                               &restored_pid) != 0) {
        perror("restore");
        return 1;
    }

    printf("restored pid %ld from %s\n", (long) restored_pid, archive_path);
    return 0;
}
