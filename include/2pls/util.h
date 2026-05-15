#ifndef TWOPLS_UTIL_H
#define TWOPLS_UTIL_H

#include "2pls/common.h"

#include <stdio.h>

uint64_t twopls_now_millis(void);
int twopls_parse_host_port(const char *input, char *host, size_t host_size, uint16_t *port_out);
int twopls_ensure_dir(const char *path);
int twopls_join_path(char *dst, size_t dst_size, const char *a, const char *b);
int twopls_read_file(const char *path, char **data_out, size_t *size_out);
int twopls_read_proc_file(pid_t pid, const char *name, char **data_out, size_t *size_out);
int twopls_readlinkf(const char *path, char *buf, size_t buf_size);
int twopls_pid_link(pid_t pid, const char *name, char *buf, size_t buf_size);
int twopls_write_all(int fd, const void *buf, size_t len);
int twopls_read_all(int fd, void *buf, size_t len);
int twopls_copy_fd_to_stream(FILE *stream, int fd);
void twopls_format_bytes(uint64_t bytes, char *buf, size_t buf_size);
int twopls_copy_file(const char *src, const char *dst);

#endif
