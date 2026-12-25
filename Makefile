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

ICONROOT = $(HOME)/.local/share/icons/hicolor
ICONSIZES = 16 24 32 48 64 128 256 512

install: $(BIN)
	install -Dm755 $(BIN) $(HOME)/.local/bin/atlas-terminal
	install -Dm644 atlas-terminal.desktop $(HOME)/.local/share/applications/atlas-terminal.desktop
	@for s in $(ICONSIZES); do \
	  install -Dm644 "icons/$${s}x$${s}/apps/atlas-terminal.png" \
	    "$(ICONROOT)/$${s}x$${s}/apps/atlas-terminal.png"; \
	done
	@rm -f "$(ICONROOT)/scalable/apps/atlas-terminal.svg"
	-update-desktop-database $(HOME)/.local/share/applications 2>/dev/null || true
	-gtk-update-icon-cache -f -t $(ICONROOT) 2>/dev/null || true

uninstall:
	rm -f $(HOME)/.local/bin/atlas-terminal $(HOME)/.local/share/applications/atlas-terminal.desktop "$(ICONROOT)/scalable/apps/atlas-terminal.svg"
	@for s in $(ICONSIZES); do \
	  rm -f "$(ICONROOT)/$${s}x$${s}/apps/atlas-terminal.png"; \
	done

.PHONY: all clean install uninstall
