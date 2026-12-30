# GNU Makefile for standalone acme (SDL3)
#
# Prerequisites: gcc, SDL3, FreeType, fontconfig development libraries
# (plus HarfBuzz for glyph shaping; disable with USE_HARFBUZZ=0).
#
# Usage:
#   make                Build acme
#   make install        Install to ../../bin/
#   make clean          Remove build artifacts

# PLAN9 root (two levels up from src/cmd/acme-sdl3)
PLAN9 ?= $(realpath ../../..)
UNAME_S := $(shell uname -s)

ifneq (,$(findstring NT,$(UNAME_S)))
# MSYS2 toolchain prefix.  Defaults to /ucrt64; honors $MSYSTEM_PREFIX
# if set, so building from MINGW64 / CLANG64 still works.
MSYS_PREFIX ?= $(if $(MSYSTEM_PREFIX),$(MSYSTEM_PREFIX),/ucrt64)
CC = $(MSYS_PREFIX)/bin/gcc
PKG_CONFIG ?= $(MSYS_PREFIX)/bin/pkg-config
else ifeq ($(WIN_CROSS),1)
# Linux host cross-compiling to Windows: MSYS_PREFIX points at an
# unpacked UCRT64 sysroot tree; CC comes from the environment
# (x86_64-w64-mingw32-gcc).  No MSYS2 pkg-config exists here, so all
# pkg-config probes must fail cleanly and paths are supplied explicitly.
PKG_CONFIG ?= false
SDL3_CFLAGS := $(subst -I,-idirafter ,-I$(MSYS_PREFIX)/include)
SDL3_LDFLAGS :=
SDL3_IMAGE_CFLAGS :=
SDL3_IMAGE_LDFLAGS :=
FONTCONFIG_CFLAGS := $(subst -I,-idirafter ,-I$(MSYS_PREFIX)/include)
FONTCONFIG_LDFLAGS :=
FREETYPE_CFLAGS := -I$(MSYS_PREFIX)/include/freetype2
FREETYPE_LDFLAGS :=
USE_WAYLAND := 0
USE_X11 := 0
USE_HARFBUZZ ?= 0
ifeq ($(USE_HARFBUZZ),1)
HARFBUZZ_CFLAGS := -DHAVE_HARFBUZZ -idirafter $(MSYS_PREFIX)/include/harfbuzz
else
HARFBUZZ_CFLAGS :=
endif
HARFBUZZ_LDFLAGS :=
CC ?= x86_64-w64-mingw32-gcc
else ifeq ($(OSXCROSS),1)
# Linux host cross-compiling to macOS via osxcross.  Isolate pkg-config
# to OSX_PREFIX so host Linux .pc files (X11, Wayland, D-Bus, etc.) are
# never picked up.
OSX_PREFIX ?= $(PLAN9)/osxdeps/dest
CC ?= x86_64-apple-darwin20.4-clang
PKG_CONFIG ?= env PKG_CONFIG_PATH= PKG_CONFIG_LIBDIR=$(OSX_PREFIX)/lib/pkgconfig pkg-config
USE_WAYLAND := 0
USE_X11 := 0
USE_HARFBUZZ ?= 0
else
CC ?= cc
PKG_CONFIG ?= pkg-config
endif

USE_HARFBUZZ ?= $(shell $(PKG_CONFIG) --exists harfbuzz && echo 1 || echo 0)
USE_X11 ?= $(shell $(PKG_CONFIG) --exists x11 && echo 1 || echo 0)
USE_WAYLAND ?= $(shell $(PKG_CONFIG) --exists wayland-server wayland-protocols xkbcommon && which wayland-scanner >/dev/null 2>&1 && echo 1 || echo 0)

# GCC-only warning flags (clang does not support these)
GCC_WARN_FLAGS = \
	-Wno-array-parameter \
	-Wno-stringop-truncation \
	-Wno-stringop-overflow \
	-Wno-format-truncation \
	-Wno-unused-but-set-variable

