# Matrix Rain -- Makefile
# (c) Copyright 2026 Antony J. Ingram, UNIVERSAL I.T. SYSTEMS. Co-authored by Claude.

CC      ?= cc
PREFIX  ?= /usr/local
BINDIR  ?= $(PREFIX)/bin

# -march=native lets the compiler use whatever your CPU has (AVX2/AVX-512/...).
# Fall back gracefully if the toolchain rejects it.
ARCH    := $(shell $(CC) -march=native -E -x c /dev/null >/dev/null 2>&1 && echo -march=native)
CFLAGS  ?= -O3 -std=c11 -Wall -Wextra $(ARCH) -funroll-loops
LDFLAGS ?=
LDLIBS  ?= -lm

TARGET  := matrix

.PHONY: all clean install uninstall run

all: $(TARGET)

$(TARGET): matrix.c
	$(CC) $(CFLAGS) -o $@ matrix.c $(LDFLAGS) $(LDLIBS)

run: $(TARGET)
	./$(TARGET)

install: $(TARGET)
	install -d $(DESTDIR)$(BINDIR)
	install -m 0755 $(TARGET) $(DESTDIR)$(BINDIR)/$(TARGET)

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/$(TARGET)

clean:
	rm -f $(TARGET)
