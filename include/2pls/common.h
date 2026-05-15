#ifndef TWOPLS_COMMON_H
#define TWOPLS_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define TWOPLS_PROTOCOL_VERSION 1u
#define TWOPLS_STORE_VERSION 1u
#define TWOPLS_MAX_PATH 4096
#define TWOPLS_DEFAULT_INTERVAL_MS 1000u
#define TWOPLS_DEFAULT_CHAIN_DEPTH 1u
#define TWOPLS_DEFAULT_LISTEN "0.0.0.0:4701"
#define TWOPLS_DEFAULT_RELAY_PORT 4702u
#define TWOPLS_STORE_MAGIC "2PLSSNP"

#define TWOPLS_ARRAY_LEN(array) (sizeof(array) / sizeof((array)[0]))

#endif