ifeq ($(UNAME_S),Darwin)
FREETYPE_CFLAGS := $(shell $(PKG_CONFIG) --cflags freetype2 2>/dev/null || echo "-I/opt/homebrew/include/freetype2 -I/opt/homebrew/include")
FREETYPE_LDFLAGS := $(shell $(PKG_CONFIG) --libs freetype2 2>/dev/null || echo "-L/opt/homebrew/lib -lfreetype")
SDL3_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl3 2>/dev/null)
SDL3_LDFLAGS := $(shell $(PKG_CONFIG) --libs sdl3 2>/dev/null || echo "-lSDL3")
FONTCONFIG_CFLAGS := $(shell $(PKG_CONFIG) --cflags fontconfig 2>/dev/null)
FONTCONFIG_LDFLAGS := $(shell $(PKG_CONFIG) --libs fontconfig 2>/dev/null || echo "-lfontconfig")
SDL3_IMAGE_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl3-image 2>/dev/null)
SDL3_IMAGE_LDFLAGS := $(shell $(PKG_CONFIG) --libs sdl3-image 2>/dev/null || echo "-lSDL3_image")
ifeq ($(USE_HARFBUZZ),1)
HARFBUZZ_CFLAGS := -DHAVE_HARFBUZZ $(shell $(PKG_CONFIG) --cflags harfbuzz 2>/dev/null || echo "-I/opt/homebrew/include/harfbuzz")
HARFBUZZ_LDFLAGS := $(shell $(PKG_CONFIG) --libs harfbuzz 2>/dev/null || echo "-L/opt/homebrew/lib -lharfbuzz")
endif
PLATFORM_WARN_FLAGS =
PLATFORM_LDFLAGS = -lm -lpthread -framework CoreFoundation
else ifeq ($(OSXCROSS),1)
FREETYPE_CFLAGS := $(shell $(PKG_CONFIG) --cflags freetype2 2>/dev/null || echo "-I$(OSX_PREFIX)/include/freetype2 -I$(OSX_PREFIX)/include")
FREETYPE_LDFLAGS := $(shell $(PKG_CONFIG) --static --libs freetype2 2>/dev/null || echo "-L$(OSX_PREFIX)/lib -lfreetype")
SDL3_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl3 2>/dev/null || echo "-I$(OSX_PREFIX)/include")
SDL3_LDFLAGS := $(shell $(PKG_CONFIG) --static --libs sdl3 2>/dev/null || echo "-L$(OSX_PREFIX)/lib -lSDL3")
FONTCONFIG_CFLAGS := $(shell $(PKG_CONFIG) --cflags fontconfig 2>/dev/null || echo "-I$(OSX_PREFIX)/include")
FONTCONFIG_LDFLAGS := $(shell $(PKG_CONFIG) --static --libs fontconfig 2>/dev/null || echo "-L$(OSX_PREFIX)/lib -lfontconfig -lexpat")
SDL3_IMAGE_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl3-image 2>/dev/null || echo "-I$(OSX_PREFIX)/include")
SDL3_IMAGE_LDFLAGS := $(shell $(PKG_CONFIG) --static --libs sdl3-image 2>/dev/null || echo "-L$(OSX_PREFIX)/lib -lSDL3_image")
ifeq ($(USE_HARFBUZZ),1)
HARFBUZZ_CFLAGS := -DHAVE_HARFBUZZ $(shell $(PKG_CONFIG) --cflags harfbuzz 2>/dev/null || echo "-I$(OSX_PREFIX)/include/harfbuzz")
HARFBUZZ_LDFLAGS := $(shell $(PKG_CONFIG) --static --libs harfbuzz 2>/dev/null || echo "-L$(OSX_PREFIX)/lib -lharfbuzz")
endif
PLATFORM_WARN_FLAGS =
PLATFORM_LDFLAGS = -lm -lpthread -liconv -lexpat -framework CoreFoundation
else ifeq ($(WIN_CROSS),1)
# cross: suppress pkg-config-driven flags entirely (set in WIN_CROSS
# block above); platform-specific extensions are unnecessary here.
PLATFORM_WARN_FLAGS =
PLATFORM_LDFLAGS =
else ifneq (,$(findstring NT,$(UNAME_S)))
# Use -idirafter so MSYS2 toolchain headers don't shadow MSYS system
# headers.  -idirafter is searched AFTER standard system includes, so
# /usr/include/pthread.h is found before $(MSYS_PREFIX)/include/pthread.h.
FREETYPE_CFLAGS := $(subst -I,-idirafter ,$(shell $(PKG_CONFIG) --cflags freetype2 2>/dev/null))
FREETYPE_LDFLAGS := $(shell $(PKG_CONFIG) --libs freetype2 2>/dev/null || echo "-lfreetype")
SDL3_CFLAGS := $(subst -I,-idirafter ,$(shell $(PKG_CONFIG) --cflags sdl3 2>/dev/null))
SDL3_LDFLAGS := $(shell $(PKG_CONFIG) --libs sdl3 2>/dev/null || echo "-lSDL3")
FONTCONFIG_CFLAGS := $(subst -I,-idirafter ,$(shell $(PKG_CONFIG) --cflags fontconfig 2>/dev/null))
FONTCONFIG_LDFLAGS := $(shell $(PKG_CONFIG) --libs fontconfig 2>/dev/null || echo "-lfontconfig")
SDL3_IMAGE_CFLAGS := $(subst -I,-idirafter ,$(shell $(PKG_CONFIG) --cflags sdl3-image 2>/dev/null))
SDL3_IMAGE_LDFLAGS := $(shell $(PKG_CONFIG) --static --libs sdl3-image 2>/dev/null || echo "-lSDL3_image")
ifeq ($(USE_HARFBUZZ),1)
HARFBUZZ_CFLAGS := -DHAVE_HARFBUZZ $(subst -I,-idirafter ,$(shell $(PKG_CONFIG) --cflags harfbuzz 2>/dev/null))
HARFBUZZ_LDFLAGS :=
endif
PLATFORM_WARN_FLAGS = $(GCC_WARN_FLAGS)
PLATFORM_LDFLAGS = -lm -lws2_32
else
FREETYPE_CFLAGS = -I/usr/include/freetype2
FREETYPE_LDFLAGS = -lfreetype
SDL3_CFLAGS =
SDL3_LDFLAGS = -lSDL3
FONTCONFIG_CFLAGS =
FONTCONFIG_LDFLAGS = -lfontconfig
SDL3_IMAGE_CFLAGS := $(shell $(PKG_CONFIG) --cflags sdl3-image 2>/dev/null)
SDL3_IMAGE_LDFLAGS := $(shell $(PKG_CONFIG) --libs sdl3-image 2>/dev/null || echo "-lSDL3_image")
ifeq ($(USE_X11),1)
X11_CFLAGS := -DHAVE_X11 $(shell $(PKG_CONFIG) --cflags x11 2>/dev/null)
X11_LDFLAGS := $(shell $(PKG_CONFIG) --libs x11 2>/dev/null || echo "-lX11")
# X-Resource extension (optional): lets the embedder learn a window's true
# kernel PID from the X server (XResQueryClientIds) when the client never
# sets _NET_WM_PID (e.g. mupdf).  Disabled gracefully when unavailable.
ifeq ($(shell $(PKG_CONFIG) --exists xres && echo 1 || echo 0),1)
X11_CFLAGS += -DHAVE_XRES $(shell $(PKG_CONFIG) --cflags xres 2>/dev/null)
X11_LDFLAGS += $(shell $(PKG_CONFIG) --libs xres 2>/dev/null || echo "-lXRes")
endif
# XTest extension (optional): synthesizes real key events (Ctrl+V / Delete)
# inside the embedded window for Paste.  Disabled gracefully when unavailable.
ifeq ($(shell $(PKG_CONFIG) --exists xtst && echo 1 || echo 0),1)
X11_CFLAGS += -DHAVE_XTST $(shell $(PKG_CONFIG) --cflags xtst 2>/dev/null)
X11_LDFLAGS += $(shell $(PKG_CONFIG) --libs xtst 2>/dev/null || echo "-lXtst")
endif
# XInput2 extension (optional): lets devdraw grab the pointer via XIGrabDevice
# when SDL3 uses XI2, keeping embedded child windows from stealing pointer
# events mid-drag.  Falls back to core XGrabPointer when unavailable.
ifeq ($(shell $(PKG_CONFIG) --exists xi && echo 1 || echo 0),1)
X11_CFLAGS += -DHAVE_XI2 $(shell $(PKG_CONFIG) --cflags xi 2>/dev/null)
X11_LDFLAGS += $(shell $(PKG_CONFIG) --libs xi 2>/dev/null || echo "-lXi")
endif
endif
ifeq ($(USE_WAYLAND),1)
WAYLAND_PROTOCOLS_DIR := $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
XDG_SHELL_XML := $(WAYLAND_PROTOCOLS_DIR)/stable/xdg-shell/xdg-shell.xml
PRIMARY_SEL_XML := $(WAYLAND_PROTOCOLS_DIR)/unstable/primary-selection/primary-selection-unstable-v1.xml
WAYLAND_CFLAGS := -DHAVE_WAYLAND $(shell $(PKG_CONFIG) --cflags wayland-server wayland-client xkbcommon)
WAYLAND_LDFLAGS := $(shell $(PKG_CONFIG) --libs wayland-server wayland-client xkbcommon)
WAYLAND_GEN_OBJ := xdg-shell-protocol.o
DEVDRAW_EXTRA_OBJS := sdl3-icon-wayland.o
FOREIGN_OBJS += toplevel-icon-protocol.o
FOREIGN_OBJS += appmenu-protocol.o
FOREIGN_OBJS += gtk-shell-protocol.o
FOREIGN_OBJS += primary-selection-unstable-v1-protocol.o
FOREIGN_OBJS += cursor-shape-v1-protocol.o
endif

