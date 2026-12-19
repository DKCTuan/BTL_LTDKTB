CC      ?= gcc
CFLAGS  ?= -O2 -g -Wall -Wextra -Werror
LDLIBS  := -lpthread

all: sbtest sbstress

sbtest: sbtest.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

sbstress: sbstress.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f sbtest sbstress

.PHONY: all clean
