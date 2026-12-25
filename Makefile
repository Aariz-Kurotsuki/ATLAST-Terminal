CC ?= gcc
PKGS = gtk+-3.0 vterm pangocairo x11
CFLAGS ?= -O2 -g
WARN = -Wall -Wextra -Wno-unused-parameter -Wno-deprecated-declarations
CFLAGS += $(WARN) $(shell pkg-config --cflags $(PKGS))
LIBS = $(shell pkg-config --libs $(PKGS)) -lutil -lm

SRC = src/main.c src/termview.c src/config.c
OBJ = $(SRC:.c=.o)
BIN = atlas-terminal

all: $(BIN)

$(BIN): $(OBJ)
	$(CC) $(OBJ) -o $@ $(LIBS)

src/%.o: src/%.c src/config.h src/termview.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJ) $(BIN)

PREFIX ?= $(HOME)/.local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share
APPDIR ?= $(DATADIR)/applications
ICONROOT ?= $(DATADIR)/icons/hicolor
ICONSIZES = 16 24 32 48 64 128 256 512

install: $(BIN)
	install -Dm755 $(BIN) "$(DESTDIR)$(BINDIR)/atlas-terminal"
	install -Dm644 atlas-terminal.desktop "$(DESTDIR)$(APPDIR)/atlas-terminal.desktop"
	@for s in $(ICONSIZES); do \
	  install -Dm644 "icons/$${s}x$${s}/apps/atlas-terminal.png" \
	    "$(DESTDIR)$(ICONROOT)/$${s}x$${s}/apps/atlas-terminal.png"; \
	done
	@rm -f "$(DESTDIR)$(ICONROOT)/scalable/apps/atlas-terminal.svg"
	@if [ -z "$(DESTDIR)" ]; then \
	  if command -v update-desktop-database >/dev/null 2>&1; then \
	    update-desktop-database "$(APPDIR)" >/dev/null 2>&1 || true; \
	  fi; \
	  if command -v gtk-update-icon-cache >/dev/null 2>&1; then \
	    gtk-update-icon-cache -f -t "$(DATADIR)/icons/hicolor" >/dev/null 2>&1 || true; \
	  fi; \
	fi

uninstall:
	rm -f "$(DESTDIR)$(BINDIR)/atlas-terminal" \
	      "$(DESTDIR)$(APPDIR)/atlas-terminal.desktop" \
	      "$(DESTDIR)$(ICONROOT)/scalable/apps/atlas-terminal.svg"
	@for s in $(ICONSIZES); do \
	  rm -f "$(DESTDIR)$(ICONROOT)/$${s}x$${s}/apps/atlas-terminal.png"; \
	done
	@if [ -z "$(DESTDIR)" ]; then \
	  if command -v update-desktop-database >/dev/null 2>&1; then \
	    update-desktop-database "$(APPDIR)" >/dev/null 2>&1 || true; \
	  fi; \
	  if command -v gtk-update-icon-cache >/dev/null 2>&1; then \
	    gtk-update-icon-cache -f -t "$(DATADIR)/icons/hicolor" >/dev/null 2>&1 || true; \
	  fi; \
	fi

.PHONY: all clean install uninstall