# D-Bus application menu integration
# foreign-menu.o is built on EVERY platform: it carries real dbus
# wiring when dbus-1.pc exists, and stub implementations of its API
# otherwise (its #else branch).  Skipping it on Windows left
# foreign_menu_exec/_get_tag undefined at link (the Windows error).
DBUS_EXISTS := $(shell $(PKG_CONFIG) --exists dbus-1 && echo 1)
ifeq ($(DBUS_EXISTS),1)
FOREIGN_CFLAGS += -DHAVE_DBUS $(shell $(PKG_CONFIG) --cflags dbus-1)
FOREIGN_LIBS   += $(shell $(PKG_CONFIG) --libs dbus-1)
endif
# NB: foreign-menu.o comes via LOCAL_SRC (LOCAL_OBJ).  Do NOT also add it
# here — double membership produced 'multiple definition' link errors.
ifneq ($(DEVDRAW_EXTRA_OBJS),)
$(DEVDRAW_EXTRA_OBJS): %.o: ../devdraw/%.c toplevel-icon-protocol.h
	$(CC) $(CFLAGS) -I. $<
endif
ifeq ($(USE_HARFBUZZ),1)
HARFBUZZ_CFLAGS := -DHAVE_HARFBUZZ $(shell $(PKG_CONFIG) --cflags harfbuzz 2>/dev/null || echo "-I/usr/include/harfbuzz")
HARFBUZZ_LDFLAGS := $(shell $(PKG_CONFIG) --libs harfbuzz 2>/dev/null || echo "-lharfbuzz")
endif
PLATFORM_WARN_FLAGS = $(GCC_WARN_FLAGS)
PLATFORM_LDFLAGS = -lm -lutil -lresolv -lpthread -ldl
endif

