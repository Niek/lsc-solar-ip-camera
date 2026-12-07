CROSS_COMPILE ?= arm-linux-gnueabi-
OUT ?= build
CC = $(CROSS_COMPILE)gcc
CFLAGS ?= -Os
WARN = -std=c11 -Wall -Wextra -Werror
ARM = -march=armv5te -marm -mfloat-abi=soft
BINARIES = isp20-get isp20-trial stock-encoder-rate

.PHONY: all
all: $(addprefix $(OUT)/,$(BINARIES))

$(OUT)/%: %.c Makefile
	mkdir -p "$(@D)"
	$(CC) $(WARN) $(ARM) $(CFLAGS) -static -s "$<" -o "$@"
