CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE
PKGS := gtk4 gtk4-layer-shell-0 cairo pangocairo json-c libcurl
ifneq ($(MAKECMDGOALS),clean)
ifneq ($(shell pkg-config --exists $(PKGS) && echo ok),ok)
$(info Missing required pkg-config packages for aurade-screenshot:)
$(info $(shell pkg-config --print-errors --exists $(PKGS) 2>&1))
$(info   Arch:          sudo pacman -S gtk4 gtk4-layer-shell curl json-c)
$(info   Ubuntu/Debian: sudo apt install libgtk-4-dev libgtk4-layer-shell-dev libcurl4-openssl-dev libjson-c-dev)
$(info   Fedora:        sudo dnf install gtk4-devel gtk4-layer-shell-devel libcurl-devel json-c-devel)
$(error Install the missing packages for aurade-screenshot, or run 'make aurade settings' to skip screenshot.)
endif
endif
INCLUDES = $(shell pkg-config --cflags $(PKGS))
LIBS = $(shell pkg-config --libs $(PKGS)) -lm -lpthread

SRCS = main.c
OBJS = $(SRCS:.c=.o)
TARGET = aurade-screenshot

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) $(LIBS) -o $(TARGET)

%.o: %.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
