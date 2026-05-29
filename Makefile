CC      = gcc
CFLAGS  = -O2 -fPIC \
          $(shell pkg-config --cflags glib-2.0 wayland-server)
LDFLAGS = -shared -Wl,-soname,wlegl_server.so
LIBS    = -ldl $(shell pkg-config --libs glib-2.0 wayland-server)

all: wlegl_server.so

wlegl_server.so: src/wlegl_server.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LIBS)

install: wlegl_server.so
	install -Dm755 wlegl_server.so $(DESTDIR)/usr/local/lib/wlegl_server.so

clean:
	rm -f wlegl_server.so
