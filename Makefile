CC ?= cc
CPPFLAGS ?= -Iinclude -D_GNU_SOURCE
CFLAGS ?= -std=c11 -Wall -Wextra -Werror -O2 -g
LDFLAGS ?=
LDLIBS ?= -ldl

BUILD_DIR := build
SRC := $(wildcard src/*.c)
OBJ := $(patsubst src/%.c,$(BUILD_DIR)/%.o,$(SRC))
SHIM_OBJ := $(BUILD_DIR)/preload.o

.PHONY: all clean

all: $(BUILD_DIR)/2pls $(BUILD_DIR)/2pls-preload.so

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(BUILD_DIR)/%.o: src/%.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -c $< -o $@

$(SHIM_OBJ): shim/preload.c | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -fPIC -c $< -o $@

$(BUILD_DIR)/2pls: $(OBJ)
	$(CC) $(CFLAGS) $(LDFLAGS) $^ $(LDLIBS) -o $@

$(BUILD_DIR)/2pls-preload.so: $(SHIM_OBJ)
	$(CC) -shared $(LDFLAGS) $^ $(LDLIBS) -o $@

clean:
	rm -rf $(BUILD_DIR)
