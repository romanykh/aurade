CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE
INCLUDES = $(shell pkg-config --cflags gtk4 gtk4-layer-shell-0 cairo pangocairo json-c libcurl)
LIBS = $(shell pkg-config --libs gtk4 gtk4-layer-shell-0 cairo pangocairo json-c libcurl) -lm -lpthread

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
