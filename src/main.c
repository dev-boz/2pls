#include "2pls/log.h"

#include <stdio.h>
#include <string.h>

int twopls_cmd_check(int argc, char **argv);
int twopls_cmd_run(int argc, char **argv);
int twopls_cmd_standby(int argc, char **argv);
int twopls_cmd_restore(int argc, char **argv);
int twopls_cmd_status(int argc, char **argv);

static void usage(void) {
    fprintf(stderr,
            "usage:\n"
            "  2pls run [OPTIONS] -- COMMAND [ARGS...]\n"
            "  2pls standby [OPTIONS]\n"
            "  2pls restore --from FILE.2pls\n"
            "  2pls check [--pid PID]\n"
            "  2pls status [--socket PATH]\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 2;
    }

    if (strcmp(argv[1], "run") == 0) {
        return twopls_cmd_run(argc - 2, &argv[2]);
    }
    if (strcmp(argv[1], "standby") == 0) {
        return twopls_cmd_standby(argc - 2, &argv[2]);
    }
    if (strcmp(argv[1], "restore") == 0) {
        return twopls_cmd_restore(argc - 2, &argv[2]);
    }
    if (strcmp(argv[1], "check") == 0) {
        return twopls_cmd_check(argc - 2, &argv[2]);
    }
    if (strcmp(argv[1], "status") == 0) {
        return twopls_cmd_status(argc - 2, &argv[2]);
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        usage();
        return 0;
    }

    fprintf(stderr, "unknown subcommand: %s\n", argv[1]);
    usage();
    return 2;
}
