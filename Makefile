CC ?= cc
PKGS = cairo pangocairo wayland-client xkbcommon
PROTO_DIR := protocols
SRC_DIR := src

CFLAGS ?= -march=native -O2 -g -std=c11 -Wall -Wextra -flto -s
CFLAGS += $(shell pkg-config --cflags $(PKGS)) -pthread -I$(PROTO_DIR)
LDLIBS = $(shell pkg-config --libs $(PKGS)) -lm -pthread

PROTO_SRC = $(PROTO_DIR)/xdg-shell-protocol.c \
            $(PROTO_DIR)/xdg-decoration-protocol.c \
            $(PROTO_DIR)/xdg-toplevel-icon-protocol.c \
            $(PROTO_DIR)/cursor-shape-protocol.c \
            $(PROTO_DIR)/tablet-protocol.c

PROTO_HDRS = $(PROTO_DIR)/xdg-shell-client-protocol.h \
             $(PROTO_DIR)/xdg-decoration-client-protocol.h \
             $(PROTO_DIR)/xdg-toplevel-icon-client-protocol.h \
             $(PROTO_DIR)/cursor-shape-client-protocol.h \
             $(PROTO_DIR)/tablet-client-protocol.h

PREFIX ?= /usr/local
BINDIR := $(PREFIX)/bin
ICONDIR := $(PREFIX)/share/icons/hicolor
APPDIR := $(PREFIX)/share/applications

all: jtimv

jtimv: jtimv.c $(PROTO_SRC) $(PROTO_HDRS)
	$(CC) $(CFLAGS) -o $@ jtimv.c $(PROTO_SRC) $(LDFLAGS) $(LDLIBS)

install: jtimv
	install -Dm755 jtimv $(DESTDIR)$(BINDIR)/jtimv
	install -Dm644 $(SRC_DIR)/icons/jtimv.svg \
		$(DESTDIR)$(ICONDIR)/scalable/apps/jtimv.svg
	install -Dm644 $(SRC_DIR)/icons/jtimv.png \
		$(DESTDIR)$(ICONDIR)/256x256/apps/jtimv.png
	install -Dm644 $(SRC_DIR)/jtimv.desktop \
		$(DESTDIR)$(APPDIR)/jtimv.desktop
	@if command -v gtk-update-icon-cache >/dev/null 2>&1; then \
		gtk-update-icon-cache -f -t $(DESTDIR)$(ICONDIR) >/dev/null 2>&1 || true; \
	fi
	@if command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database $(DESTDIR)$(APPDIR) >/dev/null 2>&1 || true; \
	fi
	@echo "installed to $(DESTDIR)$(PREFIX)"

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/jtimv
	rm -f $(DESTDIR)$(ICONDIR)/scalable/apps/jtimv.svg
	rm -f $(DESTDIR)$(ICONDIR)/256x256/apps/jtimv.png
	rm -f $(DESTDIR)$(APPDIR)/jtimv.desktop
	@if command -v gtk-update-icon-cache >/dev/null 2>&1; then \
		gtk-update-icon-cache -f -t $(DESTDIR)$(ICONDIR) >/dev/null 2>&1 || true; \
	fi
	@if command -v update-desktop-database >/dev/null 2>&1; then \
		update-desktop-database $(DESTDIR)$(APPDIR) >/dev/null 2>&1 || true; \
	fi

clean:
	rm -f jtimv

.PHONY: all install uninstall clean
