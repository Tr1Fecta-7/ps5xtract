PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk

SRCS := src/ps5xtract.c src/lzma/Lzma2Dec.c src/lzma/LzmaDec.c
CFLAGS := -O3 -Wall -Isrc -Isrc/lzma -DZ7_ST

all: ps5xtract.elf

# PS5 payload (needs https://github.com/ps5-payload-dev/sdk)
ps5xtract.elf: $(SRCS)
	$(PS5_PAYLOAD_SDK)/bin/prospero-clang $(CFLAGS) -o $@ $(SRCS) -lpthread
	$(PS5_PAYLOAD_SDK)/bin/prospero-strip $@

# The same program for macOS/Linux, for testing: ./ps5xtract-native <dir>
# uses <dir> instead of /data/ps5xtract
native: ps5xtract-native

ps5xtract-native: $(SRCS)
	$(CC) $(CFLAGS) -DNATIVE -o $@ $(SRCS) -lpthread

test: ps5xtract-native
	python3 tests/test_native.py

# Builds the PS5 payload with the SDK in Docker: no local SDK needed
docker:
	docker build -q -t ps5xtract-sdk docker
	docker run --rm -v "$(CURDIR)":/src ps5xtract-sdk make -B ps5xtract.elf

clean:
	rm -f ps5xtract.elf ps5xtract-native

.PHONY: all native test docker clean