CFLAGS = -O2 -c \
	-I$(PLAN9)/include \
	-I$(DEVDRAW) \
	$(EXTRA_CFLAGS) \
	$(FREETYPE_CFLAGS) \
	$(HARFBUZZ_CFLAGS) \
	$(SDL3_CFLAGS) \
	$(SDL3_IMAGE_CFLAGS) \
	$(X11_CFLAGS) \
	$(WAYLAND_CFLAGS) \
	$(FOREIGN_CFLAGS) \
	$(FONTCONFIG_CFLAGS) \
	-Wall \
	$(PLATFORM_WARN_FLAGS) \
	-Wno-parentheses \
	-Wno-missing-braces \
	-Wno-switch \
	-Wno-comment \
	-Wno-sign-compare \
	-Wno-unknown-pragmas \
	-Wno-misleading-indentation \
	-Wno-deprecated-declarations \
	-fno-omit-frame-pointer \
	-fsigned-char \
	-fno-common \
	-std=gnu11 \
	-ggdb

ifneq (,$(findstring NT,$(UNAME_S)))
# Windows: static linking, standalone .exe with no DLL dependencies
# beyond Windows system DLLs.  All transitive deps listed explicitly.
# Repeat -lfreetype after -lharfbuzz to resolve hb-ft -> FT_* symbols.
LDFLAGS = -static -L$(PLAN9)/lib -L$(MSYS_PREFIX)/lib \
	-lsec -lauth -lauthsrv -lmemdraw -lndb -lplumb \
	-lmemlayer -lframe -ldraw -l9pclient -lip -lmp -lmux \
	-lthread -lregexp9 -lcomplete -lbio -l9 -lthread -l9 -lsec -l9 \
	-lSDL3 -lSDL3_image $(EXTRA_LIBS) -lfontconfig -lfreetype \
	-lharfbuzz -lfreetype -lgraphite2 -lglib-2.0 \
	-lexpat -lbrotlidec -lbrotlicommon -lbz2 -lpng16 -lz -lintl -liconv \
	-lpcre2-8 \
	-lm -lpthread -lstdc++ \
	-lkernel32 -luser32 -lgdi32 -lwinmm -limm32 -lole32 -loleaut32 \
	-lversion -luuid -ladvapi32 -lsetupapi -lshell32 -ldinput8 \
	-lusp10 -lrpcrt4 -ldwrite -lws2_32 \
	-mwindows -static-libgcc -static-libstdc++

