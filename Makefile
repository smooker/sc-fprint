CC = gcc
CFLAGS = -Wall -Wextra $(shell pkg-config --cflags libfprint-2)
LDFLAGS = $(shell pkg-config --libs libfprint-2)

all: sc-fptest sc-fprintd

sc-fptest: sc-fptest.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

sc-fprintd: sc-fprintd.c
	$(CC) $(CFLAGS) -o $@ $< $(LDFLAGS)

clean:
	rm -f sc-fptest sc-fprintd
