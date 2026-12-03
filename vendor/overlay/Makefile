# Output compositor for a virtual X display.
#
#   make            backend, ctl, probe, gui (+ webview when WebKitGTK is found)
#   make test       SPEC.md conformance: composition, API schema, naming
#   make bench      application start-up cost with and without the compositor

CC         ?= cc
PKG_CONFIG ?= pkg-config
CFLAGS     ?= -O2 -g
CFLAGS     += -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
BUILD      ?= build
PREFIX     ?= /usr/local

X_PKGS   := x11 xcomposite xrender xdamage xfixes xft
X_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(X_PKGS))
X_LIBS   := $(shell $(PKG_CONFIG) --libs $(X_PKGS))

ifeq ($(shell $(PKG_CONFIG) --exists libpng && echo y),y)
  X_CFLAGS += -DHAVE_PNG $(shell $(PKG_CONFIG) --cflags libpng)
  X_LIBS   += $(shell $(PKG_CONFIG) --libs libpng)
endif

GTK_CFLAGS := $(shell $(PKG_CONFIG) --cflags gtk+-3.0 2>/dev/null)
GTK_LIBS   := $(shell $(PKG_CONFIG) --libs gtk+-3.0 2>/dev/null)

WEBKIT_PKG := $(firstword $(foreach p,webkit2gtk-4.1 webkit2gtk-4.0,$(shell $(PKG_CONFIG) --exists $(p) && echo $(p))))
WEB_CFLAGS := $(if $(WEBKIT_PKG),$(shell $(PKG_CONFIG) --cflags $(WEBKIT_PKG)))
WEB_LIBS   := $(if $(WEBKIT_PKG),$(shell $(PKG_CONFIG) --libs $(WEBKIT_PKG)))

TARGETS := $(BUILD)/backend $(BUILD)/ctl $(BUILD)/probe
ifneq ($(GTK_LIBS),)
  TARGETS += $(BUILD)/gui
endif
ifneq ($(WEBKIT_PKG),)
  TARGETS += $(BUILD)/webview
endif

BACKEND_OBJ := $(BUILD)/backend.o $(BUILD)/sources.o $(BUILD)/api.o $(BUILD)/json.o

all: $(TARGETS)
ifeq ($(GTK_LIBS),)
	@echo "note: gtk+-3.0 not found, gui not built"
endif
ifeq ($(WEBKIT_PKG),)
	@echo "note: webkit2gtk not found, webview helper not built (web nodes stay inert)"
endif

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: src/%.c src/node.h src/json.h | $(BUILD)
	$(CC) $(CFLAGS) $(X_CFLAGS) -c $< -o $@

$(BUILD)/backend: $(BACKEND_OBJ)
	$(CC) $(LDFLAGS) $^ -o $@ $(X_LIBS) -lm

$(BUILD)/ctl: src/ctl.c | $(BUILD)
	$(CC) $(CFLAGS) $< -o $@ $(LDFLAGS)

$(BUILD)/probe: src/probe.c | $(BUILD)
	$(CC) $(CFLAGS) $(X_CFLAGS) $< -o $@ $(LDFLAGS) $(X_LIBS)

$(BUILD)/gui: src/gui.c $(BUILD)/json.o | $(BUILD)
	$(CC) $(CFLAGS) $(GTK_CFLAGS) $< $(BUILD)/json.o -o $@ $(LDFLAGS) $(GTK_LIBS) -lm

$(BUILD)/webview: src/webview.c | $(BUILD)
	$(CC) $(CFLAGS) $(WEB_CFLAGS) $< -o $@ $(LDFLAGS) $(WEB_LIBS)

test: all
	./test.sh
	python3 -I tests/api.py $(BUILD)
	python3 -I tests/vocab.py

bench: all
	./bench.sh

install: all
	install -d $(DESTDIR)$(PREFIX)/lib/vout $(DESTDIR)$(PREFIX)/bin
	install -m755 $(TARGETS) $(DESTDIR)$(PREFIX)/lib/vout/
	install -m755 run.sh $(DESTDIR)$(PREFIX)/lib/vout/run.sh

clean:
	rm -rf $(BUILD)

.PHONY: all test bench install clean
