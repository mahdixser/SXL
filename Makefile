# SXL - Build configuration
#
# A single static binary containing the compiler, runtime and standard
# library. No external dependencies are required to build SXL itself; the
# only third-party API used at runtime is the platform socket API for the
# `network` module, which is part of libc on Linux and ws2_32 on Windows.

CC      ?= gcc
CFLAGS  ?= -std=c17 -D_GNU_SOURCE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-but-set-variable -Wno-unused-result -Wno-unused-function -Icompiler -Icompiler/lexer -Icompiler/ast -Icompiler/parser -Icompiler/semantic -Icompiler/codegen -Icompiler/ir -Icompiler/jit -Icompiler/core -Itools/sxl
LDFLAGS ?=
LDLIBS  ?= -lm

# Platform detection.
# Covers: Linux (uname -> Linux), MSYS2/MinGW shells (uname -> MINGW*_NT-*,
# MSYS_NT-*), and native cmd.exe/PowerShell where uname is absent (OS=Windows_NT).
UNAME_S := $(shell uname -s 2>/dev/null || echo Windows)
ifeq ($(OS),Windows_NT)
    BIN := sxl.exe
    LDLIBS += -lws2_32
else ifeq ($(UNAME_S),Linux)
    BIN := sxl
    LDLIBS += -lrt
else ifneq (,$(findstring MINGW,$(UNAME_S)))
    BIN := sxl.exe
    LDLIBS += -lws2_32
else ifneq (,$(findstring MSYS,$(UNAME_S)))
    BIN := sxl.exe
    LDLIBS += -lws2_32
else ifneq (,$(findstring UCRT64,$(UNAME_S)))
    BIN := sxl.exe
    LDLIBS += -lws2_32
endif

# Any unrecognized Unix platform: plain C build, no extra libs.
BIN ?= sxl

SRC = \
    compiler/lexer/lexer.c \
    compiler/ast/ast.c \
    compiler/parser/parser.c \
    compiler/semantic/type.c \
    compiler/semantic/typecheck.c \
    compiler/semantic/borrow.c \
    compiler/codegen/c_emit.c \
    compiler/semantic/eval.c \
    compiler/ir/ir_build.c \
    compiler/ir/opt.c \
    compiler/ir/vm.c \
    compiler/jit/jit.c \
    compiler/core/sxl_arena.c \
    tools/sxl/install.c \
    tools/sxl/main.c

OBJ = $(SRC:.c=.o)

.PHONY: all clean test install

all: $(BIN)

$(BIN): $(SRC)
	$(CC) $(CFLAGS) -o $(BIN) $(SRC) $(LDFLAGS) $(LDLIBS)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

