CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE
INCLUDES = -I../src $(shell pkg-config --cflags gtk4 gio-unix-2.0 json-c xkbcommon)
LIBS = $(shell pkg-config --libs gtk4 gio-unix-2.0 json-c xkbcommon) -lm

SRCS = main.c pages.c ui_helpers.c ../src/config/config.c ../src/config/config_cli.c ../src/gestures/physics.c
OBJS = $(SRCS:.c=.o)
TARGET = aurade-settings

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) $(LIBS) -o $(TARGET)

%.o: %.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

clean:
	rm -f main.o pages.o ui_helpers.o $(TARGET)

.PHONY: all clean
