CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE
PKGS := gtk4 gtk4-layer-shell-0 cairo pangocairo json-c libcurl
ifneq ($(MAKECMDGOALS),clean)
ifneq ($(shell pkg-config --exists $(PKGS) && echo ok),ok)
$(info Missing required pkg-config packages for aurade-screenshot:)
$(info $(shell pkg-config --print-errors --exists $(PKGS) 2>&1))
$(error Install the missing *-dev packages for aurade-screenshot first.)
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
