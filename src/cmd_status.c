#include "2pls/status.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

int twopls_cmd_status(int argc, char **argv) {
    for (int i = 0; i < argc; ++i) {
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            if (setenv("TWOPLS_STATUS_SOCK", argv[++i], 1) != 0) {
                perror("setenv");
                return 1;
            }
        } else {
            fprintf(stderr, "usage: 2pls status [--socket PATH]\n");
            return 2;
        }
    }
    if (twopls_status_request(stdout) != 0) {
        perror("status");
        return 1;
    }
    return 0;
}
