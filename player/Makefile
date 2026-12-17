CC = gcc
CFLAGS = -Wall -Wextra -O2 -pipe -D_GNU_SOURCE $(shell pkg-config --cflags gtk4 gio-2.0 glib-2.0)
LIBS = $(shell pkg-config --libs gtk4 gio-2.0 glib-2.0) -lm

all: aurade-player

aurade-player: main.c
	$(CC) $(CFLAGS) main.c $(LIBS) -o aurade-player

clean:
	rm -f aurade-player