TARGET = $(PLAN9)/bin/acme.exe
LINK_OBJS = $(OBJS)
else ifeq ($(WIN_CROSS),1)
# Linux-host cross to Windows (llvm-mingw): do NOT pass -L$(MSYS_PREFIX)/lib
# globally (MSYS2's CRT archives shadow llvm-mingw's __xp_a/__xp_z).
# CI passes MSYS2 static archives as full paths in EXTRA_LIBS.
# -static already enforces static runtime; omit -static-libstdc++ (unused in clang C mode).
LDFLAGS = -static -L$(PLAN9)/lib \
	-lsec -lauth -lauthsrv -lmemdraw -lndb -lplumb \
	-lmemlayer -lframe -ldraw -l9pclient -lip -lmp -lmux \
	-lthread -lregexp9 -lcomplete -lbio -l9 -lthread -l9 -lsec -l9 \
	$(EXTRA_LIBS) \
	$(FONTCONFIG_LDFLAGS) $(FREETYPE_LDFLAGS) $(HARFBUZZ_LDFLAGS) \
	-lws2_32 -lwinmm -lole32 -loleaut32 -lversion -luuid -lrpcrt4 \
	-ladvapi32 -lsetupapi -lshell32 -lshlwapi -limm32 -lgdi32 -luser32 \
	-lkernel32 -lbcrypt -ldwrite -ldinput8 -lusp10 -lcfgmgr32 -lntdll \
	-lm -lpthread -lstdc++ \
	-mwindows

# PE resource: embeds acme.ico as icon group id 1 so explorer.exe
# (not just taskbar/Alt-Tab) shows the anvil in file listings.
WINDRES ?= x86_64-w64-mingw32-windres
WINRES := acme_res.o

acme_res.o: acme.rc acme.ico
	$(WINDRES) -O coff -o $@ $<

TARGET = $(PLAN9)/bin/acme.exe
LINK_OBJS = $(OBJS) $(WINRES)
else
SDL3_LDFLAGS_FIXED := $(SDL3_LDFLAGS)

