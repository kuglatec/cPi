# cpi - pi coding agent in C
CC ?= cc
PKGS = yyjson libcurl libutf8proc libpcre2-8 libcrypto md4c
CFLAGS ?= -O2 -g
CFLAGS += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers \
          $(shell pkg-config --cflags $(PKGS)) -DCPI_PACKAGE_DIR='"$(abspath ../pi/packages/coding-agent)"'
LDLIBS = $(shell pkg-config --libs $(PKGS)) -lm -pthread
SRC = $(wildcard src/*.c src/tui/*.c)
OBJ = $(SRC:.c=.o)
PREFIX ?= $(HOME)/.local

cpi: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDLIBS)

src/%.o: src/%.c $(wildcard src/*.h src/tui/*.h)
	$(CC) $(CFLAGS) -c -o $@ $<

catalog:
	tools/gen_catalog.sh > src/catalog.c

test: cpi test/unit
	./test/unit
	./test/run.sh

test/unit: test/unit.c $(filter-out src/main.o,$(OBJ))
	$(CC) $(CFLAGS) -Isrc -o $@ $^ $(LDLIBS)

install: cpi
	install -Dm755 cpi $(PREFIX)/bin/cpi
	install -Dm644 bridge/host.mjs $(PREFIX)/share/cpi/bridge/host.mjs

clean:
	rm -f cpi test/unit src/*.o src/tui/*.o

.PHONY: catalog test install clean
