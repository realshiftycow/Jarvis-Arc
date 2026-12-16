# Build the unified hypr-input Wayland virtual pointer + virtual keyboard driver.
#
# Uses bundled protocol XMLs under protocols/ so builds do not depend on
# external system protocol packages.

CC      ?= gcc
CFLAGS  ?= -O2 -Wall -Wextra
PKG_DEPS := wayland-client xkbcommon
CFLAGS  += $(shell pkg-config --cflags $(PKG_DEPS))
LDLIBS  := $(shell pkg-config --libs $(PKG_DEPS))

VP_XML := protocols/wlr-virtual-pointer-v1.xml
VK_XML := protocols/virtual-keyboard-unstable-v1.xml

GEN_HEADERS := \
	wlr-virtual-pointer-v1-client.h \
	virtual-keyboard-unstable-v1-client.h

GEN_SOURCES := \
	wlr-virtual-pointer-v1-protocol.c \
	virtual-keyboard-unstable-v1-protocol.c

all: hypr-input

wlr-virtual-pointer-v1-client.h: $(VP_XML)
	wayland-scanner client-header $< $@

wlr-virtual-pointer-v1-protocol.c: $(VP_XML)
	wayland-scanner private-code $< $@

virtual-keyboard-unstable-v1-client.h: $(VK_XML)
	wayland-scanner client-header $< $@

virtual-keyboard-unstable-v1-protocol.c: $(VK_XML)
	wayland-scanner private-code $< $@

hypr-input: hypr-input.c $(GEN_HEADERS) $(GEN_SOURCES)
	$(CC) $(CFLAGS) -o $@ hypr-input.c $(GEN_SOURCES) $(LDLIBS)

clean:
	rm -f hypr-input $(GEN_HEADERS) $(GEN_SOURCES)

.PHONY: all clean
