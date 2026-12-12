CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -pthread

all: serve batch

serve: serve.c
	$(CC) $(CFLAGS) -o $@ $< -lm

batch: batch.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f serve batch

.PHONY: all clean
