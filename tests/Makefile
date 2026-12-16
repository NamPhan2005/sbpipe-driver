CC     := gcc
CFLAGS := -Wall -Wextra -Werror -O2 -pthread

.PHONY: all clean

all: test_basic test_stress

test_basic: test_basic.c test_common.h
	$(CC) $(CFLAGS) -o $@ test_basic.c

test_stress: test_stress.c test_common.h
	$(CC) $(CFLAGS) -o $@ test_stress.c

clean:
	rm -f test_basic test_stress *.o