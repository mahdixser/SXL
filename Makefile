# SXL - Build configuration
#
# A single static binary containing the compiler, runtime and standard
# library. No external dependencies are required to build SXL itself; the
# only third-party API used at runtime is the platform socket API for the
# `network` module, which is part of libc on Linux and ws2_32 on Windows.

VERSION := 1.40.0

CC      ?= gcc
# v1.34.0 lightweight build (Rust-like footprint): section-level GC lets the
# linker drop unreferenced code/data (-12% binary size), with zero semantic
# change - verified by the full test suite and the speedtest matrix.
CFLAGS  ?= -std=c17 -D_GNU_SOURCE -O2 -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -Wno-unused-but-set-variable -Wno-unused-result -Wno-unused-function -Icompiler -Icompiler/lexer -Icompiler/ast -Icompiler/parser -Icompiler/semantic -Icompiler/codegen -Icompiler/ir -Icompiler/jit -Icompiler/core -Itools/sxl
LDFLAGS ?= -Wl,--gc-sections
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
    BINRT := sxlrt
    LDLIBS += -lrt -lpthread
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
BINRT ?= sxlrt

SRC = \
    compiler/lexer/lexer.c \
    compiler/ast/ast.c \
    compiler/parser/parser.c \
    compiler/semantic/type.c \
    compiler/semantic/typecheck.c \
    compiler/semantic/borrow.c \
    compiler/semantic/sxl_conc_rt.c \
    compiler/semantic/sxl_deflate.c \
    compiler/semantic/tui.c \
    compiler/codegen/c_emit.c \
    compiler/core/aot_boot.c \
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

all: $(BIN) $(BINRT)

# v1.19.0: header dependencies were missing entirely - $(HDRS) expanded
# empty, so editing compiler/common.h (the version string lives there)
# silently failed to rebuild anything. Both binaries now depend on the
# shared headers; a version bump rebuilds.
HDRS = compiler/common.h compiler/ast/ast.h compiler/ir/ir.h \
    compiler/ir/aot_reloc.h compiler/jit/jit.h compiler/parser/parser.h \
    compiler/semantic/eval.h compiler/core/sxl_arena.h \
    compiler/semantic/builtins.inc compiler/semantic/sxl_conc_rt.h

$(BIN): $(SRC) $(HDRS)
	$(CC) $(CFLAGS) -o $(BIN) $(SRC) $(LDFLAGS) $(LDLIBS)

# v1.27.0: Windows cross build (llvm-mingw). Same sources, one shim:
# compiler/core/win_compat.h routes mmap/mprotect/munmap/sysconf to
# VirtualAlloc/VirtualProtect; the network module already targets ws2_32.
CC_WIN    ?= x86_64-w64-mingw32-gcc
LDLIBS_WIN ?= -lm -lws2_32 -lbcrypt
sxl.exe: $(SRC)
	$(CC_WIN) $(CFLAGS) -o $@ $(SRC) $(LDFLAGS) $(LDLIBS_WIN)

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

# v1.12.0: the AOT template executable - the prebuilt runtime the
# compiler appends program payloads to. Contains evaluator, VM, JIT
# helpers, arena and boot loader; NO compiler, NO generated code.
SXLRT_SRC = \
    compiler/lexer/lexer.c \
    compiler/ast/ast.c \
    compiler/parser/parser.c \
    compiler/semantic/eval.c \
    compiler/semantic/sxl_conc_rt.c \
    compiler/semantic/sxl_deflate.c \
    compiler/semantic/tui.c \
    compiler/ir/vm.c \
    compiler/jit/jit.c \
    compiler/ir/ir_build.c \
    compiler/ir/opt.c \
    compiler/semantic/type.c \
    compiler/core/sxl_arena.c \
    compiler/core/aot_boot.c \
    compiler/core/sxlrt.c

