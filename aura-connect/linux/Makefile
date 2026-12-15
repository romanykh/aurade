CC = gcc
CFLAGS = -Wall -Wextra -O2 -pthread -D_GNU_SOURCE $(shell pkg-config --cflags gtk4 gio-2.0 gio-unix-2.0 glib-2.0 json-c libavcodec libavutil libswscale libpipewire-0.3)
LIBS = $(shell pkg-config --libs gtk4 gio-2.0 gio-unix-2.0 glib-2.0 json-c libavcodec libavutil libswscale libpipewire-0.3) -lz -lpthread -lm

all: aura_connect

aura_connect: aura_connect_main.c aura_connect_daemon.c aura_connect_ui.c pw_camera.c
	$(CC) $(CFLAGS) aura_connect_main.c aura_connect_daemon.c aura_connect_ui.c pw_camera.c $(LIBS) -o aura_connect

clean:
	rm -f aura_connect aura_connect_daemon
