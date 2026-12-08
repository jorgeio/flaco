DH          ?= ../decoder-harness
EH_NAME      = flac
EH_OPT      ?= -O3
EH_INC       = -Isrc
EH_SIZE_SRCS = src/flaco.c
EH_SRCS      = $(EH_SIZE_SRCS) harness/adapter.c
EH_DEC_SRCS  = src/flacod.c harness/flacod_adapter.c
EH_EXT       = flac
EH_REF_DEC   = sh -c "flac -t -s {in} && ffmpeg -v error -y -i {in} -f {fmt} {out}"
EH_REF_ENC   = flac -s -f -{level} --no-padding --no-seektable --channel-map=none -o {out} {in}
EH_REF_NAME  = flac
EH_PROG      = $(B)/flaco -s -f --no-padding --no-seektable -{level} {in} {out}
EH_PROG_DEP  = $(B)/flaco
EH_LEVELS   ?= 0,1,2,3,4,5,6,7,8,9,10
# Without the harness beside this repository, `make` and `make test` still work: they need only
# a C compiler. check, fuzz, bench and m3 come from the harness.
CC      ?= cc
B       ?= build
EH_WARN ?= -std=c11 -Wall -Wextra
all: $(B)/flaco
-include $(DH)/enc.mk
FLACO_PROGRAM_RULE = 1
include flacod.mk

# the encoder's own interface: feeding modes and memory modes write the same bytes, limits, errors;
# then the same again built without the 16-bit paths, and with 64-bit sums for wide samples, which
# have to write the same bytes
TEST_CC = $(CC) -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined $(EH_WARN) $(EH_INC)
test:
	@mkdir -p $(B)
	$(TEST_CC) -o $(B)/flaco_test tests/flaco_test.c src/flaco.c
	$(TEST_CC) -DFLACO_NARROW=0 -o $(B)/flaco_test_wide tests/flaco_test.c src/flaco.c
	$(TEST_CC) -DFLACO_SPLIT=0 -o $(B)/flaco_test_64 tests/flaco_test.c src/flaco.c
	ASAN_OPTIONS=detect_leaks=1 $(B)/flaco_test | tee $(B)/test.out
	ASAN_OPTIONS=detect_leaks=1 $(B)/flaco_test_wide | tee $(B)/test_wide.out
	ASAN_OPTIONS=detect_leaks=1 $(B)/flaco_test_64 | tee $(B)/test_64.out
	@grep -q "all passed" $(B)/test.out && cmp -s $(B)/test.out $(B)/test_wide.out && cmp -s $(B)/test.out $(B)/test_64.out && echo "test: PASS (three builds, same bytes)" || { echo "test: FAIL"; exit 1; }

# on several threads the bytes are those of one thread: under the address checker, and a
# shorter round under the thread checker
test-mt:
	@mkdir -p $(B)
	$(TEST_CC) -o $(B)/flaco_mt_test tests/flaco_mt_test.c src/flaco.c src/flaco_mt.c -pthread
	$(CC) -O1 -g -fsanitize=thread $(EH_WARN) $(EH_INC) -o $(B)/flaco_mt_tsan tests/flaco_mt_test.c src/flaco.c src/flaco_mt.c -pthread
	ASAN_OPTIONS=detect_leaks=1 $(B)/flaco_mt_test
	$(B)/flaco_mt_tsan quick
	@echo "test-mt: PASS"

# flaco: the program (encode, -d decode, -t test, --list); THREADS= leaves -j out, and then it is
# three files of plain C
THREADS ?= -DFLACO_THREADS src/flaco_mt.c -pthread
$(B)/flaco: tools/flaco_cli.c src/flaco.c src/flaco.h src/flaco_mt.c src/flaco_mt.h src/flacod.c src/flacod.h
	@mkdir -p $(B)
	$(CC) $(EH_OPT) $(EH_WARN) -Isrc -o $@ tools/flaco_cli.c src/flaco.c src/flacod.c $(THREADS)
.PHONY: all test test-mt
