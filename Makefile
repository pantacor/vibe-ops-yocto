CC ?= cc
CFLAGS ?= -O2 -g
# Paths are cut at PATH_MAX; a cut path simply does not exist, so truncation warnings are noise.
WARN = -std=c11 -Wall -Wextra -Wno-format-truncation
JSONC_CFLAGS ?= $(shell pkg-config --cflags json-c)
JSONC_LIBS ?= $(shell pkg-config --libs json-c)
PREFIX ?= /usr
SBINDIR ?= $(PREFIX)/sbin
UNITDIR ?= $(PREFIX)/lib/systemd/system
SRC = main.c util.c describe.c ops_session.c ops_files.c ops_services.c ops_exec.c ops_logs.c

all: vibe-ops

vibe-ops: $(SRC) vibe_ops.h
	$(CC) $(WARN) $(CFLAGS) $(JSONC_CFLAGS) $(CPPFLAGS) -o $@ $(SRC) $(LDFLAGS) $(JSONC_LIBS)

# The same build with warnings as errors
strict:
	$(MAKE) clean all WARN='$(WARN) -Werror'

test: vibe-ops
	sh tests/run.sh ./vibe-ops

install: all
	install -D -m 0755 vibe-ops $(DESTDIR)$(SBINDIR)/vibe-ops
	install -D -m 0644 examples/config.json $(DESTDIR)/etc/vibe-ops/config.json

install-systemd:
	install -D -m 0644 contrib/vibe-ops.service $(DESTDIR)$(UNITDIR)/vibe-ops.service

install-initd:
	install -D -m 0755 contrib/vibe-ops.init $(DESTDIR)/etc/init.d/vibe-ops

clean:
	rm -f vibe-ops

.PHONY: all strict test install install-systemd install-initd clean
