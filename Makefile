CC = cc
CFLAGS = -Wall -Wextra -Werror -O2 -std=c99

BUILD_DIR = build
OBJ_DIR = $(BUILD_DIR)/obj
M64_DIR = $(BUILD_DIR)/mayn64
M32_DIR = $(BUILD_DIR)/mayn32
TEST_DIR = $(BUILD_DIR)/test

SRCS = main.c arena.c pp.c lex.c parse.c sema.c ir.c opt.c slot_alloc.c codegen.c
OBJS = $(addprefix $(OBJ_DIR)/,$(SRCS:.c=.o))
TARGET = $(BUILD_DIR)/mcc

MAYN_LD = ../build/maynix_ld
CRT0_64 = ../build/obj/crt0.64.mo
CRT0_32 = ../build/obj/crt0.32.mo
EMU64 = ../../build/mayn_soc_emu
EMU32 = ../../build/mayn32_soc_emu

LIBC_SRCS = ../libc/string.c ../libc/syscalls.c
M64_OBJS = $(addprefix $(M64_DIR)/,$(SRCS:.c=.mo)) $(M64_DIR)/string.mo $(M64_DIR)/syscalls.mo
M32_OBJS = $(addprefix $(M32_DIR)/,$(SRCS:.c=.mo)) $(M32_DIR)/string.mo $(M32_DIR)/syscalls.mo

all: $(TARGET)

$(TARGET): $(OBJS)
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $(OBJS)

$(OBJ_DIR)/%.o: %.c mcc.h host_compat.h lex.h ast.h ir.h
	@mkdir -p $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

# Native Maynix self-hosting build (MOBJ v2 -> MEXE64/MEXE32)
$(M64_DIR)/%.mo: %.c $(TARGET)
	@mkdir -p $(M64_DIR)
	./$(TARGET) -m64 -O2 -c --mexe -I../include/libc -I../include/maynix -o $@ $<

$(M64_DIR)/%.mo: ../libc/%.c $(TARGET)
	@mkdir -p $(M64_DIR)
	./$(TARGET) -m64 -O2 -c --mexe -I../include/libc -I../include/maynix -o $@ $<

$(M32_DIR)/%.mo: %.c $(TARGET)
	@mkdir -p $(M32_DIR)
	./$(TARGET) -m32 -O2 -c --mexe -I../include/libc -I../include/maynix -o $@ $<

$(M32_DIR)/%.mo: ../libc/%.c $(TARGET)
	@mkdir -p $(M32_DIR)
	./$(TARGET) -m32 -O2 -c --mexe -I../include/libc -I../include/maynix -o $@ $<

selfhost: $(TARGET) $(M64_OBJS) $(M32_OBJS)
	$(MAYN_LD) -64 -f mexe --org 0x6000000000000 --entry _mexe_entry -o $(BUILD_DIR)/mcc64.mexe $(M64_OBJS)
	$(MAYN_LD) -32 -f mexe --org 0x600000 --entry _mexe_entry -o $(BUILD_DIR)/mcc32.mexe $(M32_OBJS)

# End-to-end execution tests on both 64-bit and 32-bit emulators
test: $(TARGET)
	@mkdir -p $(TEST_DIR)
	./$(TARGET) -m64 -O2 -c -o $(TEST_DIR)/suite64.mo tests/suite.c
	$(MAYN_LD) -64 --org 0x40 --entry _start -o $(TEST_DIR)/suite64.bin $(CRT0_64) $(TEST_DIR)/suite64.mo
	$(EMU64) -c 0:$(TEST_DIR)/suite64.bin | tee $(TEST_DIR)/suite64.log
	@grep -q "ALL PASS" $(TEST_DIR)/suite64.log
	./$(TARGET) -m32 -O2 -c -o $(TEST_DIR)/suite32.mo tests/suite.c
	$(MAYN_LD) -32 --org 0x40 --entry _start -o $(TEST_DIR)/suite32.bin $(CRT0_32) $(TEST_DIR)/suite32.mo
	$(EMU32) -c 0:$(TEST_DIR)/suite32.bin | tee $(TEST_DIR)/suite32.log
	@grep -q "ALL PASS" $(TEST_DIR)/suite32.log

test-selective: $(TARGET) $(MAYN_LD)
	sh ../tests/selective_link.sh

