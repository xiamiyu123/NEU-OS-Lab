CC      := gcc
CFLAGS  := -std=c11 -Wall -Wextra -Werror -O2 -Iinclude -pthread
LDFLAGS := -pthread

TARGET  := shared_buffer
SRCS    := src/main.c src/parser.c src/shared.c src/worker.c
OBJS    := $(SRCS:.c=.o)

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(LDFLAGS)

src/%.o: src/%.c include/config.h include/shared.h include/worker.h
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(TARGET)
