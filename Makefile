CC ?= gcc
PREFIX ?= /usr/local
DATADIR ?= /usr/share
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE -DWLR_USE_UNSTABLE -MMD -MP -ffunction-sections -fdata-sections

PKG_PATHS := $(CURDIR)/deps/local/lib/pkgconfig:$(CURDIR)/deps/local/lib64/pkgconfig:/usr/local/lib/pkgconfig:/usr/local/lib64/pkgconfig:$(HOME)/.local/lib/pkgconfig:$(PKG_CONFIG_PATH)
PKGS := scenefx-0.5 wlroots-0.20 wayland-server xkbcommon json-c libinput libdrm gdk-pixbuf-2.0 gio-2.0 gio-unix-2.0 xcb xcb-icccm xcb-ewmh pixman-1 lua

SKIP_DEP_CHECK_GOALS := clean deps uninstall settings screenshot polkit aura-connect install-whitesur
ifeq ($(filter $(SKIP_DEP_CHECK_GOALS),$(MAKECMDGOALS)),)
ifneq ($(shell PKG_CONFIG_PATH="$(PKG_PATHS)" pkg-config --exists $(PKGS) && echo ok),ok)
$(info Missing required pkg-config packages:)
$(info $(shell PKG_CONFIG_PATH="$(PKG_PATHS)" pkg-config --print-errors --exists $(PKGS) 2>&1))
$(error Run 'make deps' to build scenefx-0.5 locally, or install the missing *-dev packages first.)
endif
endif

INCLUDES = -Isrc -Ideps/nanovg $(shell PKG_CONFIG_PATH="$(PKG_PATHS)" pkg-config --cflags $(PKGS))
LIBS = $(shell PKG_CONFIG_PATH="$(PKG_PATHS)" pkg-config --libs $(PKGS)) -lGLESv2 -Wl,--gc-sections -Wl,-rpath,$(CURDIR)/deps/local/lib -Wl,-rpath,$(PREFIX)/lib -lm -lpthread -lpam -ldl -rdynamic

SCENEFX_INC_DIR := $(shell PKG_CONFIG_PATH="$(PKG_PATHS)" pkg-config --variable=includedir scenefx-0.5 2>/dev/null)
HAS_LIQUID_GLASS := $(shell grep -q 'wlr_scene_blur_set_liquid_glass' "$(SCENEFX_INC_DIR)/scenefx-0.5/scenefx/types/wlr_scene.h" 2>/dev/null && echo 1 || echo 0)
ifeq ($(HAS_LIQUID_GLASS),1)
CFLAGS += -DHAVE_SCENEFX_LIQUID_GLASS=1
else
CFLAGS += -include src/compat/scenefx_compat.h
endif

SRCS = src/main.c \
       src/gestures/physics.c \
       src/gestures/gesture_engine.c \
       src/config/config.c \
       src/config/config_cli.c \
       src/config/config_conf.c \
       src/config/style_css.c \
       src/render/nvg_buffer.c \
       deps/nanovg/nanovg.c \
       src/util/apps.c \
       src/ext/extension.c \
       src/shell/wallpaper.c \
       src/shell/desktop_icons.c \
       src/shell/widgets.c \
       src/shell/topbar.c \
       src/shell/dock.c \
       src/shell/mission_control.c \
       src/shell/launchpad.c \
       src/shell/control_center.c \
       src/shell/osd.c \
       src/shell/window_switcher.c \
       src/shell/clipboard_menu.c \
       src/shell/screenshot.c \
       src/shell/notifications.c \
       src/shell/music_pill.c \
       src/shell/lockscreen.c \
       src/window/xdg_shell.c \
       src/window/workspace.c \
       src/window/xwayland.c

OBJS = $(SRCS:.c=.o)
DEPS = $(OBJS:.o=.d)
TARGET = aurade

SETTINGS = settings/aurade-settings
SCREENSHOT = screenshot/aurade-screenshot
POLKIT = polkit/aurade-polkit-agent
AURA_CONNECT = aura-connect/linux/aura_connect

