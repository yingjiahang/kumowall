# kumowall for Linux.
#   make                 optimized, stripped binary in build/kumowall
#   make NATIVE=1        also tune it for this exact CPU (don't share that binary)
#   make install         to $(PREFIX)/bin (PREFIX defaults to ~/.local)
#   make release         build/kumowall-VERSION-linux-ARCH.tar.gz, like the Windows zip
#
# Needs: a C compiler, pkg-config, wayland-scanner, and the development files for libmpv, wayland,
# wayland-protocols, EGL, X11/xcb (randr, shape) and libsystemd (or libelogind).
#   Debian/Ubuntu: sudo apt install build-essential pkg-config libmpv-dev libwayland-dev wayland-protocols \
#                    libegl-dev libx11-xcb-dev libxcb-randr0-dev libxcb-shape0-dev libsystemd-dev
#   Fedora:        sudo dnf install gcc make pkgconf mpv-devel wayland-devel wayland-protocols-devel \
#                    mesa-libEGL-devel libX11-devel libxcb-devel systemd-devel
#   Arch:          sudo pacman -S base-devel mpv wayland wayland-protocols libglvnd libx11 libxcb systemd-libs

PREFIX  ?= $(HOME)/.local
BUILD   := build
VERSION := $(shell sed -n 's/.*KUMOWALL_VERSION_STR *"\(.*\)".*/\1/p' ../src/version.h)
ARCH    := $(shell uname -m)

DBUS    := $(shell pkg-config --exists libsystemd && echo libsystemd || echo libelogind)
PKGS    := mpv wayland-client wayland-egl egl x11 x11-xcb xcb xcb-randr xcb-shape $(DBUS)
SCANNER := $(shell pkg-config --variable=wayland_scanner wayland-scanner 2>/dev/null || echo wayland-scanner)
WP      := $(shell pkg-config --variable=pkgdatadir wayland-protocols)

PROTOCOLS := protocols/wlr-layer-shell-unstable-v1.xml \
             $(WP)/stable/xdg-shell/xdg-shell.xml \
             $(WP)/stable/viewporter/viewporter.xml \
             $(WP)/staging/fractional-scale/fractional-scale-v1.xml
PROTO_H   := $(foreach p,$(PROTOCOLS),$(BUILD)/$(basename $(notdir $(p)))-client-protocol.h)
PROTO_C   := $(foreach p,$(PROTOCOLS),$(BUILD)/$(basename $(notdir $(p)))-protocol.c)

# Whole-program optimization (LTO) over our code and the protocol glue, unused code and data
# dropped at link time, no PLT indirection, symbols stripped. The heavy lifting (decoding,
# scaling) is libmpv's and the GPU's; this keeps our part as small and cheap as it can be.
CFLAGS  ?= -O2 -flto=auto -fno-plt -ffunction-sections -fdata-sections
LDFLAGS ?= -flto=auto -s -Wl,-O1,--as-needed,--gc-sections,--hash-style=gnu
ifeq ($(NATIVE),1)
CFLAGS  += -march=native -mtune=native
endif
# Always needed (CFLAGS/LDFLAGS above can be overridden, e.g. make CFLAGS="-O0 -g"):
KCFLAGS := -std=gnu11 -pipe -Wall -Wextra -fvisibility=hidden -fstack-protector-strong -D_FORTIFY_SOURCE=2 \
           -fPIE -I$(BUILD) $(shell pkg-config --cflags $(PKGS))
KLDFLAGS := -pie -Wl,-z,relro,-z,now
LDLIBS  := $(shell pkg-config --libs $(PKGS))

$(BUILD)/kumowall: kumowall.c ../src/version.h $(PROTO_H) $(PROTO_C) | $(BUILD)
	$(CC) $(KCFLAGS) $(CFLAGS) $(KLDFLAGS) $(LDFLAGS) -o $@ kumowall.c $(PROTO_C) $(LDLIBS)

$(BUILD):
	mkdir -p $@

# The glue is regenerated when its protocol file changes.
PCT := %
.SECONDEXPANSION:
$(BUILD)/%-client-protocol.h: $$(filter $$(PCT)/$$*.xml,$$(PROTOCOLS)) | $(BUILD)
	$(SCANNER) client-header $< $@
$(BUILD)/%-protocol.c: $$(filter $$(PCT)/$$*.xml,$$(PROTOCOLS)) | $(BUILD)
	$(SCANNER) private-code $< $@

install: $(BUILD)/kumowall
	install -Dm755 $(BUILD)/kumowall $(DESTDIR)$(PREFIX)/bin/kumowall
	if [ -f ../assets/clouds.mp4 ]; then install -Dm644 ../assets/clouds.mp4 $(DESTDIR)$(PREFIX)/share/kumowall/clouds.mp4; fi

uninstall:
	rm -f $(DESTDIR)$(PREFIX)/bin/kumowall
	rm -rf $(DESTDIR)$(PREFIX)/share/kumowall

release: $(BUILD)/kumowall
	rm -rf $(BUILD)/pkg && mkdir -p $(BUILD)/pkg/kumowall
	cp $(BUILD)/kumowall ../LICENSE ../NOTICE ../README.md $(BUILD)/pkg/kumowall/
	tar -C $(BUILD)/pkg -czf $(BUILD)/kumowall-$(VERSION)-linux-$(ARCH).tar.gz --owner=0 --group=0 kumowall
	@echo $(BUILD)/kumowall-$(VERSION)-linux-$(ARCH).tar.gz

clean:
	rm -rf $(BUILD)

.PHONY: install uninstall release clean