test: $(BIN)
	./$(BIN) test tests/test_basic.sx
	./$(BIN) test tests/test_v120.sx
	./$(BIN) test examples/hello.sx
	./$(BIN) test examples/variables.sx
	./$(BIN) test examples/functions.sx
	./$(BIN) test examples/classes.sx
	./$(BIN) test examples/loops.sx
	./$(BIN) test examples/stdlib.sx
	./$(BIN) test examples/v1.1_features.sx
	./$(BIN) test examples/v1.2_features.sx
	./$(BIN) test examples/v1.7_features.sx
	./$(BIN) test examples/v1.8_jit.sx
	./$(BIN) test tests/test_v180.sx
	./$(BIN) run tests/test_v180.sx --opt=2
	./$(BIN) run tests/test_v180.sx --jit
	./$(BIN) test examples/v1.9_jit.sx
	./$(BIN) test tests/test_v190.sx
	# v1.9.0: the tree-walking evaluator, the VM (default/opt=0/opt=2) and
	# the JIT must agree byte-for-byte on the Phase 3 completion test.
	./$(BIN) run tests/test_v190.sx > /tmp/sxl_v190_eval.out
	./$(BIN) run tests/test_v190.sx --no-vm > /tmp/sxl_v190_novm.out
	./$(BIN) run tests/test_v190.sx --opt=0 > /tmp/sxl_v190_opt0.out
	./$(BIN) run tests/test_v190.sx --opt=2 > /tmp/sxl_v190_opt2.out
	./$(BIN) run tests/test_v190.sx --jit > /tmp/sxl_v190_jit.out
	diff -q /tmp/sxl_v190_eval.out /tmp/sxl_v190_novm.out
	diff -q /tmp/sxl_v190_eval.out /tmp/sxl_v190_opt0.out
	diff -q /tmp/sxl_v190_eval.out /tmp/sxl_v190_opt2.out
	diff -q /tmp/sxl_v190_eval.out /tmp/sxl_v190_jit.out
	@echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v190.sx"
	# v1.10.0: Phase 2 completion + Phase 4 runtime behaviour, same harness.
	./$(BIN) test tests/test_v1100.sx
	./$(BIN) run tests/test_v1100.sx > /tmp/sxl_v1100_eval.out
	./$(BIN) run tests/test_v1100.sx --no-vm > /tmp/sxl_v1100_novm.out
	./$(BIN) run tests/test_v1100.sx --opt=0 > /tmp/sxl_v1100_opt0.out
	./$(BIN) run tests/test_v1100.sx --opt=2 > /tmp/sxl_v1100_opt2.out
	./$(BIN) run tests/test_v1100.sx --jit > /tmp/sxl_v1100_jit.out
	diff -q /tmp/sxl_v1100_eval.out /tmp/sxl_v1100_novm.out
	diff -q /tmp/sxl_v1100_eval.out /tmp/sxl_v1100_opt0.out
	diff -q /tmp/sxl_v1100_eval.out /tmp/sxl_v1100_opt2.out
	diff -q /tmp/sxl_v1100_eval.out /tmp/sxl_v1100_jit.out
	@echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v1100.sx"
	# v1.10.0: --arena must not change observable behaviour (Phase 4a).
	./$(BIN) run tests/test_v1100.sx --arena > /tmp/sxl_v1100_arena.out 2>/dev/null
	diff -q /tmp/sxl_v1100_eval.out /tmp/sxl_v1100_arena.out
	@echo "[PASS] --arena output identity on tests/test_v1100.sx"
	# v1.10.0: borrow checker - no false positives, and the two error files
	# must be rejected.
	./$(BIN) run tests/test_v1100_borrow.sx --borrow-check
	@echo "[PASS] tests/test_v1100_borrow.sx accepted by --borrow-check"
	@if ./$(BIN) run tests/test_v1100_borrow_elem_err.sx --borrow-check >/dev/null 2>&1; then \
		echo "[FAIL] element use-after-move was not caught"; exit 1; \
	else \
		echo "[PASS] tests/test_v1100_borrow_elem_err.sx rejected by --borrow-check"; fi
	@if ./$(BIN) run tests/test_v1100_borrow_contract_err.sx --borrow-check >/dev/null 2>&1; then \
		echo "[FAIL] move-to-non-consuming-param was not caught"; exit 1; \
	else \
		echo "[PASS] tests/test_v1100_borrow_contract_err.sx rejected by --borrow-check"; fi
	# v1.9.0: divide-by-zero must still raise through the JIT escape hatch.
	@./$(BIN) run tests/test_v190_zero.sx --jit >/dev/null 2>&1 && \
	    { echo "[FAIL] zero-div did not raise under --jit"; exit 1; } || \
	    echo "[PASS] tests/test_v190_zero.sx raises under --jit"
	@./$(BIN) run tests/test_v190_zero.sx >/dev/null 2>&1 && \
	    { echo "[FAIL] zero-div did not raise (interp)"; exit 1; } || \
	    echo "[PASS] tests/test_v190_zero.sx raises (interp)"

clean:
	rm -f $(BIN) $(OBJ)

install: $(BIN)
	install -m 0755 $(BIN) $(DESTDIR)/usr/local/bin/$(BIN)
