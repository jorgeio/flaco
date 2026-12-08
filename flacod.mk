# flaco decoder: build and test targets. Included by the Makefile (`include flacod.mk`), or run
# on its own: make -f flacod.mk test-dec
#   build/flaco           the program (here built on one thread; the Makefile adds -j)
#   test-dec              files from flac, FFmpeg and flaco decoded and compared with their source
#                         WAVE files; the interface test (pieces, seeks, damage) under
#                         AddressSanitizer and UBSan; the same with the small 32-bit build
#   sizes-dec             code size of each build switch on this machine and on a Cortex-M3
B        ?= build
CC       ?= cc
DEC_OPT  ?= -O2
DEC_WARN ?= -std=c99 -Wall -Wextra
M3CC     ?= arm-none-eabi-gcc

ifndef FLACO_PROGRAM_RULE
$(B)/flaco: tools/flaco_cli.c src/flaco.c src/flaco.h src/flacod.c src/flacod.h
	@mkdir -p $(B)
	$(CC) $(DEC_OPT) $(DEC_WARN) -Isrc -o $@ tools/flaco_cli.c src/flaco.c src/flacod.c
endif

DEC_SAN = $(CC) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer $(DEC_WARN) -Isrc
$(B)/flacod_test: tests/flacod_test.c src/flacod.c src/flacod.h
	@mkdir -p $(B)
	$(DEC_SAN) -o $@ tests/flacod_test.c src/flacod.c
$(B)/flacod_test32: tests/flacod_test.c src/flacod.c src/flacod.h
	@mkdir -p $(B)
	$(DEC_SAN) -DFLACOD_CACHE_BITS=32 -DFLACOD_READ_BUF=64 -DFLACOD_CRC_SLICES=1 -o $@ tests/flacod_test.c src/flacod.c

test-dec: $(B)/flaco $(B)/flacod_test $(B)/flacod_test32
	sh tests/flacod_check.sh $(B)

sizes-dec:
	@for o in "" "-DFLACOD_FUSED=0" "-DFLACOD_LPC_UNROLL=0" "-DFLACOD_CHECKS=0 -DFLACOD_SEEK=0" "-DFLACOD_PLAIN_C"; do \
	  printf '%-40s' "$(CC) $(DEC_OPT) $$o"; $(CC) $(DEC_OPT) $$o -Isrc -c src/flacod.c -o $(B)/sz.o && size $(B)/sz.o | awk 'NR==2{print $$1" bytes"}'; done
	@command -v $(M3CC) >/dev/null && for o in "" "-DFLACOD_CRC_SLICES=1" "-DFLACOD_LPC_UNROLL=0 -DFLACOD_CRC_SLICES=1" "-DFLACOD_CHECKS=0 -DFLACOD_SEEK=0" "-DFLACOD_CHECKS=0 -DFLACOD_SEEK=0 -DFLACOD_LPC_UNROLL=0"; do \
	  printf '%-40s' "cortex-m3 -Os $$o"; $(M3CC) -mcpu=cortex-m3 -mthumb -Os $$o -Isrc -c src/flacod.c -o $(B)/sz.o && arm-none-eabi-size $(B)/sz.o | awk 'NR==2{print $$1" bytes"}'; done || true

.PHONY: test-dec sizes-dec
