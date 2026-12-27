HOST_ARCH := $(shell uname -m)
ARCH ?= aarch64
SYSROOT ?= /tmp/x662-sysroot
PREFIX ?= /usr/local
DEPLOY_HOST ?= root@172.16.42.1

VERSION ?= v1.0.0
PORTABLE ?= 0
INSTALL_PREFIX ?= $(PREFIX)
APP_BIN = zedcord

ifeq ($(ARCH),aarch64)
ifneq ($(HOST_ARCH),aarch64)
CC = aarch64-linux-gnu-gcc
CXX = aarch64-linux-gnu-g++
PKG_CONFIG = PKG_CONFIG_LIBDIR=$(SYSROOT)/usr/lib/pkgconfig:$(SYSROOT)/usr/share/pkgconfig PKG_CONFIG_SYSROOT_DIR=$(SYSROOT) pkg-config
SYSROOT_FLAGS = --sysroot=$(SYSROOT)
WP = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
CROSS_AARCH64 = 1
else
CC ?= cc
CXX ?= c++
PKG_CONFIG = pkg-config
SYSROOT_FLAGS =
WP = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
CROSS_AARCH64 = 0
endif
else
CC ?= cc
CXX ?= c++
PKG_CONFIG = pkg-config
SYSROOT_FLAGS =
WP = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
CROSS_AARCH64 = 0
endif

CFLAGS ?= -O3 -flto -funwind-tables
CXXFLAGS ?= -O3 -std=c++17 -fexceptions -funwind-tables
WARN = -std=c11 -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers

XDG_XML = $(WP)/stable/xdg-shell/xdg-shell.xml
VP_XML = $(WP)/stable/viewporter/viewporter.xml
TI_XML = $(WP)/unstable/text-input/text-input-unstable-v3.xml

PKGS = xkbcommon wayland-client wayland-egl egl glesv2 cairo pangocairo pangoft2 freetype2 harfbuzz fontconfig libpng libjpeg libcurl json-c sqlite3 openssl zlib libqrencode dbus-1 libwebp libwebpdemux libpipewire-0.3 opus ogg
FFMPEG_PKGS = libavcodec libavformat libavutil libswscale libswresample

PROTO_HEADERS = \
	core/xdg-shell-client-protocol.h \
	core/viewporter-client-protocol.h \
	core/text-input-unstable-v3-client-protocol.h

PROTO_SRCS = \
	core/xdg-shell-protocol.c \
	core/viewporter-protocol.c \
	core/text-input-unstable-v3-protocol.c

CORE_SRCS = \
	core/zrnmetrocore.c \
	core/zrnmetrogpu.c \
	$(PROTO_SRCS) \
	retro/dotmatrix.c \
	retro/dm-chrome.c \
	retro/dm-wrap.c

APP_SRCS = \
	src/main.c \
	src/perf.c \
	src/input_resampler.c \
	src/wp81_anim.c \
	src/proto_lite.c \
	src/text_spans.c \
	src/gpu_batch.c \
	src/wp81_icons.c \
	src/gpu_text.c \
	src/async_snap.c \
	src/platform.c \
	src/store.c \
	src/fake_nitro.c \
	src/ffmpeg_dyn.c \
	src/media.c \
	src/auth_qr.c \
	src/rest.c \
	src/gateway.c \
	src/ui_login.c \
	src/ui_pivot_nav.c \
	src/ui_pivot.c \
	src/ui_embed.c \
	src/ui_picker.c \
	src/ui_profile_card.c \
	src/ui_chat.c \
	src/ui_boards.c \
	src/ui_media.c \
	src/ui_file_picker.c \
	src/audio_msg.c

DM_WRAP_LDFLAGS = -Wl,--wrap=cairo_fill,--wrap=cairo_fill_preserve,--wrap=cairo_stroke,--wrap=cairo_stroke_preserve,--wrap=cairo_paint
ifeq ($(PORTABLE),1)
PORTABLE_LDFLAGS = -Wl,-rpath,'$$ORIGIN/../lib'
else
PORTABLE_LDFLAGS =
endif

PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS) $(FFMPEG_PKGS))
PKG_LIBS := $(shell $(PKG_CONFIG) --libs $(PKGS))

ifeq ($(CROSS_AARCH64),1)
ifneq ($(wildcard $(SYSROOT)/usr/local/lib/librlottie.a),)
RLOTTIE_CFLAGS = -DHAVE_RLOTTIE=1 -I$(SYSROOT)/usr/local/include
RLOTTIE_LIBS = $(SYSROOT)/usr/local/lib/librlottie.a -lstdc++
else
RLOTTIE_CFLAGS =
RLOTTIE_LIBS = -lstdc++
endif
else
ifeq ($(shell $(PKG_CONFIG) --exists rlottie && echo yes),yes)
RLOTTIE_CFLAGS = -DHAVE_RLOTTIE=1 $(shell $(PKG_CONFIG) --cflags rlottie)
RLOTTIE_LIBS = $(shell $(PKG_CONFIG) --libs rlottie) -lstdc++
else
RLOTTIE_CFLAGS =
RLOTTIE_LIBS = -lstdc++
endif
endif

SHIM_OBJ = build/rlottie_shim.o

all: $(APP_BIN)

core/xdg-shell-client-protocol.h:
	wayland-scanner client-header $(XDG_XML) $@

core/xdg-shell-protocol.c:
	wayland-scanner private-code $(XDG_XML) $@

