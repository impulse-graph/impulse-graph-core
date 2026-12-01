CC      ?= cc
CFLAGS  ?= -std=c99 -O2 -Wall -Wextra -Wpedantic -Wshadow -Wconversion
SANFLAGS = -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g

.PHONY: all test test-asan clean

all: libnanoimps.a dump_matrix

nanoimps.o: nanoimps.c nanoimps.h
	$(CC) $(CFLAGS) -c nanoimps.c -o $@

libnanoimps.a: nanoimps.o
	$(AR) rcs $@ $<

dump_matrix: examples/dump_matrix.c libnanoimps.a
	$(CC) $(CFLAGS) -I. examples/dump_matrix.c libnanoimps.a -o $@

test_nanoimps: tests/test_nanoimps.c nanoimps.c nanoimps.h
	$(CC) $(CFLAGS) -I. tests/test_nanoimps.c nanoimps.c -o $@

test: test_nanoimps
	./test_nanoimps

test-asan: tests/test_nanoimps.c nanoimps.c nanoimps.h
	$(CC) $(CFLAGS) $(SANFLAGS) -I. tests/test_nanoimps.c nanoimps.c -o test_nanoimps_asan
	./test_nanoimps_asan

clean:
	rm -rf nanoimps.o libnanoimps.a dump_matrix test_nanoimps test_nanoimps_asan *.dSYM
