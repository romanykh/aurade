CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2 -pipe -g -D_GNU_SOURCE -MMD -MP
PKGS := gtk4 gio-unix-2.0 json-c xkbcommon
ifneq ($(MAKECMDGOALS),clean)
ifneq ($(shell pkg-config --exists $(PKGS) && echo ok),ok)
$(info Missing required pkg-config packages for aurade-settings:)
$(info $(shell pkg-config --print-errors --exists $(PKGS) 2>&1))
$(error Install the missing *-dev packages for aurade-settings first.)
endif
endif
INCLUDES = -I../src $(shell pkg-config --cflags $(PKGS))
LIBS = $(shell pkg-config --libs $(PKGS)) -lm

SRCS = main.c pages.c ui_helpers.c ../src/config/config.c ../src/config/config_cli.c ../src/config/config_conf.c ../src/gestures/physics.c
OBJS = $(SRCS:.c=.o)
DEPS = main.d pages.d ui_helpers.d
TARGET = aurade-settings

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(OBJS) $(LIBS) -o $(TARGET)

%.o: %.c
	$(CC) $(CFLAGS) $(INCLUDES) -c $< -o $@

clean:
	rm -f main.o pages.o ui_helpers.o main.d pages.d ui_helpers.d $(TARGET)

-include $(DEPS)

.PHONY: all clean