test-diag: $(TARGET)
	@mkdir -p $(TEST_DIR)/diag
	@set -e; \
	./$(TARGET) -m64 -O2 -Wall -Werror -c -o $(TEST_DIR)/diag/suite_w.mo tests/suite.c; \
	echo "  [diag] suite.c -Wall -Werror OK"; \
	printf 'int f(int a, int b) { int unused = 1; int u; return a + u; }\n' > $(TEST_DIR)/diag/w1.c; \
	./$(TARGET) -m64 -Wall -Wextra -c -o $(TEST_DIR)/diag/w1.mo $(TEST_DIR)/diag/w1.c 2> $(TEST_DIR)/diag/w1.err; \
	grep -q '\[-Wunused-variable\]' $(TEST_DIR)/diag/w1.err; \
	grep -q '\[-Wunused-parameter\]' $(TEST_DIR)/diag/w1.err; \
	grep -q '\[-Wuninitialized\]' $(TEST_DIR)/diag/w1.err; \
	grep -q '\^' $(TEST_DIR)/diag/w1.err; \
	echo "  [diag] -Wall -Wextra + caret OK"; \
	! ./$(TARGET) -m64 -Wall -Werror -c -o $(TEST_DIR)/diag/w1e.mo $(TEST_DIR)/diag/w1.c 2> $(TEST_DIR)/diag/w1e.err; \
	grep -q '\[-Werror=unused-variable\]' $(TEST_DIR)/diag/w1e.err; \
	echo "  [diag] -Werror OK"; \
	! ./$(TARGET) -m64 -Werror=unused-variable -c -o $(TEST_DIR)/diag/w1s.mo $(TEST_DIR)/diag/w1.c 2> $(TEST_DIR)/diag/w1s.err; \
	grep -q '\[-Werror=unused-variable\]' $(TEST_DIR)/diag/w1s.err; \
	echo "  [diag] -Werror=<flag> OK"; \
	./$(TARGET) -m64 -Wall -Wno-unused-variable -Wno-uninitialized -Werror -c -o $(TEST_DIR)/diag/w1n.mo $(TEST_DIR)/diag/w1.c 2> $(TEST_DIR)/diag/w1n.err; \
	test ! -s $(TEST_DIR)/diag/w1n.err; \
	echo "  [diag] -Wno-<flag> OK"; \
	./$(TARGET) -m64 -Wall -Wextra -w -Werror -c -o $(TEST_DIR)/diag/w1q.mo $(TEST_DIR)/diag/w1.c 2> $(TEST_DIR)/diag/w1q.err; \
	test ! -s $(TEST_DIR)/diag/w1q.err; \
	echo "  [diag] -w inhibit OK"; \
	printf 'int g(int x) { int y = 1; { int x = 2; int y = 3; return x + y; } return x + y; }\n' > $(TEST_DIR)/diag/sh.c; \
	./$(TARGET) -m64 -Wshadow -c -o $(TEST_DIR)/diag/sh.mo $(TEST_DIR)/diag/sh.c 2> $(TEST_DIR)/diag/sh.err; \
	grep -q '\[-Wshadow\]' $(TEST_DIR)/diag/sh.err; \
	grep -q ': note:' $(TEST_DIR)/diag/sh.err; \
	echo "  [diag] -Wshadow + note OK"; \
	printf 'int m(void) { return foo_undef + bar_undef; }\n' > $(TEST_DIR)/diag/me.c; \
	! ./$(TARGET) -m64 -c -o $(TEST_DIR)/diag/me.mo $(TEST_DIR)/diag/me.c 2> $(TEST_DIR)/diag/me.err; \
	grep -q "foo_undef" $(TEST_DIR)/diag/me.err; \
	grep -q "bar_undef" $(TEST_DIR)/diag/me.err; \
	grep -q "2 errors generated." $(TEST_DIR)/diag/me.err; \
	echo "  [diag] multi-error accumulation OK"; \
	printf '#warning hello_warn\nint z(void) { return 0; }\n' > $(TEST_DIR)/diag/cp.c; \
	./$(TARGET) -m64 -c -o $(TEST_DIR)/diag/cp.mo $(TEST_DIR)/diag/cp.c 2> $(TEST_DIR)/diag/cp.err; \
	grep -q '\[-Wcpp\]' $(TEST_DIR)/diag/cp.err; \
	echo "  [diag] #warning OK"; \
	printf 'int inc_ok(void) { return 1; }\n' > $(TEST_DIR)/diag/inc.h; \
	printf '#include "inc.h"\nint h(void) { return bad_sym; }\n' > $(TEST_DIR)/diag/inc.c; \
	! ./$(TARGET) -m64 -c -o $(TEST_DIR)/diag/inc.mo $(TEST_DIR)/diag/inc.c 2> $(TEST_DIR)/diag/inc.err; \
	grep -q 'inc.c:2:' $(TEST_DIR)/diag/inc.err; \
	echo "  [diag] #include line accuracy OK"; \
	printf 'int k(int a, unsigned b) { if (a = 1) return a < b; return 1 / 0 + (a << 99); a = 2; }\n' > $(TEST_DIR)/diag/misc.c; \
	./$(TARGET) -m64 -Wall -Wextra -c -o $(TEST_DIR)/diag/misc.mo $(TEST_DIR)/diag/misc.c 2> $(TEST_DIR)/diag/misc.err; \
	grep -q '\[-Wparentheses\]' $(TEST_DIR)/diag/misc.err; \
	grep -q '\[-Wsign-compare\]' $(TEST_DIR)/diag/misc.err; \
	grep -q '\[-Wdiv-by-zero\]' $(TEST_DIR)/diag/misc.err; \
	grep -q '\[-Wshift-count-overflow\]' $(TEST_DIR)/diag/misc.err; \
	grep -q '\[-Wunreachable-code\]' $(TEST_DIR)/diag/misc.err; \
	echo "  [diag] misc -Wall/-Wextra checks OK"; \
	echo "ALL DIAGNOSTIC TESTS PASSED!"

