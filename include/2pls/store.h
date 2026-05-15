#ifndef TWOPLS_STORE_H
#define TWOPLS_STORE_H

#include "2pls/common.h"

#include <stdbool.h>

struct twopls_store_writer {
    int fd;
    uint64_t bytes_written;
    uint64_t entry_remaining;
    bool entry_open;
};

struct twopls_store_reader {
    int fd;
    uint64_t entry_remaining;
    bool at_end;
};

struct twopls_store_entry {
    char path[TWOPLS_MAX_PATH];
    uint64_t size;
};

int twopls_store_open_writer(struct twopls_store_writer *writer, const char *path);
int twopls_store_begin_entry(struct twopls_store_writer *writer, const char *path, uint64_t size);
int twopls_store_append_entry(struct twopls_store_writer *writer, const void *data, size_t len);
int twopls_store_write_entry(struct twopls_store_writer *writer, const char *path, const void *data, size_t len);
int twopls_store_close_writer(struct twopls_store_writer *writer);

int twopls_store_open_reader(struct twopls_store_reader *reader, const char *path);
int twopls_store_next_entry(struct twopls_store_reader *reader, struct twopls_store_entry *entry);
ssize_t twopls_store_read_entry_data(struct twopls_store_reader *reader, void *buf, size_t len);
int twopls_store_skip_entry_data(struct twopls_store_reader *reader);
int twopls_store_close_reader(struct twopls_store_reader *reader);

#endif