all: $(TARGET) $(SETTINGS) $(SCREENSHOT) $(POLKIT) $(AURA_CONNECT)

deps:
	./scripts/install-deps.sh

$(TARGET): $(OBJS)
	$(CC) $(OBJS) $(LIBS) -o $(TARGET)

$(SETTINGS): src/config/config.o src/gestures/physics.o settings/main.c settings/pages.c settings/ui_helpers.c settings/settings.h settings/css.h
	$(MAKE) -C settings

$(SCREENSHOT): screenshot/main.c screenshot/Makefile
	$(MAKE) -C screenshot

$(POLKIT): polkit/main.c polkit/Makefile
	$(MAKE) -C polkit

$(AURA_CONNECT): aura-connect/linux/aura_connect_main.c aura-connect/linux/aura_connect_daemon.c aura-connect/linux/aura_connect_ui.c aura-connect/linux/pw_camera.c aura-connect/linux/pw_camera.h aura-connect/linux/Makefile
	$(MAKE) -C aura-connect/linux

# Deterministic gesture-recogniser tests (no touchpad required).
GESTURE_SIM = tools/gesture_sim

$(GESTURE_SIM): tools/gesture_sim.c src/gestures/gesture_engine.c src/gestures/gesture_engine.h
	$(CC) $(CFLAGS) $(INCLUDES) tools/gesture_sim.c src/gestures/gesture_engine.c $(LIBS) -o $(GESTURE_SIM)

test-gestures: $(GESTURE_SIM)
	./$(GESTURE_SIM)


settings: $(SETTINGS)

screenshot: $(SCREENSHOT)

polkit: $(POLKIT)

aura-connect: $(AURA_CONNECT)

install: all
	install -Dm755 $(TARGET) "$(DESTDIR)$(PREFIX)/bin/$(TARGET)"
	install -Dm755 $(SETTINGS) "$(DESTDIR)$(PREFIX)/bin/aurade-settings"
	install -Dm755 $(SCREENSHOT) "$(DESTDIR)$(PREFIX)/bin/aurade-screenshot"
	install -Dm755 $(POLKIT) "$(DESTDIR)$(PREFIX)/bin/aurade-polkit-agent"
	install -Dm755 $(AURA_CONNECT) "$(DESTDIR)$(PREFIX)/bin/aura_connect"
	ln -sf aura_connect "$(DESTDIR)$(PREFIX)/bin/aura-connect"
	install -Dm755 session/aurade-session "$(DESTDIR)$(PREFIX)/bin/aurade-session"
	install -Dm644 session/aurade.desktop "$(DESTDIR)$(DATADIR)/wayland-sessions/aurade.desktop"
	install -Dm644 settings/aurade-settings.desktop "$(DESTDIR)$(PREFIX)/share/applications/aurade-settings.desktop"
	install -Dm644 aura-connect/linux/aura-connect.desktop "$(DESTDIR)$(PREFIX)/share/applications/aura-connect.desktop"
	install -Dm644 assets/icons/aurade-settings.svg "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/aurade-settings.svg"
	install -Dm644 assets/icons/aurade-settings.svg "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/aurade-settings.svg"
	install -Dm644 assets/icons/aura-connect.svg "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/aura-connect.svg"
	install -Dm644 assets/design.lua "$(DESTDIR)$(DATADIR)/aurade/design.lua"
	install -Dm644 assets/icons/aura-connect.svg "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/aura-connect.svg"
	@if [ -f aura-connect/AuraConnect.apk ]; then \
		install -Dm644 aura-connect/AuraConnect.apk "$(DESTDIR)$(PREFIX)/share/aura-connect/AuraConnect.apk"; \
	fi
	@if [ -n "$(DESTDIR)" ] || [ "$$(id -u)" = "0" ]; then \
		install -d "$(DESTDIR)/etc/udev/rules.d" "$(DESTDIR)/etc/modules-load.d"; \
		printf 'KERNEL=="uinput", MODE="0660", GROUP="input", OPTIONS+="static_node=uinput"\n' > "$(DESTDIR)/etc/udev/rules.d/99-aurade-uinput.rules"; \
		printf 'uinput\n' > "$(DESTDIR)/etc/modules-load.d/uinput.conf"; \
		if [ -z "$(DESTDIR)" ]; then \
			udevadm control --reload-rules 2>/dev/null || true; \
			udevadm trigger --name-match=uinput 2>/dev/null || true; \
		fi; \
	fi
	@if [ -z "$(DESTDIR)" ] && command -v gtk-update-icon-cache >/dev/null 2>&1; then \
		gtk-update-icon-cache -f -t "$(DATADIR)/icons/hicolor" 2>/dev/null || true; \
		gtk-update-icon-cache -f -t "$(PREFIX)/share/icons/hicolor" 2>/dev/null || true; \
	fi
	@if ls "$(CURDIR)/deps/local/lib/libscenefx-0.5.so"* >/dev/null 2>&1; then \
		install -d "$(DESTDIR)$(PREFIX)/lib"; \
		cp -a "$(CURDIR)/deps/local/lib/libscenefx-0.5.so"* "$(DESTDIR)$(PREFIX)/lib/"; \
		if [ -z "$(DESTDIR)" ] && [ "$$(id -u)" = "0" ]; then ldconfig; fi; \
	fi