# Place HARFBUZZ_LDFLAGS and FREETYPE_LDFLAGS after -ldraw so static
# archive references from libdraw/hbshape.o resolve cleanly on GNU ld.
LDFLAGS = -L$(PLAN9)/lib \
	$(SDL3_IMAGE_LDFLAGS) $(SDL3_LDFLAGS_FIXED) $(FONTCONFIG_LDFLAGS) $(FREETYPE_LDFLAGS) -lz \
	$(X11_LDFLAGS) \
	$(WAYLAND_LDFLAGS) \
	$(FOREIGN_LIBS) \
	$(EXTRA_LIBS) \
	-lsec -lauth -lauthsrv -lmemdraw -lndb -lplumb \
	-lmemlayer -lframe -ldraw -l9pclient -lip -lmp -lmux \
	-lthread -lregexp9 -lcomplete -lbio -l9 -lthread -l9 -lsec -l9 \
	$(HARFBUZZ_LDFLAGS) $(FREETYPE_LDFLAGS) \
	$(PLATFORM_LDFLAGS)

TARGET = $(PLAN9)/bin/acme
LINK_OBJS = $(OBJS)
endif

# Source directories
ACME = ../acme
DEVDRAW = ../devdraw
FONTSRV = ../fontsrv
LIBDRAW = ../../libdraw

# Local sources (in this directory)
LOCAL_SRC = drawbridge.c srv-direct.c look.c fsys.c \
	fontpipe.c openfont.c getsubfont.c \
	plumb-glue.c plumb-rules.c plumb-match.c win.c pipecmd.c \
	graphic.c sdlimg.c foreign.c foreign-x11.c foreign-wayland.c \
	foreign-win32.c foreign-menu.c

# Acme sources (from ../acme/)
ACME_SRC = acme.c addr.c buff.c cols.c dat.c desk.c disk.c ecmd.c edit.c \
	elog.c exec.c file.c logf.c regx.c rows.c scrl.c text.c \
	time.c util.c wind.c xfid.c book.c

# Devdraw sources (from ../devdraw/)
DEVDRAW_SRC = devdraw.c sdl3-draw.c sdl3-screen.c sdl3-icon-x11.c latin1.c mouseswap.c winsize.c

# Guard the default goal: helper/object rules must never shadow
# 'all' (they appear before it textually, and GNU make picks the first
# target as default unless told otherwise).
.DEFAULT_GOAL := all

# All object files
LOCAL_OBJ = $(LOCAL_SRC:.c=.o)
ACME_OBJ = $(ACME_SRC:.c=.o)
DEVDRAW_OBJ = $(DEVDRAW_SRC:.c=.o)
FONTSRV_OBJ = fontsrv-x11.o pjw.o

OBJS = $(LOCAL_OBJ) $(ACME_OBJ) $(DEVDRAW_OBJ) $(DEVDRAW_EXTRA_OBJS) $(FONTSRV_OBJ) $(WAYLAND_GEN_OBJ) $(FOREIGN_OBJS)

# Plan 9 archives from $(PLAN9)/lib, built by the top-level Makefile
# before this directory and linked below via -l<name>.  They are
# prerequisites of the link so that rebuilding a library relinks the
# binary; the object files above do not cover archive contents, and
# without this a library-only change silently leaves bin/acme stale.
# Keep in sync with the -l list in LDFLAGS (and the root LIBS list).
LIBARCHS = $(addprefix $(PLAN9)/lib/,lib9.a libbio.a libregexp9.a \
	libthread.a libmux.a lib9pclient.a libauth.a libauthsrv.a \
	libip.a libndb.a libsec.a libmp.a libcomplete.a libplumb.a \
	libdraw.a libmemdraw.a libmemlayer.a libframe.a)

all: $(TARGET)

$(TARGET): $(LINK_OBJS) $(LIBARCHS)
	@mkdir -p $(dir $@)
	$(CC) -o $@ $(LINK_OBJS) $(LDFLAGS)

