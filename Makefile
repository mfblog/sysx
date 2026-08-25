# sysx — run commands as systemd services (C23)

CC  ?= gcc
ZIG ?= zig
VERSION ?= Unknown

CPPFLAGS += -D_POSIX_C_SOURCE=200809L -DVERSION=\"$(VERSION)\"

# Highest warning level; every warning is an error.
WARNINGS := -Wall -Wextra -Wpedantic -Werror \
            -Wconversion -Wsign-conversion -Wshadow -Wformat=2 \
            -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations \
            -Wwrite-strings -Wcast-qual -Wundef -Wnull-dereference \
            -Wdouble-promotion -Wpointer-arith -Wvla -Wcast-align \
            -Walloc-zero -Wduplicated-branches -Wduplicated-cond \
            -Wstrict-overflow=5 -Wstringop-overflow=4 -Warray-bounds=2 \
            -Wtrampolines -Wjump-misses-init

CFLAGS += -std=c23 -O2 $(WARNINGS) \
          -fstack-protector-strong -fstack-clash-protection -fno-omit-frame-pointer

# Release binaries link statically against musl (via zig cc, a clang frontend
# with a bundled libc) so they run on any Linux. Clang rejects some GCC-only
# warnings, hence the subset.
WARNINGS_CLANG := -Wall -Wextra -Wpedantic -Werror \
                  -Wconversion -Wsign-conversion -Wshadow -Wformat=2 \
                  -Wstrict-prototypes -Wmissing-prototypes -Wmissing-declarations \
                  -Wwrite-strings -Wcast-qual -Wundef -Wnull-dereference \
                  -Wdouble-promotion -Wpointer-arith -Wvla -Wcast-align

ZIG_TARGET_amd64 := x86_64-linux-musl
ZIG_TARGET_arm64 := aarch64-linux-musl

.PHONY: all clean install release release-amd64 release-arm64 analyze

all: sysx

sysx: main.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -o $@ $<

dist/%/sysx: main.c
	@mkdir -p $(dir $@)
	$(ZIG) cc -target $(ZIG_TARGET_$*) -static -s -std=c23 -O2 \
	    $(CPPFLAGS) $(WARNINGS_CLANG) -fstack-protector-strong -o $@ $<

release-amd64: dist/amd64/sysx
release-arm64: dist/arm64/sysx
release: release-amd64 release-arm64

analyze: main.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -fanalyzer -fsyntax-only $<

install: sysx
	install -m 0755 sysx $(DESTDIR)/usr/local/bin/sysx

clean:
	rm -f sysx
	rm -rf dist
