#ifndef TWOPLS_RELAY_PROTO_H
#define TWOPLS_RELAY_PROTO_H

#include "2pls/common.h"

#include <stdint.h>

#define TWOPLS_RELAY_PROTOCOL_VERSION 1u
#define TWOPLS_RELAY_SESSION_ID_LEN 32u

enum twopls_relay_mode {
    TWOPLS_RELAY_MODE_OPEN = 1,
    TWOPLS_RELAY_MODE_RESUME = 2,
};

struct __attribute__((packed)) twopls_relay_header {
    char magic[8];
    uint8_t version;
    uint8_t mode;
    uint16_t family_be;
    uint16_t addr_len_be;
    char session_id[TWOPLS_RELAY_SESSION_ID_LEN];
};

#endif
