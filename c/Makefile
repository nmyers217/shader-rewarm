CC      := musl-gcc
CFLAGS  := -std=c11 -Os -static -Wall -Wextra -Werror -Wno-format-truncation -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections
LDFLAGS := -static -Wl,--gc-sections -s
SRCS    := main.c util.c gpu.c store.c replay.c
OBJS    := $(SRCS:.c=.o)
TARGET  := ../bin/shader-rewarm

.PHONY: all clean

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p ../bin
	$(CC) $(OBJS) $(LDFLAGS) -o $@

%.o: %.c shader_rewarm.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)
