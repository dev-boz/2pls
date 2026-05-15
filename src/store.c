#include "2pls/store.h"
#include "2pls/util.h"

#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

struct twopls_store_file_header {
    char magic[8];
    uint32_t version_be;
};

struct twopls_store_record_header {
    uint8_t type;
    uint16_t path_len_be;
    uint64_t size_be;
};

enum {
    TWOPLS_STORE_RECORD_FILE = 1,
    TWOPLS_STORE_RECORD_END = 255,
};

static int store_write_header(int fd) {
    struct twopls_store_file_header header = {0};
    memcpy(header.magic, TWOPLS_STORE_MAGIC, strlen(TWOPLS_STORE_MAGIC));
    header.version_be = htobe32(TWOPLS_STORE_VERSION);
    return twopls_write_all(fd, &header, sizeof(header));
}

int twopls_store_open_writer(struct twopls_store_writer *writer, const char *path) {
    int fd;

    memset(writer, 0, sizeof(*writer));
    fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (fd < 0) {
        return -1;
    }
    if (store_write_header(fd) != 0) {
        close(fd);
        return -1;
    }
    writer->fd = fd;
    writer->bytes_written = sizeof(struct twopls_store_file_header);
    return 0;
}

int twopls_store_begin_entry(struct twopls_store_writer *writer, const char *path, uint64_t size) {
    struct twopls_store_record_header header = {0};
    uint16_t path_len;

    if (writer == NULL || path == NULL || writer->entry_open) {
        errno = EINVAL;
        return -1;
    }

    path_len = (uint16_t) strlen(path);
    if (path_len >= TWOPLS_MAX_PATH) {
        errno = ENAMETOOLONG;
        return -1;
    }

    header.type = TWOPLS_STORE_RECORD_FILE;
    header.path_len_be = htobe16(path_len);
    header.size_be = htobe64(size);

    if (twopls_write_all(writer->fd, &header, sizeof(header)) != 0 ||
        twopls_write_all(writer->fd, path, path_len) != 0) {
        return -1;
    }

    writer->bytes_written += sizeof(header) + path_len;
    writer->entry_open = true;
    writer->entry_remaining = size;
    return 0;
}

int twopls_store_append_entry(struct twopls_store_writer *writer, const void *data, size_t len) {
    if (writer == NULL || data == NULL || !writer->entry_open || len > writer->entry_remaining) {
        errno = EINVAL;
        return -1;
    }

    if (twopls_write_all(writer->fd, data, len) != 0) {
        return -1;
    }

    writer->entry_remaining -= len;
    writer->bytes_written += len;
    if (writer->entry_remaining == 0) {
        writer->entry_open = false;
    }
    return 0;
}

int twopls_store_write_entry(struct twopls_store_writer *writer, const char *path, const void *data, size_t len) {
    if (twopls_store_begin_entry(writer, path, len) != 0) {
        return -1;
    }
    if (len == 0) {
        writer->entry_open = false;
        return 0;
    }
    return twopls_store_append_entry(writer, data, len);
}

int twopls_store_close_writer(struct twopls_store_writer *writer) {
    struct twopls_store_record_header footer = {0};
    int rc = 0;

    if (writer == NULL || writer->fd < 0 || writer->entry_open) {
        errno = EINVAL;
        return -1;
    }

    footer.type = TWOPLS_STORE_RECORD_END;
    if (twopls_write_all(writer->fd, &footer, sizeof(footer)) != 0) {
        rc = -1;
    }
    if (close(writer->fd) != 0 && rc == 0) {
        rc = -1;
    }
    writer->fd = -1;
    return rc;
}

int twopls_store_open_reader(struct twopls_store_reader *reader, const char *path) {
    struct twopls_store_file_header header = {0};
    int fd;

    memset(reader, 0, sizeof(*reader));
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        return -1;
    }

    if (twopls_read_all(fd, &header, sizeof(header)) != 0) {
        close(fd);
        return -1;
    }

    if (memcmp(header.magic, TWOPLS_STORE_MAGIC, strlen(TWOPLS_STORE_MAGIC)) != 0 ||
        be32toh(header.version_be) != TWOPLS_STORE_VERSION) {
        close(fd);
        errno = EINVAL;
        return -1;
    }

    reader->fd = fd;
    return 0;
}

int twopls_store_next_entry(struct twopls_store_reader *reader, struct twopls_store_entry *entry) {
    struct twopls_store_record_header header = {0};
    uint16_t path_len;

    if (reader == NULL || entry == NULL || reader->at_end) {
        errno = EINVAL;
        return -1;
    }

    if (reader->entry_remaining != 0 && twopls_store_skip_entry_data(reader) != 0) {
        return -1;
    }

    if (twopls_read_all(reader->fd, &header, sizeof(header)) != 0) {
        return -1;
    }

    if (header.type == TWOPLS_STORE_RECORD_END) {
        reader->at_end = true;
        return 1;
    }

    if (header.type != TWOPLS_STORE_RECORD_FILE) {
        errno = EINVAL;
        return -1;
    }

    path_len = be16toh(header.path_len_be);
    if (path_len >= sizeof(entry->path)) {
        errno = ENAMETOOLONG;
        return -1;
    }

    if (twopls_read_all(reader->fd, entry->path, path_len) != 0) {
        return -1;
    }
    entry->path[path_len] = '\0';
    entry->size = be64toh(header.size_be);
    reader->entry_remaining = entry->size;
    return 0;
}

ssize_t twopls_store_read_entry_data(struct twopls_store_reader *reader, void *buf, size_t len) {
    ssize_t rc;

    if (reader == NULL || buf == NULL || len == 0) {
        errno = EINVAL;
        return -1;
    }

    if (reader->entry_remaining == 0) {
        return 0;
    }

    if (len > reader->entry_remaining) {
        len = (size_t) reader->entry_remaining;
    }

    rc = read(reader->fd, buf, len);
    if (rc < 0) {
        return -1;
    }

    reader->entry_remaining -= (uint64_t) rc;
    return rc;
}

int twopls_store_skip_entry_data(struct twopls_store_reader *reader) {
    char buffer[8192];

    while (reader->entry_remaining > 0) {
        size_t chunk = reader->entry_remaining > sizeof(buffer) ? sizeof(buffer) : (size_t) reader->entry_remaining;
        ssize_t rc = twopls_store_read_entry_data(reader, buffer, chunk);
        if (rc <= 0) {
            return -1;
        }
    }

    return 0;
}

int twopls_store_close_reader(struct twopls_store_reader *reader) {
    if (reader == NULL || reader->fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (close(reader->fd) != 0) {
        return -1;
    }
    reader->fd = -1;
    return 0;
}
