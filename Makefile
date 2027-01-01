# Builds the command line tool. The dumper for the console has its own Makefile, in dumper/.
#   macOS     make
#   Linux     make, with OpenSSL's headers installed
#   Windows   make CC=gcc, in MSYS2's UCRT64 shell with gcc installed
CFLAGS ?= -O2 -g
WINDRES ?= windres
ZSTD := third_party/zstd
TOOL := build/nsdtool

SOURCES := tool/nsdtool.c $(wildcard lib/*.c) $(wildcard $(ZSTD)/*/*.c)
OBJECTS := $(SOURCES:%.c=build/%.o)
LIBS := -lpthread

ifeq ($(OS),Windows_NT)
TOOL := build/nsdtool.exe
OBJECTS += build/tool/manifest.o
LIBS += -lbcrypt -static
else ifneq ($(shell uname),Darwin)
LIBS += -lcrypto
endif

$(TOOL): $(OBJECTS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

build/tool/manifest.o: tool/nsdtool.rc tool/nsdtool.manifest
	@mkdir -p $(@D)
	$(WINDRES) -I tool $< $@

build/$(ZSTD)/%.o: $(ZSTD)/%.c
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) -DZSTD_DISABLE_ASM -c -o $@ $<

build/%.o: %.c
	@mkdir -p $(@D)
	$(CC) -std=gnu11 -Wall -Wextra -D_FILE_OFFSET_BITS=64 $(CFLAGS) -I$(ZSTD) -MMD -c -o $@ $<

build/test_romfs: build/tests/romfs.o $(filter-out build/tool/%,$(OBJECTS))
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS) $(LIBS)

test: $(TOOL) build/test_romfs
	python3 tests/test_format.py
	build/test_romfs

clean:
	rm -rf build

-include $(OBJECTS:.o=.d) build/tests/romfs.d
.PHONY: test clean
