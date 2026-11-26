# User-space unit tests for common/tl_frame.c
CC      ?= cc
CFLAGS  ?= -std=c99 -O1 -g -Wall -Wextra -Werror -Wshadow -Wconversion -Wno-sign-conversion
SAN     ?= -fsanitize=address,undefined -fno-omit-frame-pointer
CFLAGS  += -I../common $(SAN)

test_frame: test_frame.c ../common/tl_frame.c ../common/tl_frame.h ../common/tl_compat.h
	$(CC) $(CFLAGS) -o $@ test_frame.c ../common/tl_frame.c

check: test_frame
	./test_frame

clean:
	rm -rf test_frame test_frame.dSYM

.PHONY: check clean
