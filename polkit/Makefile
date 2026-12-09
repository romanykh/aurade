CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE
PKGS := gtk4 polkit-agent-1 polkit-gobject-1

INCLUDES := $(shell pkg-config --cflags $(PKGS))
LIBS := $(shell pkg-config --libs $(PKGS))

TARGET := aurade-polkit-agent

all: $(TARGET)

$(TARGET): main.c
	$(CC) $(CFLAGS) $(INCLUDES) main.c $(LIBS) -o $(TARGET)

clean:
	rm -f $(TARGET)

.PHONY: all clean