$(BINRT): $(SXLRT_SRC) $(HDRS)
	$(CC) $(CFLAGS) -o $@ $(SXLRT_SRC) $(LDFLAGS) $(LDLIBS)

sxlrt: $(BINRT)

test: $(BIN) $(BINRT)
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
	# v1.34.0: bugs 5/1/2/3 regression - lexer //=/**=, typed-slot int->f64
	# coercion, and the JIT div-fork dirty-register sync. Five backends
	# (evaluator, no-vm, VM opt0/opt2, JIT) must agree byte-for-byte, and
	# the standalone AOT binary too.
	./$(BIN) test tests/test_v134_bugs.sx
	./$(BIN) test tests/test_v134_hw.sx
	./$(BIN) test tests/test_v135_bugs.sx
	./$(BIN) test tests/test_v136_bugs.sx
	./$(BIN) test tests/test_v137_args.sx
	./$(BIN) test tests/test_v138_super.sx
	./$(BIN) test tests/test_v139_bigint.sx
	# v1.41.0: OOP completion + the tui/UI module (the headless driver keeps
	# the UI suite deterministic - no terminal required)
	./$(BIN) test tests/test_v147_oop.sx
	./$(BIN) test tests/test_v147_tui.sx
	# v1.42.0: mouse events + Checkbox/RadioGroup widgets (headless)
	./$(BIN) test tests/test_v148.sx
	# v1.43.0: Table/Modal/MenuBar + the overlay draw pass
	./$(BIN) test tests/test_v149.sx
	# v1.44.0: the ScrollBar widget bound to a Table
	./$(BIN) test tests/test_v150.sx
	# v1.45.0: mouse drag/wheel routing, scrollbar drag, resize hook
	./$(BIN) test tests/test_v151.sx
	./$(BIN) test tests/test_v140_gen.sx
	./$(BIN) test tests/test_v141_biglit.sx
	./$(BIN) test tests/test_v142_next_send.sx
	./$(BIN) test tests/test_v143_audit.sx
	./$(BIN) test tests/test_v144_kwargs.sx
	./$(BIN) test tests/test_v145_overflow.sx
	./$(BIN) test tests/test_v146_sideeffect.sx
	@for f in tests/*.sx examples/*.sx benchmarks/speedtest/src/sxl/*.sx; do ./$(BIN) fmt "$$f" >/dev/null 2>&1 || { echo "[FAIL] fmt $$f"; exit 1; }; done; echo "[PASS] fmt sweep (all sources format)"
	./$(BIN) run tests/test_v134_bugs.sx > /tmp/sxl_v134_eval.out
	./$(BIN) run tests/test_v134_bugs.sx --no-vm > /tmp/sxl_v134_novm.out
	./$(BIN) run tests/test_v134_bugs.sx --opt=0 > /tmp/sxl_v134_opt0.out
	./$(BIN) run tests/test_v134_bugs.sx --opt=2 > /tmp/sxl_v134_opt2.out
	./$(BIN) run tests/test_v134_bugs.sx --jit > /tmp/sxl_v134_jit.out
	diff -q /tmp/sxl_v134_eval.out /tmp/sxl_v134_novm.out
	diff -q /tmp/sxl_v134_eval.out /tmp/sxl_v134_opt0.out
	diff -q /tmp/sxl_v134_eval.out /tmp/sxl_v134_opt2.out
	diff -q /tmp/sxl_v134_eval.out /tmp/sxl_v134_jit.out
	@# v1.37.0-wip: test_v134_bugs holds a 20-digit big integer literal
	@# (exact bigint now) whose function runs on the evaluator - the AOT
	@# policy rejects bail functions, so the AOT leg runs on test_v135
	@# (AOT-clean) with its own eval reference for the byte-parity diff.
	./$(BIN) run tests/test_v135_bugs.sx > /tmp/sxl_v135_eval.out
	./$(BIN) build tests/test_v135_bugs.sx --no-cache -o /tmp/sxl_v135_bin >/dev/null
	/tmp/sxl_v135_bin > /tmp/sxl_v135_aot.out
	diff -q /tmp/sxl_v135_eval.out /tmp/sxl_v135_aot.out
	@echo "[PASS] backend agreement (evaluator/VM x3/JIT/AOT) on tests/test_v134_bugs.sx"
	# v1.18.0: module-scope typed locals - the observer-free shape (typed
	# top-level loop, unannotated globals, del) and the def-observer shape.
	./$(BIN) test tests/test_v118.sx
	./$(BIN) test tests/test_v118_defs.sx
	./$(BIN) test tests/test_v119.sx
	./$(BIN) test tests/test_v1200_flat.sx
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
	# v1.23.0: bool-kind formatting through every boundary the ternary fix
	# and the top-level VM path can reach - ternaries, module-scope
	# containers, f-strings, call staging, reassignment flips. All five
	# backends must agree byte for byte.
	./$(BIN) run tests/test_v123.sx > /tmp/sxl_v123_eval.out
	./$(BIN) run tests/test_v123.sx --no-vm > /tmp/sxl_v123_novm.out
	./$(BIN) run tests/test_v123.sx --opt=0 > /tmp/sxl_v123_opt0.out
	./$(BIN) run tests/test_v123.sx --opt=2 > /tmp/sxl_v123_opt2.out
	./$(BIN) run tests/test_v123.sx --jit > /tmp/sxl_v123_jit.out
	diff -q /tmp/sxl_v123_eval.out /tmp/sxl_v123_novm.out
	diff -q /tmp/sxl_v123_eval.out /tmp/sxl_v123_opt0.out
	diff -q /tmp/sxl_v123_eval.out /tmp/sxl_v123_opt2.out
	diff -q /tmp/sxl_v123_eval.out /tmp/sxl_v123_jit.out
	@echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v123.sx"
	# v1.25.0: true-SIMD reduce shapes - 12 dual-accumulator variants plus
	# the vector pre-loop in the JIT/AOT. All five backends must agree
	# byte for byte (see CHANGELOG 1.25.0 for the shape list).
	./$(BIN) run tests/test_v125.sx > /tmp/sxl_v125_eval.out
	./$(BIN) run tests/test_v125.sx --no-vm > /tmp/sxl_v125_novm.out
	./$(BIN) run tests/test_v125.sx --opt=0 > /tmp/sxl_v125_opt0.out
	./$(BIN) run tests/test_v125.sx --opt=2 > /tmp/sxl_v125_opt2.out
	./$(BIN) run tests/test_v125.sx --jit > /tmp/sxl_v125_jit.out
	diff -q /tmp/sxl_v125_eval.out /tmp/sxl_v125_novm.out
	diff -q /tmp/sxl_v125_eval.out /tmp/sxl_v125_opt0.out
	diff -q /tmp/sxl_v125_eval.out /tmp/sxl_v125_opt2.out
	diff -q /tmp/sxl_v125_eval.out /tmp/sxl_v125_jit.out
	@echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v125.sx"
	# v1.12.0 Phase A: the AOT native backend (sxl build, shared codegen,
	# NO C transpilation) must agree byte-for-byte on every test file it
	# can compile; files using constructs the IR cannot express (closures,
	# classes, borrow/move semantics, list iteration) are rejected at
	# COMPILE TIME with a diagnostic - never silently wrong.
	@for t in tests/test_v180.sx tests/test_v190.sx tests/test_v190_zero.sx tests/test_v1100.sx tests/test_v120.sx tests/test_v1100_borrow.sx tests/test_v1100_borrow_elem_err.sx tests/test_v1100_borrow_contract_err.sx tests/test_basic.sx tests/test_v118.sx tests/test_v118_defs.sx tests/test_v119.sx tests/test_v1200_flat.sx tests/test_v123.sx examples/hello.sx examples/variables.sx examples/functions.sx examples/loops.sx examples/classes.sx examples/stdlib.sx; do \
	  ./$(BIN) run --no-vm $$t > /tmp/sxl_aot_ref.out; \
	  ./$(BIN) build -o /tmp/sxl_aot.bin $$t || exit 1; \
	  /tmp/sxl_aot.bin > /tmp/sxl_aot.out; \
	  diff -q /tmp/sxl_aot_ref.out /tmp/sxl_aot.out || exit 1; \
	  echo "[PASS] AOT native output byte-identical on $$t"; \
	done
	# v1.15.0 Phase B: the full-language stress test and the three borrow
	# files now compile (move = the inner expression; del = no-op guarded
	# by a whole-program read scan; try/except via the interpreter's
	# handler stack) and agree byte-for-byte with the evaluator.
	# v1.13.0: disassembly-level encoding tests (C7/0 imm32 form, frame
	# SIB+disp32 loads, mov_rr elimination) - exact byte assertions
	$(CC) $(CFLAGS) -w -o /tmp/sxl_enc_test tests/encoding_test.c \
	    compiler/lexer/lexer.c compiler/ast/ast.c compiler/parser/parser.c \
	    compiler/semantic/eval.c compiler/semantic/sxl_conc_rt.c \
	    compiler/semantic/sxl_deflate.c compiler/semantic/tui.c \
	    compiler/ir/vm.c compiler/ir/ir_build.c \
	    compiler/ir/opt.c compiler/semantic/type.c compiler/core/sxl_arena.c $(LDLIBS)
	/tmp/sxl_enc_test | tail -1
	# payload structure check: trailer magic, image magic, reloc sanity
	./$(BIN) build -o /tmp/sxl_aot.bin tests/test_v190.sx && \
	python3 -c "import struct; d=open('/tmp/sxl_aot.bin','rb').read(); m,t,pl,_=struct.unpack_from('<IIII',d,len(d)-16); assert m==0x314C5853; c,i,sl=struct.unpack_from('<III',d,t); assert pl==16+c+i+sl; ih=struct.unpack_from('<IIii',d,t+16+c); assert ih[0]==0x494C5853 and ih[1]==4 and ih[2]>0 and ih[3]>=0; no=ih[2]; end=t+16+c+i; tbl=struct.unpack_from('<'+str(1+no)+'I',d,end-4*(1+no)); assert tbl[0]==no and tbl[1]==0 and tbl[-1]<c; print('[PASS] AOT capsule structure (trailer/image header/fn offset table)')"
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
	# v1.26.0: the OSR/native cold path swallowed out-of-bounds list reads
	# (sxl_jit_op had no GET_LIST_IC/LIST_HDR cases and returned -1 without
	# setting *ok - exit 0, no diagnostic; the v1.25.0 parity harness caught
	# it). The error cases must RAISE on every backend now. Locations still
	# differ across backends (evaluator AST loc vs VM caller loc) - that
	# plumbing unification is recorded follow-up; what is contract here is
	# the raise + exit 3, never a silent success.
	@for m in "" "--no-vm" "--opt=0" "--opt=2" "--jit"; do \
	  ./$(BIN) run tests/test_v125_over.sx $$m >/dev/null 2>&1 && \
	    { echo "[FAIL] over-bound read accepted (mode '$$m')"; exit 1; }; \
	  ./$(BIN) run tests/test_v125_empty.sx $$m >/dev/null 2>&1 && \
	    { echo "[FAIL] empty-list read accepted (mode '$$m')"; exit 1; }; \
	done; \
	./$(BIN) build -o /tmp/sxl_v126.bin tests/test_v125_over.sx >/dev/null 2>&1 && \
	  /tmp/sxl_v126.bin >/dev/null 2>&1 && \
	  { echo "[FAIL] over-bound read accepted (AOT)"; exit 1; }; \
	./$(BIN) build -o /tmp/sxl_v126.bin tests/test_v125_empty.sx >/dev/null 2>&1 && \
	  /tmp/sxl_v126.bin >/dev/null 2>&1 && \
	  { echo "[FAIL] empty-list read accepted (AOT)"; exit 1; }; \
	echo "[PASS] test_v125_over/test_v125_empty raise on VM x4/JIT/AOT"
	# v1.28.0: real concurrency - threads under a GIL and fiber-based
	# async/await with an event loop. The threading file runs on the plain
	# harness only (wall-clock assertions); the async file is deterministic
	# and must agree across evaluator/VM x3/JIT (async bodies bail IR and
	# run on the evaluator; sync scaffolding keeps the native paths).
	./$(BIN) test tests/test_v128_threading.sx
	./$(BIN) test tests/test_v128_async.sx
	@for m in run "--no-vm" "--opt=0" "--opt=2" "--jit"; do \
	  ./$(BIN) run tests/test_v128_async.sx $$m > /tmp/sxl_v128_ref.out || \
	    { echo "[FAIL] async under mode '$$m'"; exit 1; }; \
	  ./$(BIN) run tests/test_v128_async.sx > /tmp/sxl_v128_base.out; \
	  diff -q /tmp/sxl_v128_ref.out /tmp/sxl_v128_base.out >/dev/null || \
	    { echo "[FAIL] async output diverges (mode '$$m')"; exit 1; }; \
	done; \
	echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v128_async.sx"
	# v1.29.0: enums (ADTs), match/case patterns and traits. The main file
	# is deterministic and must agree on every backend (match/enum/trait
	# bail IR, so all backends run the evaluator); the error file must
	# raise (exit 3) on the plain harness.
	./$(BIN) test tests/test_v129_adt.sx
	@for m in "" "--no-vm" "--opt=0" "--opt=2" "--jit"; do \
	  ./$(BIN) run tests/test_v129_adt.sx $$m > /tmp/sxl_v129_ref.out || \
	    { echo "[FAIL] adt under mode '$$m'"; exit 1; }; \
	  ./$(BIN) run tests/test_v129_adt.sx > /tmp/sxl_v129_base.out; \
	  diff -q /tmp/sxl_v129_ref.out /tmp/sxl_v129_base.out >/dev/null || \
	    { echo "[FAIL] adt output diverges (mode '$$m')"; exit 1; }; \
	done; \
	echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v129_adt.sx"
	./$(BIN) run tests/test_v129_adt_err.sx >/dev/null 2>&1 && \
	  { echo "[FAIL] trait non-conformance accepted"; exit 1; }; \
	echo "[PASS] tests/test_v129_adt_err.sx raises (interp)"
	# v1.30.0: compression - hand-rolled DEFLATE/gzip (round trips,
	# container magic, binary safety, CRC32, corrupt-input contract).
	# Deterministic: must agree across evaluator/VM x3/JIT.
	./$(BIN) test tests/test_v130_comp.sx
	@for m in "" "--no-vm" "--opt=0" "--opt=2" "--jit"; do \
	  ./$(BIN) run tests/test_v130_comp.sx $$m > /tmp/sxl_v130_ref.out || \
	    { echo "[FAIL] comp under mode '$$m'"; exit 1; }; \
	  ./$(BIN) run tests/test_v130_comp.sx > /tmp/sxl_v130_base.out; \
	  diff -q /tmp/sxl_v130_ref.out /tmp/sxl_v130_base.out >/dev/null || \
	    { echo "[FAIL] comp output diverges (mode '$$m')"; exit 1; }; \
	done; \
	echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v130_comp.sx"
	# v1.31.0: generics + SXP. The generics file is deterministic; the SXP
	# file writes its sxl_modules into a temp dir. The sxp CLI itself gets
	# an end-to-end block against a throwaway registry.
	./$(BIN) test tests/test_v131_gen.sx
	@for m in "" "--no-vm" "--opt=0" "--opt=2" "--jit"; do \
	  ./$(BIN) run tests/test_v131_gen.sx $$m > /tmp/sxl_v131_ref.out || \
	    { echo "[FAIL] gen under mode '$$m'"; exit 1; }; \
	  ./$(BIN) run tests/test_v131_gen.sx > /tmp/sxl_v131_base.out; \
	  diff -q /tmp/sxl_v131_ref.out /tmp/sxl_v131_base.out >/dev/null || \
	    { echo "[FAIL] gen output diverges (mode '$$m')"; exit 1; }; \
	done; \
	echo "[PASS] backend agreement (evaluator/VM x3/JIT) on tests/test_v131_gen.sx"
	rm -rf /tmp/sxl_v131 && mkdir -p /tmp/sxl_v131 && cd /tmp/sxl_v131 && \
	  $(CURDIR)/$(BIN) test $(CURDIR)/tests/test_v131_sxp.sx
	mkdir -p /tmp/sxl_v131/reg/mathlib /tmp/sxl_v131/reg/strkit && \
	  printf '[package]\nname = "mathlib"\nversion = "1.2.0"\n\n[dependencies]\n' > /tmp/sxl_v131/reg/mathlib/sxp.toml && \
	  printf 'def add(a, b):\n    return a + b\n' > /tmp/sxl_v131/reg/mathlib/mathlib.sx && \
	  printf '[package]\nname = "strkit"\nversion = "0.3.1"\n\n[dependencies]\nmathlib = "1.2.0"\n' > /tmp/sxl_v131/reg/strkit/sxp.toml && \
	  printf 'import mathlib\ndef shout(s):\n    return mathlib.add(len(s), 1)\n' > /tmp/sxl_v131/reg/strkit/strkit.sx && \
	  cd /tmp/sxl_v131 && $(CURDIR)/$(BIN) sxp init demo && \
	  SXP_REGISTRY=/tmp/sxl_v131/reg $(CURDIR)/$(BIN) sxp install strkit && \
	  printf 'import strkit\nimport mathlib\nr = mathlib.add(2, 3) + strkit.shout("ab")\nif r != 8:\n    raise "sxp e2e failed"\nprint("sxp e2e ok")\n' > /tmp/sxl_v131/main.sx && \
	  cd /tmp/sxl_v131 && $(CURDIR)/$(BIN) main.sx | grep -q "sxp e2e ok" && \
	  cd /tmp/sxl_v131 && $(CURDIR)/$(BIN) sxp list | grep -q "mathlib.sx" && \
	  echo "[PASS] sxp init/install/transitive-dep/list e2e"
	# v1.32.0: fmt/doc/dbg developer tools
	cp tests/test_v132_fmt.sx /tmp/sxl_fmt_in.sx && \
	  ./$(BIN) fmt -w /tmp/sxl_fmt_in.sx && \
	  ./$(BIN) run /tmp/sxl_fmt_in.sx | grep -q "fmt ok" && \
	  ./$(BIN) fmt /tmp/sxl_fmt_in.sx | grep -q "shape_area" && \
	  echo "[PASS] sxl fmt round-trip (valid output, normalized layout)"
	./$(BIN) doc tests/test_v132_fmt.sx | grep -q "def shape_area" && \
	  echo "[PASS] sxl doc emits API reference"
	printf 'b 3\nn\np y\nc\n' | ./$(BIN) dbg tests/test_v132_dbg.sx | grep -q "y:" && \
	  echo "[PASS] sxl dbg breakpoints + expression print"

clean:
	rm -f $(BIN) $(OBJ)

install: $(BIN)
	install -m 0755 $(BIN) $(DESTDIR)/usr/local/bin/$(BIN)

.PHONY: version
version:
	@echo "SXL $(VERSION)"
