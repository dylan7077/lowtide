# lowtide - build a static ARMv7 binary (musl) for the printer.
#
#   make toolchain   download the Bootlin armv7-eabihf musl toolchain into ./toolchain
#   make             build build/lowtide
#   make bench       build build/uibench (benchmark tool)
#   make assets      regenerate src/assets.h from tools/assets-src
#   make native      build a host binary for quick compile checks (needs a Linux framebuffer to run)

TC_NAME  := armv7-eabihf--musl--stable-2025.08-1
TC_URL   := https://toolchains.bootlin.com/downloads/releases/toolchains/armv7-eabihf/tarballs/$(TC_NAME).tar.xz
TC_DIR   ?= toolchain/$(TC_NAME)
CROSS    ?= $(TC_DIR)/bin/arm-buildroot-linux-musleabihf-
CC       := $(CROSS)gcc
CFLAGS   ?= -O2 -Wall -Wextra -Wno-unused-result
INC      := -Ithird_party

all: build/lowtide

build:
	mkdir -p build

build/stbi.o: src/stbi.c third_party/stb_image.h | build
	$(CC) -O2 -w $(INC) -c $< -o $@

build/lowtide.o: src/lowtide.c src/assets.h | build
	$(CC) $(CFLAGS) $(INC) -c $< -o $@

build/lowtide: build/lowtide.o build/stbi.o
	$(CC) -static -s -o $@ $^ -lm
	@ls -l $@

bench: build/uibench

build/uibench: bench/uibench.c | build
	$(CC) $(CFLAGS) -static -s -o $@ $<

assets:
	python3 tools/gen_assets.py

toolchain:
	mkdir -p toolchain
	curl -fL $(TC_URL) -o toolchain/tc.tar.xz
	curl -fL $(subst .tar.xz,.sha256,$(TC_URL)) -o toolchain/tc.sha256
	cd toolchain && sed 's/ .*/  tc.tar.xz/' tc.sha256 | sha256sum -c - && tar xf tc.tar.xz && rm tc.tar.xz

native: | build
	cc $(CFLAGS) $(INC) -o build/lowtide-native src/lowtide.c src/stbi.c -lm

clean:
	rm -rf build

.PHONY: all bench assets toolchain native clean