# latin1.h is generated from lib/keyboard by the host tool mklatinkbd.
# When cross-compiling (WIN_CROSS / OSXCROSS), $(CC) produces a foreign
# binary that cannot run on the host; use the checked-in latin1.h.
MKLATINKBD = mklatinkbd-host
KEYBOARD = $(PLAN9)/lib/keyboard

ifeq ($(filter 1,$(WIN_CROSS) $(OSXCROSS)),)
$(MKLATINKBD): $(DEVDRAW)/mklatinkbd.c
	$(CC) -O2 -I$(PLAN9)/include -o $@ $< \
		-L$(PLAN9)/lib -lbio -l9 $(PLATFORM_LDFLAGS)

$(DEVDRAW)/latin1.h: $(MKLATINKBD) $(KEYBOARD)
	./$(MKLATINKBD) -r $(KEYBOARD) | sed 's/, }/ }/' > $@
else
$(DEVDRAW)/latin1.h:
	@if [ ! -s $@ ] && [ -f $(DEVDRAW)/mklatinkbd ] && [ "$(UNAME_S)" = "Linux" ]; then \
		chmod +x $(DEVDRAW)/mklatinkbd && \
		$(DEVDRAW)/mklatinkbd -r $(KEYBOARD) > $@.raw && \
		test -s $@.raw && \
		sed 's/, }/ }/' $@.raw > $@.tmp && \
		test -s $@.tmp && mv $@.tmp $@; \
		rm -f $@.raw $@.tmp; \
	fi
	@test -s $@ || { echo "error: $@ missing during cross-build (generate it on host before cross-compiling lib9/libbio)" >&2; exit 1; }
endif

latin1.o: $(DEVDRAW)/latin1.h

# Local sources with special include paths
look.o: look.c
	$(CC) $(CFLAGS) -I$(ACME) look.c

fsys.o: fsys.c
	$(CC) $(CFLAGS) -I$(ACME) fsys.c

fontpipe.o: fontpipe.c
	$(CC) $(CFLAGS) -I$(FONTSRV) fontpipe.c

getsubfont.o: getsubfont.c
	$(CC) $(CFLAGS) -I$(LIBDRAW) getsubfont.c

# Other local sources
drawbridge.o: drawbridge.c
	$(CC) $(CFLAGS) drawbridge.c

srv-direct.o: srv-direct.c
	$(CC) $(CFLAGS) srv-direct.c

openfont.o: openfont.c
	$(CC) $(CFLAGS) openfont.c

plumb-glue.o: plumb-glue.c
	$(CC) $(CFLAGS) plumb-glue.c

plumb-rules.o: plumb-rules.c
	$(CC) $(CFLAGS) plumb-rules.c

plumb-match.o: plumb-match.c
	$(CC) $(CFLAGS) plumb-match.c

win.o: win.c
	$(CC) $(CFLAGS) -I$(ACME) win.c

pipecmd.o: pipecmd.c
	$(CC) $(CFLAGS) -I$(ACME) pipecmd.c

graphic.o: graphic.c
	$(CC) $(CFLAGS) -I$(ACME) graphic.c

sdlimg.o: sdlimg.c
	$(CC) $(CFLAGS) sdlimg.c

foreign.o: foreign.c foreign-backend.h
	$(CC) $(CFLAGS) -I$(ACME) foreign.c

foreign-x11.o: foreign-x11.c foreign-backend.h
	$(CC) $(CFLAGS) foreign-x11.c

foreign-win32.o: foreign-win32.c foreign-backend.h ../devdraw/appicon.h
	$(CC) $(CFLAGS) foreign-win32.c

ifeq ($(USE_WAYLAND),1)
xdg-shell-protocol.h: $(XDG_SHELL_XML)
	wayland-scanner server-header $< $@

xdg-shell-protocol.c: $(XDG_SHELL_XML)
	wayland-scanner private-code $< $@

xdg-shell-protocol.o: xdg-shell-protocol.c xdg-shell-protocol.h
	$(CC) $(CFLAGS) xdg-shell-protocol.c

