CC ?= gcc
AR ?= ar
HOLYWISP_INC ?= /home/dev/src/holyWisp/include

WARN_FLAGS := -std=c11 -Wall -Wextra -Werror -Wpedantic
INC_FLAGS  := -Iinclude -I$(HOLYWISP_INC)
LD_FLAGS   := -lpthread

LIB_SRCS := \
	src/blake2b.c \
	src/json.c \
	src/ipfilter.c \
	src/dns.c \
	src/socks5.c \
	src/warp.c \
	src/edge_router.c \
	src/shady_relay.c \
	src/mullvad_pool.c \
	src/hw_module.c

BUILD_REL  := build/release
BUILD_ASAN := build/asan

REL_FLAGS  := $(WARN_FLAGS) $(INC_FLAGS) -O2 -DNDEBUG -fPIC
ASAN_FLAGS := $(WARN_FLAGS) $(INC_FLAGS) -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -fPIC

REL_OBJS   := $(patsubst src/%.c,$(BUILD_REL)/%.o,$(LIB_SRCS))
ASAN_OBJS  := $(patsubst src/%.c,$(BUILD_ASAN)/%.o,$(LIB_SRCS))

.PHONY: all release asan test test-release test-asan clean

all: release

release: $(BUILD_REL)/libedgenetd.a $(BUILD_REL)/edge-netd $(BUILD_REL)/edgenetd.so $(BUILD_REL)/test_edgenetd

asan: $(BUILD_ASAN)/libedgenetd.a $(BUILD_ASAN)/edge-netd $(BUILD_ASAN)/test_edgenetd

$(BUILD_REL)/%.o: src/%.c include/edgenetd.h | $(BUILD_REL)
	$(CC) $(REL_FLAGS) -c $< -o $@

$(BUILD_ASAN)/%.o: src/%.c include/edgenetd.h | $(BUILD_ASAN)
	$(CC) $(ASAN_FLAGS) -c $< -o $@

$(BUILD_REL):
	mkdir -p $(BUILD_REL)

$(BUILD_ASAN):
	mkdir -p $(BUILD_ASAN)

$(BUILD_REL)/libedgenetd.a: $(REL_OBJS)
	$(AR) rcs $@ $^

$(BUILD_REL)/edgenetd.so: $(REL_OBJS)
	$(CC) $(REL_FLAGS) -shared -o $@ $^ $(LD_FLAGS)

$(BUILD_REL)/edge-netd: src/main.c $(BUILD_REL)/libedgenetd.a
	$(CC) $(REL_FLAGS) -o $@ src/main.c $(BUILD_REL)/libedgenetd.a $(LD_FLAGS)

$(BUILD_REL)/test_edgenetd: tests/test_edgenetd.c $(BUILD_REL)/libedgenetd.a
	$(CC) $(REL_FLAGS) -o $@ tests/test_edgenetd.c $(BUILD_REL)/libedgenetd.a $(LD_FLAGS)

$(BUILD_ASAN)/libedgenetd.a: $(ASAN_OBJS)
	$(AR) rcs $@ $^

$(BUILD_ASAN)/edge-netd: src/main.c $(BUILD_ASAN)/libedgenetd.a
	$(CC) $(ASAN_FLAGS) -o $@ src/main.c $(BUILD_ASAN)/libedgenetd.a $(LD_FLAGS)

$(BUILD_ASAN)/test_edgenetd: tests/test_edgenetd.c $(BUILD_ASAN)/libedgenetd.a
	$(CC) $(ASAN_FLAGS) -o $@ tests/test_edgenetd.c $(BUILD_ASAN)/libedgenetd.a $(LD_FLAGS)

test-asan: $(BUILD_ASAN)/test_edgenetd
	./$(BUILD_ASAN)/test_edgenetd

test-release: $(BUILD_REL)/test_edgenetd
	./$(BUILD_REL)/test_edgenetd

test: test-asan test-release

clean:
	rm -rf build