clean:
	rm -rf $(BUILD_DIR)

MKDISK = ../build/mkdisk
INC_FILES = $(wildcard ../include/libc/*.h ../include/maynix/*.h ../include/maynix/*.masm)
MCC_HDRS = mcc.h lex.h ast.h ir.h
MCC_SELF_FILES = $(SRCS) $(MCC_HDRS)
ALL_MODS = $(SRCS:.c=) string syscalls

$(BUILD_DIR)/mcc.lst: Makefile
	@mkdir -p $(BUILD_DIR)
	@printf '%s\n' $(patsubst %,/tmp/%.mo,$(ALL_MODS)) > $@

$(BUILD_DIR)/maynix64_test.img: selfhost tests/onchip_smoke.c $(BUILD_DIR)/mcc.lst $(LIBC_SRCS) ../build/maynix64.bin ../build/game_ld64.mexe
	$(MKDISK) -64 \
		-s2 ../build/stage2_64.bin \
		-k ../build/maynix64.bin \
		-b mcc=$(BUILD_DIR)/mcc64.mexe \
		-b ld=../build/game_ld64.mexe \
		-b sh=../build/game_sh64.mexe \
		-b ls=../build/bin_ls64.mexe \
		-b stat=../build/bin_stat64.mexe \
		-f /src/onchip_smoke.c=tests/onchip_smoke.c \
		-f /src/mcc.lst=$(BUILD_DIR)/mcc.lst \
		-f /libc/string.c=../libc/string.c \
		-f /libc/syscalls.c=../libc/syscalls.c \
		$(foreach f,$(MCC_SELF_FILES),-f /src/mcc/$(f)=$(f)) \
		$(foreach f,$(INC_FILES),-f $(patsubst ../%,/%,$(f))=$(f)) \
		-o $@

test-maynix64: $(BUILD_DIR)/maynix64_test.img
	cp $(BUILD_DIR)/maynix64_test.img $(BUILD_DIR)/test64_run.img
	@(\
		printf 'ls /bin\n'; \
		for m in $(SRCS:.c=); do \
			printf 'mcc -m64 -O2 -c --mexe -o /tmp/%s.mo /src/mcc/%s.c\n' "$$m" "$$m"; \
			printf 'stat /tmp/%s.mo\n' "$$m"; \
		done; \
		printf 'mcc -m64 -O2 -c --mexe -o /tmp/string.mo /libc/string.c\nstat /tmp/string.mo\n'; \
		printf 'mcc -m64 -O2 -c --mexe -o /tmp/syscalls.mo /libc/syscalls.c\nstat /tmp/syscalls.mo\n'; \
		printf 'ld -o /bin/mcc2 @/src/mcc.lst\nstat /bin/mcc2\n'; \
		printf 'mcc2 -m64 -O2 -c --mexe -o /tmp/smoke2.mo /src/onchip_smoke.c\n'; \
		printf 'ld /tmp/smoke2.mo /tmp/syscalls.mo /tmp/string.mo -o /bin/smoke2\n'; \
		printf 'smoke2\n'; \
		printf 'mcc2 -m64 -O2 -c --mexe -o /tmp/arena2.mo /src/mcc/arena.c\nstat /tmp/arena2.mo\n'; \
		printf 'halt\n'; \
	) | $(EMU64) -n 4 --max-cycles 10000000000 -s 16777216 -B $(BUILD_DIR)/test64_run.img -c 0:../build/stage1_64.bin | tee $(BUILD_DIR)/maynix64_test.log
	@grep -q "ONCHIP MCC PASS" $(BUILD_DIR)/maynix64_test.log
	@grep -q "MAYNIX halted" $(BUILD_DIR)/maynix64_test.log
	@! grep -E 'exec:|command not found|\[fault\]|mcc error|: error:|maynix_ld: (cannot|undefined|duplicate|unknown|too many|linked output|out of memory|arch mismatch|expected|not a valid)|FAIL' $(BUILD_DIR)/maynix64_test.log
	@set -e; \
	for m in $(ALL_MODS); do \
		host_bytes=$$(wc -c < $(M64_DIR)/$$m.mo | tr -d ' '); \
		host_words=$$((host_bytes / 8)); \
		onchip_words=$$(sed -n "s|.*path=/tmp/$$m\.mo .* size=\([0-9]*\).*|\1|p" $(BUILD_DIR)/maynix64_test.log | tr -d '\r' | head -n 1); \
		echo "  parity $$m.mo: host=$${host_words}w onchip=$${onchip_words}w"; \
		if [ "$$onchip_words" != "$$host_words" ]; then echo "SIZE MISMATCH for $$m.mo"; exit 1; fi; \
	done; \
	mcc_bytes=$$(wc -c < $(BUILD_DIR)/mcc64.mexe | tr -d ' '); \
	mcc_words=$$((mcc_bytes / 8)); \
	mcc2_words=$$(sed -n 's|.*path=/bin/mcc2 .* size=\([0-9]*\).*|\1|p' $(BUILD_DIR)/maynix64_test.log | tr -d '\r' | head -n 1); \
	echo "  parity mcc2: host=$${mcc_words}w onchip=$${mcc2_words}w"; \
	if [ "$$mcc2_words" != "$$mcc_words" ]; then echo "SIZE MISMATCH for /bin/mcc2"; exit 1; fi; \
	arena_bytes=$$(wc -c < $(M64_DIR)/arena.mo | tr -d ' '); \
	arena_words=$$((arena_bytes / 8)); \
	arena2_words=$$(sed -n 's|.*path=/tmp/arena2\.mo .* size=\([0-9]*\).*|\1|p' $(BUILD_DIR)/maynix64_test.log | tr -d '\r' | head -n 1); \
	echo "  parity arena2.mo: host=$${arena_words}w stage2=$${arena2_words}w"; \
	if [ "$$arena2_words" != "$$arena_words" ]; then echo "SIZE MISMATCH for /tmp/arena2.mo"; exit 1; fi; \
	echo "ALL 12 ON-CHIP STAGE-1 & STAGE-2 PARITY CHECKS PASSED!"

MAYN_DIR = $(BUILD_DIR)/maynix
MAYN_C_MODS = \
	libc/string.c \
	kernel/vmm.c kernel/res.c kernel/fs.c \
	kernel/io.c kernel/proc.c kernel/syscall.c kernel/main.c \
	drivers/dma.c drivers/math_hw.c drivers/fb.c drivers/smp.c
MAYN_GUI_APPS = flappy snake mines solitaire spider term calc edit files sysmon mde wm
MAYN_CLI_APPS = hello fib opt bank
MAYN_ALL_APPS = $(MAYN_GUI_APPS) $(MAYN_CLI_APPS)
MAYN_SYS_BINS = ls uname df cores smpbench hwbench preempt ps

test-maynix: $(TARGET) selfhost
	@set -e; \
	mkdir -p $(MAYN_DIR)/obj64 $(MAYN_DIR)/obj32 $(MAYN_DIR)/apps64; \
	OBJS64="$(CRT0_64)"; \
	OBJS32="$(CRT0_32)"; \
	for f in $(MAYN_C_MODS); do \
		b=$$(echo $$f | tr '/' '_'); \
		./$(TARGET) -m64 -O2 -c -I../include/libc -I../include/maynix -o $(MAYN_DIR)/obj64/$$b.mo ../$$f; \
		./$(TARGET) -m32 -O2 -c -I../include/libc -I../include/maynix -o $(MAYN_DIR)/obj32/$$b.mo ../$$f; \
		OBJS64="$$OBJS64 $(MAYN_DIR)/obj64/$$b.mo"; \
		OBJS32="$$OBJS32 $(MAYN_DIR)/obj32/$$b.mo"; \
	done; \
	$(MAYN_LD) -64 --org 0x0F00 --entry _start -s $(MAYN_DIR)/maynix64.sym -o $(MAYN_DIR)/maynix64.bin $$OBJS64; \
	$(MAYN_LD) -32 --org 0x0F00 --entry _start -s $(MAYN_DIR)/maynix32.sym -o $(MAYN_DIR)/maynix32.bin $$OBJS32; \
	./$(TARGET) -m64 -O2 -c -I../include/libc -I../include/maynix -o $(MAYN_DIR)/obj64/stage2.mo ../boot/stage2.c; \
	$(MAYN_LD) -64 --org 0xFA00 --entry _start -o $(MAYN_DIR)/stage2_64.bin $(CRT0_64) $(MAYN_DIR)/obj64/stage2.mo; \
	./$(TARGET) -m32 -O2 -c -I../include/libc -I../include/maynix -o $(MAYN_DIR)/obj32/stage2.mo ../boot/stage2.c; \
	$(MAYN_LD) -32 --org 0xFA00 --entry _start -o $(MAYN_DIR)/stage2_32.bin $(CRT0_32) $(MAYN_DIR)/obj32/stage2.mo; \
	MK_BINS="-b mcc=$(BUILD_DIR)/mcc64.mexe -b ld=../build/game_ld64.mexe -b sh=../build/game_sh64.mexe"; \
	for a in $(MAYN_ALL_APPS); do \
		./$(TARGET) -m64 -O2 -c --mexe -I../include/libc -I../include/maynix -o $(MAYN_DIR)/apps64/$$a.mo ../apps/$$a.c; \
		$(MAYN_LD) -64 -f mexe --org 0x6000000000000 --entry _mexe_entry -o $(MAYN_DIR)/apps64/$$a.mexe $(MAYN_DIR)/apps64/$$a.mo; \
		MK_BINS="$$MK_BINS -b $$a=$(MAYN_DIR)/apps64/$$a.mexe"; \
	done; \
	for b in $(MAYN_SYS_BINS); do \
		MK_BINS="$$MK_BINS -b $$b=../build/bin_$${b}64.mexe"; \
	done; \
	$(MKDISK) -64 \
		-s2 $(MAYN_DIR)/stage2_64.bin \
		-k $(MAYN_DIR)/maynix64.bin \
		$$MK_BINS \
		-o $(MAYN_DIR)/maynix64_mcc.img; \
	cp $(MAYN_DIR)/maynix64_mcc.img $(MAYN_DIR)/maynix64_mcc_run.img; \
	printf 'uname\ndf\ncores\nls /bin\nhello\nfib\nopt\nbank\nterm -d\ncalc -d\nedit -d\nfiles -d\nsysmon -d\nsnake -d\nsmpbench\nhwbench\npreempt\nps\nhalt\n' | $(EMU64) -n 4 --max-cycles 500000000 -s 16777216 -B $(MAYN_DIR)/maynix64_mcc_run.img -c 0:../build/stage1_64.bin | tee $(MAYN_DIR)/maynix64_mcc.log; \
	grep -q "Welcome to MAYNIX 1.0" $(MAYN_DIR)/maynix64_mcc.log; \
	grep -q "Hello from MAYNIX!" $(MAYN_DIR)/maynix64_mcc.log; \
	grep -q "term: windowed <libc/wm.h> demo frame OK" $(MAYN_DIR)/maynix64_mcc.log; \
	grep -q "calc: windowed <libc/wm.h> demo frame OK" $(MAYN_DIR)/maynix64_mcc.log; \
	grep -q "snake: 640x480 demo frame OK" $(MAYN_DIR)/maynix64_mcc.log; \
	grep -q "MAYNIX halted" $(MAYN_DIR)/maynix64_mcc.log; \
	! grep -E 'exec:|command not found|\[fault\]|FAIL' $(MAYN_DIR)/maynix64_mcc.log; \
	echo "MCC-BUILT MAYNIX64 BOOT + APPS + SMP + PREEMPT PASSED!"

$(BUILD_DIR)/dis_mo: tools/dis_mo.c
	@mkdir -p $(BUILD_DIR)
	$(CC) $(CFLAGS) -o $@ $<

SRC ?= tests/opt_sample.c
OPT ?= -O2
ARCH ?= -m64

dis: $(TARGET) $(BUILD_DIR)/dis_mo
	./$(TARGET) $(ARCH) $(OPT) -c -o $(BUILD_DIR)/dis_sample.mo $(SRC)
	./$(BUILD_DIR)/dis_mo $(BUILD_DIR)/dis_sample.mo

.PHONY: all selfhost test test-selective test-maynix64 test-maynix dis clean
