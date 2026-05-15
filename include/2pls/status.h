#ifndef TWOPLS_STATUS_H
#define TWOPLS_STATUS_H

#include "2pls/common.h"

#include <stdio.h>

int twopls_status_prepare_paths(char *dir_path,
                                size_t dir_path_size,
                                char *socket_path,
                                size_t socket_path_size,
                                char *state_path,
                                size_t state_path_size);
pid_t twopls_status_spawn_server(const char *socket_path, const char *state_path);
void twopls_status_stop_server(pid_t pid, const char *socket_path);
int twopls_status_write_text(const char *state_path, const char *text);
int twopls_status_request(FILE *out);

#endif
