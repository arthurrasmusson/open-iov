CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -Werror -pthread
TARGET = vhost-blk-uring

all: $(TARGET)

$(TARGET): vhost_blk_uring.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(TARGET)

.PHONY: all clean