install-whitesur:
	@command -v git >/dev/null 2>&1 || { echo "git is required to install WhiteSur"; exit 1; }
	@tmp=$$(mktemp -d) && trap 'rm -rf "$$tmp"' EXIT && \
		git clone --depth 1 https://github.com/vinceliuice/WhiteSur-gtk-theme.git "$$tmp" && \
		if [ -n "$(DESTDIR)" ] || [ "$$(id -u)" = "0" ]; then \
			install -d "$(DESTDIR)$(DATADIR)/themes" && \
			"$$tmp/install.sh" -d "$(DESTDIR)$(DATADIR)/themes"; \
		else \
			mkdir -p "$(HOME)/.themes" && \
			"$$tmp/install.sh" -d "$(HOME)/.themes"; \
		fi

uninstall:
	rm -f "$(DESTDIR)$(PREFIX)/bin/$(TARGET)" \
	      "$(DESTDIR)$(PREFIX)/bin/aurade-settings" \
	      "$(DESTDIR)$(PREFIX)/bin/aurade-screenshot" \
	      "$(DESTDIR)$(PREFIX)/bin/aurade-polkit-agent" \
	      "$(DESTDIR)$(PREFIX)/bin/aura_connect" \
	      "$(DESTDIR)$(PREFIX)/bin/aura-connect" \
	      "$(DESTDIR)$(PREFIX)/bin/aurade-session" \
	      "$(DESTDIR)$(DATADIR)/wayland-sessions/aurade.desktop" \
	      "$(DESTDIR)$(PREFIX)/share/applications/aurade-settings.desktop" \
	      "$(DESTDIR)$(PREFIX)/share/applications/aura-connect.desktop" \
	      "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/aurade-settings.svg" \
	      "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/aurade-settings.svg" \
	      "$(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/aura-connect.svg" \
	      "$(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/aura-connect.svg" \
	      "$(DESTDIR)$(PREFIX)/share/aura-connect/AuraConnect.apk" \
	      "$(DESTDIR)/etc/udev/rules.d/99-aurade-uinput.rules" \
	      "$(DESTDIR)/etc/modules-load.d/uinput.conf"

%.o: %.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

clean:
	rm -f $(OBJS) $(DEPS) $(TARGET) $(GESTURE_SIM)
	$(MAKE) -C settings clean
	$(MAKE) -C screenshot clean
	$(MAKE) -C polkit clean
	$(MAKE) -C aura-connect/linux clean

# Rebuild objects when any header they include changes (e.g. server.h layout).
-include $(DEPS)

.PHONY: all clean deps install install-whitesur uninstall test-gestures settings screenshot
