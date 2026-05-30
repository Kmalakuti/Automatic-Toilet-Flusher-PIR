CC ?= gcc
CFLAGS ?= -Wall -Wextra -O2
LDLIBS ?= -lpigpio -lrt -lcjson -pthread

.PHONY: all clean

all: control_daemon

control_daemon: control_daemon.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f control_daemon
