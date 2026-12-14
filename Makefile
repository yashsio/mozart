CXX      ?= g++
CXXFLAGS ?= -std=c++20 -O2 -flto -Wall -Wextra
LDFLAGS  ?=
LIBS     ?= -lftxui-component -lftxui-dom -lftxui-screen -lvlc
OBJS     := main.o player.o util.o config.o ui.o splash.o mpris.o ui_config.o

PKG_CONFIG ?= pkg-config
WAYLAND_SCANNER ?= wayland-scanner
WAYLAND_PKGS := wayland-client wayland-cursor cairo pangocairo gdk-pixbuf-2.0 xkbcommon wayland-protocols

# Wayland GUI is built when its dependencies are present (WAYLAND=0 forces
# off, WAYLAND=1 forces on). The TUI remains available with --tui.
WAYLAND ?= auto
ifeq ($(WAYLAND),auto)
  ifeq ($(shell $(PKG_CONFIG) --exists $(WAYLAND_PKGS) 2>/dev/null && echo yes),yes)
    WAYLAND := 1
  else
    WAYLAND := 0
  endif
endif

ifeq ($(WAYLAND),1)
XDG_SHELL_XML := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)/stable/xdg-shell/xdg-shell.xml
CXXFLAGS += -DMOZART_WAYLAND -Ibuild $(shell $(PKG_CONFIG) --cflags $(WAYLAND_PKGS))
LIBS += $(shell $(PKG_CONFIG) --libs $(WAYLAND_PKGS))
OBJS += wayland_ui.o build/xdg-shell-protocol.o
endif

UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Linux)
MPRIS ?= 1
else
MPRIS ?= 0
endif

ifneq ($(MPRIS),0)
CXXFLAGS += -DMPRIS_ENABLED
LIBS += -lsdbus-c++
else
CXXFLAGS += -Wno-unused-parameter
endif

all: mozart

mozart: $(OBJS)
	$(CXX) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)

build/xdg-shell-client-protocol.h: $(XDG_SHELL_XML)
	@mkdir -p build
	$(WAYLAND_SCANNER) client-header $(XDG_SHELL_XML) $@

build/xdg-shell-protocol.c: $(XDG_SHELL_XML)
	@mkdir -p build
	$(WAYLAND_SCANNER) public-code $(XDG_SHELL_XML) $@

# Generated protocol code is C and must be compiled as C: as C++ its
# const interface objects would get internal linkage and vanish.
build/xdg-shell-protocol.o: build/xdg-shell-protocol.c
	$(CC) -O2 -Wall $(shell $(PKG_CONFIG) --cflags wayland-client) -c -o $@ $<

main.o: main.cpp player.h ui.h config.h util.h mpris.h ui_config.h wayland_ui.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

player.o: player.cpp player.h util.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

util.o: util.cpp util.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

config.o: config.cpp config.h util.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

ui.o: ui.cpp ui.h splash.h player.h util.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

splash.o: splash.cpp splash.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

mpris.o: mpris.cpp mpris.h mpris_server.hpp player.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

ui_config.o: ui_config.cpp ui_config.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

wayland_ui.o: wayland_ui.cpp wayland_ui.h ui_config.h player.h util.h config.h build/xdg-shell-client-protocol.h
	$(CXX) $(CXXFLAGS) -c -o $@ $<

PREFIX ?= /usr/local

install: mozart
	install -Dm755 mozart $(DESTDIR)$(PREFIX)/bin/mozart
	install -Dm644 mozart.desktop $(DESTDIR)$(PREFIX)/share/applications/mozart.desktop
	install -Dm644 mozart.svg $(DESTDIR)$(PREFIX)/share/icons/hicolor/scalable/apps/mozart.svg

clean:
	rm -f mozart *.o
	rm -rf build

.PHONY: all clean install