appmenu-protocol.h: appmenu.xml
	wayland-scanner server-header $< $@

appmenu-protocol.c: appmenu.xml
	wayland-scanner private-code $< $@

appmenu-protocol.o: appmenu-protocol.c appmenu-protocol.h
	$(CC) $(CFLAGS) appmenu-protocol.c

gtk-shell-protocol.h: gtk-shell.xml
	wayland-scanner server-header $< $@

gtk-shell-protocol.c: gtk-shell.xml
	wayland-scanner private-code $< $@

gtk-shell-protocol.o: gtk-shell-protocol.c gtk-shell-protocol.h
	$(CC) $(CFLAGS) gtk-shell-protocol.c

toplevel-icon-protocol.h: xdg-toplevel-icon-v1.xml
	wayland-scanner client-header $< $@

toplevel-icon-protocol.c: xdg-toplevel-icon-v1.xml
	wayland-scanner private-code $< $@

toplevel-icon-protocol.o: toplevel-icon-protocol.c toplevel-icon-protocol.h
	$(CC) $(CFLAGS) toplevel-icon-protocol.c

primary-selection-unstable-v1-protocol.h: $(PRIMARY_SEL_XML)
	wayland-scanner server-header $< $@

primary-selection-unstable-v1-protocol.c: $(PRIMARY_SEL_XML)
	wayland-scanner private-code $< $@

primary-selection-unstable-v1-protocol.o: primary-selection-unstable-v1-protocol.c primary-selection-unstable-v1-protocol.h
	$(CC) $(CFLAGS) primary-selection-unstable-v1-protocol.c

cursor-shape-v1-protocol.h: cursor-shape-v1.xml
	wayland-scanner server-header $< $@

cursor-shape-v1-protocol.c: cursor-shape-v1.xml
	wayland-scanner private-code $< $@

cursor-shape-v1-protocol.o: cursor-shape-v1-protocol.c cursor-shape-v1-protocol.h
	$(CC) $(CFLAGS) cursor-shape-v1-protocol.c

foreign-wayland.o: foreign-wayland.c foreign-backend.h xdg-shell-protocol.h appmenu-protocol.h gtk-shell-protocol.h primary-selection-unstable-v1-protocol.h cursor-shape-v1-protocol.h
	$(CC) $(CFLAGS) foreign-wayland.c
else
foreign-wayland.o: foreign-wayland.c foreign-backend.h
	$(CC) $(CFLAGS) foreign-wayland.c
endif

# Built on EVERY platform: real dbus wiring under HAVE_DBUS, stubs
# (foreign_menu_exec/_get_tag & co.) otherwise.  Was once trapped in
# the wayland branch above -> undefined refs at Windows link.
foreign-menu.o: foreign-menu.c foreign-menu.h foreign-backend.h
	$(CC) $(CFLAGS) foreign-menu.c

# Acme sources
$(ACME_OBJ): %.o: $(ACME)/%.c
	$(CC) $(CFLAGS) $<

# Devdraw sources
$(DEVDRAW_OBJ): %.o: $(DEVDRAW)/%.c
	$(CC) $(CFLAGS) $<

# Fontsrv sources
fontsrv-x11.o: $(FONTSRV)/x11.c
	$(CC) $(CFLAGS) -I$(FONTSRV) -o $@ $(FONTSRV)/x11.c

pjw.o: $(FONTSRV)/pjw.c
	$(CC) $(CFLAGS) -I$(FONTSRV) $(FONTSRV)/pjw.c

clean:
	rm -f *.o $(MKLATINKBD) $(DEVDRAW)/latin1.h \
		xdg-shell-protocol.h xdg-shell-protocol.c \
		appmenu-protocol.h appmenu-protocol.c \
		gtk-shell-protocol.h gtk-shell-protocol.c \
		toplevel-icon-protocol.h toplevel-icon-protocol.c \
		primary-selection-unstable-v1-protocol.h primary-selection-unstable-v1-protocol.c 		cursor-shape-v1-protocol.h cursor-shape-v1-protocol.c

.PHONY: all clean