core/viewporter-client-protocol.h:
	wayland-scanner client-header $(VP_XML) $@

core/viewporter-protocol.c:
	wayland-scanner private-code $(VP_XML) $@

core/text-input-unstable-v3-client-protocol.h:
	wayland-scanner client-header $(TI_XML) $@

core/text-input-unstable-v3-protocol.c:
	wayland-scanner private-code $(TI_XML) $@

APP_HDRS = \
	src/zedcord_platform.h \
	src/ztdiscord.h \
	src/ffmpeg_dyn.h \
	src/media.h \
	src/fake_nitro.h \
	src/ui_bar_metrics.h \
	src/ui_file_picker.h \
	src/rlottie_shim.h \
	src/gpu_batch.h \
	src/wp81_fa_atlas_data.h \
	src/wp81_icons.h \
	src/gpu_text.h \
	src/async_snap.h \
	src/input_resampler.h \
	src/wp81_anim.h \
	src/proto_lite.h \
	src/text_spans.h \
	src/ui_pivot_nav.h \
	src/ui_embed.h \
	src/ui_picker.h \
	src/ui_profile_card.h

src/wp81_fa_atlas_data.h: | tools/bake_fa_icons.py
	python3 tools/bake_fa_icons.py --out $@

$(SHIM_OBJ): src/rlottie_shim.cpp src/rlottie_shim.h
	@mkdir -p build
	$(CXX) $(SYSROOT_FLAGS) $(CXXFLAGS) -Isrc $(RLOTTIE_CFLAGS) -c src/rlottie_shim.cpp -o $@

$(APP_BIN): $(APP_SRCS) $(APP_HDRS) $(SHIM_OBJ) core/zrnmetrocore.h core/ztlivetile.h $(PROTO_HEADERS) $(CORE_SRCS)
	$(CC) $(SYSROOT_FLAGS) $(CFLAGS) $(WARN) -Icore -Isrc $(PKG_CFLAGS) $(RLOTTIE_CFLAGS) \
		-o $@ $(APP_SRCS) $(CORE_SRCS) $(SHIM_OBJ) $(DM_WRAP_LDFLAGS) $(PORTABLE_LDFLAGS) -rdynamic $(PKG_LIBS) $(RLOTTIE_LIBS) -ldl -lm -lpthread

install: $(APP_BIN)
	install -Dm755 $(APP_BIN) $(DESTDIR)$(INSTALL_PREFIX)/bin/$(APP_BIN)
	install -Dm644 packaging/zedcord.desktop $(DESTDIR)$(INSTALL_PREFIX)/share/applications/zedcord.desktop
	install -Dm644 packaging/zedcord.svg $(DESTDIR)$(INSTALL_PREFIX)/share/icons/hicolor/scalable/apps/zedcord.svg

uninstall:
	rm -f $(DESTDIR)$(INSTALL_PREFIX)/bin/$(APP_BIN) $(DESTDIR)$(INSTALL_PREFIX)/share/applications/zedcord.desktop $(DESTDIR)$(INSTALL_PREFIX)/share/icons/hicolor/scalable/apps/zedcord.svg

dist-ztos: $(APP_BIN)
	@rm -rf dist/zedcord-$(VERSION)-ztos-aarch64
	@mkdir -p dist/zedcord-$(VERSION)-ztos-aarch64/bin dist/zedcord-$(VERSION)-ztos-aarch64/share/applications dist/zedcord-$(VERSION)-ztos-aarch64/share/icons/hicolor/scalable/apps
	install -m755 $(APP_BIN) dist/zedcord-$(VERSION)-ztos-aarch64/bin/$(APP_BIN)
	install -m644 packaging/zedcord-ztos.desktop dist/zedcord-$(VERSION)-ztos-aarch64/share/applications/zedcord.desktop
	install -m644 packaging/zedcord.svg dist/zedcord-$(VERSION)-ztos-aarch64/share/icons/hicolor/scalable/apps/zedcord.svg
	tar -C dist -czf dist/zedcord-$(VERSION)-ztos-aarch64.tar.gz zedcord-$(VERSION)-ztos-aarch64
	@rm -rf dist/zedcord-$(VERSION)-ztos-aarch64
	@sha256sum dist/zedcord-$(VERSION)-ztos-aarch64.tar.gz

dist-linux:
	$(MAKE) ARCH=$(ARCH) PORTABLE=1 $(APP_BIN)
	./packaging/bundle-linux.sh --binary ./$(APP_BIN) --version $(VERSION) --arch $(ARCH) --out dist

test:
	@mkdir -p build
	$(CC) -std=c11 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Wno-unused-parameter -Isrc -Icore \
		$(PKG_CFLAGS) tests/test_v100_release.c src/platform.c -o build/test_v100_release \
		$(shell $(PKG_CONFIG) --libs dbus-1 openssl)
	./build/test_v100_release

deploy: $(APP_BIN)
	scp $(APP_BIN) $(DEPLOY_HOST):$(PREFIX)/bin/$(APP_BIN).new && \
	ssh $(DEPLOY_HOST) 'mv $(PREFIX)/bin/$(APP_BIN).new $(PREFIX)/bin/$(APP_BIN) && chmod 755 $(PREFIX)/bin/$(APP_BIN)'

clean:
	rm -rf $(APP_BIN) ztdiscord build dist $(PROTO_HEADERS) $(PROTO_SRCS)

.PHONY: all install uninstall dist-ztos dist-linux test deploy clean
