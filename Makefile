CC      ?= gcc
PKGS     = wayland-client wayland-egl egl glesv2 libpipewire-0.3 xkbcommon zlib
CFLAGS  ?= -O2 -g
CFLAGS  += -std=c11 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE
CFLAGS  += $(shell pkg-config --cflags $(PKGS)) -Isrc -Ibuild/protocols
LDLIBS   = $(shell pkg-config --libs $(PKGS)) -lm -lpthread
TEST_LDLIBS = -lm

WP_DIR    = $(shell pkg-config --variable=pkgdatadir wayland-protocols)
PROTO_DIR = build/protocols

PROTO_HDR = $(PROTO_DIR)/xdg-shell-client-protocol.h \
            $(PROTO_DIR)/wlr-layer-shell-unstable-v1-client-protocol.h
PROTO_SRC = $(PROTO_DIR)/xdg-shell-protocol.c \
            $(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.c

SRC = src/main.c src/platform_wayland.c src/audio_pipewire.c src/dsp.c \
      src/lang_lex.c src/lang_parse.c src/sigrt.c src/glslgen.c \
      src/stdlib_glsl.c src/gl_util.c src/render.c

OBJ = $(SRC:src/%.c=build/%.o) \
      build/xdg-shell-protocol.o build/wlr-layer-shell-unstable-v1-protocol.o

all: wayviz

wayviz: $(OBJ)
	$(CC) -o $@ $(OBJ) $(LDLIBS)

# convenience: generate protocol glue without building wayviz
protocols: $(PROTO_HDR) $(PROTO_SRC)

# The two protocols live in different source dirs, so map each target to its
# xml via a normal prerequisite ($< = the xml); two static pattern rules then
# share one recipe per scanner mode (client-header for .h, private-code for .c).
$(PROTO_DIR)/xdg-shell-client-protocol.h: $(WP_DIR)/stable/xdg-shell/xdg-shell.xml
$(PROTO_DIR)/xdg-shell-protocol.c: $(WP_DIR)/stable/xdg-shell/xdg-shell.xml
$(PROTO_DIR)/wlr-layer-shell-unstable-v1-client-protocol.h: protocols/wlr-layer-shell-unstable-v1.xml
$(PROTO_DIR)/wlr-layer-shell-unstable-v1-protocol.c: protocols/wlr-layer-shell-unstable-v1.xml

$(PROTO_HDR): | $(PROTO_DIR)
	wayland-scanner client-header $< $@

$(PROTO_SRC): | $(PROTO_DIR)
	wayland-scanner private-code $< $@

$(PROTO_DIR):
	@mkdir -p $@

build/%.o: src/%.c | $(PROTO_HDR) build
	$(CC) $(CFLAGS) -MMD -MP -c $< -o $@

build/%.o: $(PROTO_DIR)/%.c | build
	$(CC) $(CFLAGS) -Wno-pedantic -c $< -o $@

build:
	@mkdir -p $@

# Language/DSP unit tests (no GL or Wayland needed)
TEST_OBJ = build/lang_lex.o build/lang_parse.o build/sigrt.o build/dsp.o
test: build/test_lang
	./build/test_lang

build/test_lang: tests/test_lang.c $(TEST_OBJ) | build
	$(CC) $(CFLAGS) -MMD -MP -o $@ $< $(TEST_OBJ) $(TEST_LDLIBS)

clean:
	rm -rf build wayviz

install: wayviz
	install -Dm755 wayviz $(DESTDIR)/usr/local/bin/wayviz
	install -d $(DESTDIR)/usr/local/share/wayviz/presets
	install -m644 presets/*.wvz $(DESTDIR)/usr/local/share/wayviz/presets/

-include build/*.d

.PHONY: all protocols test clean install
