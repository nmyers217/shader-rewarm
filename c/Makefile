CC          := musl-gcc
CFLAGS      := -std=c11 -Os -static -Wall -Wextra -Werror -Wno-format-truncation -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections
LDFLAGS     := -static -Wl,--gc-sections -s
LAYER_FLAGS := -std=c11 -Os -shared -fPIC -nostdlib -Wall -Wextra -Werror -fno-stack-protector -fno-asynchronous-unwind-tables -Wl,--gc-sections -s
SRCS        := main.c util.c gpu.c store.c replay.c
OBJS        := $(SRCS:.c=.o)
LAYER_SO    := libVkLayer_sr_filter.so
LAYER_HDR   := vk_filter_blob.h
TARGET      := ../bin/shader-rewarm

.PHONY: all clean

all: $(TARGET)

$(LAYER_SO): vk_filter_layer.c
	$(CC) $(LAYER_FLAGS) $< -o $@

$(LAYER_HDR): $(LAYER_SO)
	@printf '/* Auto-generated from %s */\n#ifndef VK_FILTER_BLOB_H\n#define VK_FILTER_BLOB_H\n#include <stddef.h>\nstatic const unsigned char sr_vk_filter_so[] = {\n' '$<' > $@.tmp
	@od -An -tx1 -v '$<' | awk '{for(i=1;i<=NF;i++) printf "0x%s,", $$i; printf "\n"}' >> $@.tmp
	@printf '};\nstatic const size_t sr_vk_filter_so_len = sizeof(sr_vk_filter_so);\n#endif\n' >> $@.tmp
	@mv $@.tmp $@

replay.o: replay.c shader_rewarm.h $(LAYER_HDR)
	$(CC) $(CFLAGS) -c replay.c -o $@

$(TARGET): $(OBJS)
	@mkdir -p ../bin
	$(CC) $(OBJS) $(LDFLAGS) -o $@

%.o: %.c shader_rewarm.h
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(LAYER_SO) $(LAYER_HDR) $(LAYER_HDR).tmp $(TARGET)
