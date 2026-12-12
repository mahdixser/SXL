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

clean:
	rm -f $(BIN) $(OBJ)

install: $(BIN)
	install -m 0755 $(BIN) $(DESTDIR)/usr/local/bin/$(BIN)
