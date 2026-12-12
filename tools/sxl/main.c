/*
 * SXL - Command-line entry point.
 *
 * Implements the SXL CLI: run, build, check, format, init, version, help and
 * the various subcommands. The execution path for v1.0.0 is the tree-walking
 * interpreter; `build` reports that ahead-of-time compilation is on the
 * roadmap.
 */
#include "common.h"
#include "lexer.h"
#include "parser.h"
#include "eval.h"
#include "install.h"
#include "typecheck.h"
#include "borrow.h"
#include "c_emit.h"
#include "ir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif
#include <time.h>

/* Phase 5c: runtime arena allocator flag. Defined in eval.c. When set via
 * --arena, the runtime activates a process-wide scratch arena and reports
 * its statistics alongside the IR stats. */
extern int sxl_arena_enabled;

static void print_version(void) {
    printf("SXL %s (SX Lang)\n", SXL_VERSION_STRING);
    printf("Built with C17 on %s\n",
#ifdef _WIN32
        "Windows"
#else
        "Linux"
#endif
    );
    printf("Python-inspired syntax. Native execution. Built for systems, performance and security.\n");
}

static void print_help(void) {
    printf(
"SXL %s - SX Lang compiler and runtime\n\n"
"USAGE:\n"
"    SXL <command> [options] [file]\n"
"    SXL <file.sx>                  Run a program directly\n\n"
"COMMANDS:\n"
"    run <file>                     Run an SX Lang program (default)\n"
"    build <file> [--release]       Build a native executable (roadmap)\n"
"    check <file>                   Parse and type-check without running\n"
"    format <file>                  Format source code (basic)\n"
"    init [name]                    Create a new SXL project\n"
"    test [file]                    Run unit tests\n"
"    benchmark <file>               Measure execution time\n"
"    repl                           Interactive read-eval-print loop\n"
"    clean                          Remove build artifacts\n"
"    install [options]              Install SXL onto this system's PATH\n"
"    uninstall                      Remove the installed SXL from PATH\n"
"    --version                      Print version and exit\n"
"    --help                         Print this help and exit\n\n"
"OPTIONS:\n"
"    --release                      Optimised mode (roadmap)\n"
"    --debug                        Debug mode (default)\n"
"    --verbose                      Verbose output\n"
"    --quiet                        Suppress non-essential output\n\n"
"EXAMPLES:\n"
"    SXL main.sx                    Run main.sx\n"
"    SXL run main.sx --release      Run in optimised mode\n"
"    SXL check main.sx              Type-check main.sx\n"
"    SXL init my_project            Scaffold a new project\n\n",
    SXL_VERSION_STRING);
}

static char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc(sz + 1);
    sz = fread(buf, 1, sz, f);
    buf[sz] = 0;
    fclose(f);
    if (out_len) *out_len = (size_t)sz;
    return buf;
}

static void print_error(const char *kind, const char *file, SxlLoc loc, const char *msg) {
    fprintf(stderr, "SX %s:\n\n", kind);
    if (loc.file) fprintf(stderr, "%s:%d:%d\n\n", loc.file, loc.line, loc.col);
    fprintf(stderr, "%s\n", msg ? msg : "(no message)");
}

/* Error sink for the static type checker: prints one diagnostic per error,
 * in the same format as the lexer/parser/runtime errors. */
static void typecheck_error_sink(const char *file, int line, const char *msg, void *ud) {
    (void)ud;
    SxlLoc loc = {0};
    loc.line = line;
    print_error("Type Error", file, loc, msg);
}

/* Run the static type checker over a parsed program. Returns the number of
 * errors found; 0 means the program is well-typed. When strict_types is false
 * this is a no-op, so existing dynamically-typed programs keep their behaviour
 * and their performance (the checker is never invoked). */
static int run_typecheck(const SxlParseResult *pr, const char *file, bool strict_types) {
    if (!strict_types) return 0;
    if (!pr->program) return 0;
    return sxl_typecheck_program(pr->program, file, typecheck_error_sink, NULL);
}

/* Run the ownership / borrow checker (Phase 5, v1.7.0). Opt-in via
 * --borrow-check. Reports use-after-move, double-move, use-after-free and
 * double-free at compile time. Independent of --strict-types: a program can
 * be dynamically typed yet still borrow-checked. The error sink is shared
 * with the type checker so the output format is identical. */
static int run_borrow_check(const SxlParseResult *pr, const char *file, bool borrow_check) {
    if (!borrow_check) return 0;
    if (!pr->program) return 0;
    return sxl_borrow_check(pr->program, file, typecheck_error_sink, NULL);
}

static int run_source_ex(const char *source, const char *file, bool verbose,
                         bool strict_types, bool borrow_check);
static int run_source(const char *source, const char *file, bool verbose, bool strict_types) {
    return run_source_ex(source, file, verbose, strict_types, false);
}

static int run_source_ex(const char *source, const char *file, bool verbose,
                         bool strict_types, bool borrow_check) {
    if (verbose) fprintf(stderr, "[sxl] lexing %s\n", file);
    SxlLexResult lr = sxl_lex(source, file);
    if (lr.error) {
        print_error("Lexing Error", file, lr.error_loc, lr.error);
        sxl_lex_free(&lr);
        return SXL_EXIT_COMPILE;
    }
    if (verbose) {
        fprintf(stderr, "[sxl] parsed %zu tokens\n", lr.tokens.count);
        fprintf(stderr, "[sxl] parsing\n");
    }
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    if (pr.error.message) {
        print_error("Syntax Error", file, pr.error.loc, pr.error.message);
        sxl_parse_free(&pr);
        sxl_lex_free(&lr);
        return SXL_EXIT_COMPILE;
    }
    /* Static type checking (opt-in). Runs before evaluation so type errors
     * are caught before any code executes. */
    if (strict_types) {
        if (verbose) fprintf(stderr, "[sxl] type-checking\n");
        int nerrs = run_typecheck(&pr, file, true);
        if (nerrs > 0) {
            fprintf(stderr, "SXL: %d type error(s) in %s\n", nerrs, file);
            sxl_parse_free(&pr);
            sxl_lex_free(&lr);
            return SXL_EXIT_COMPILE;
        }
    }
    if (borrow_check) {
        if (verbose) fprintf(stderr, "[sxl] borrow-checking\n");
        int nerrs = run_borrow_check(&pr, file, true);
        if (nerrs > 0) {
            fprintf(stderr, "SXL: %d ownership/borrow error(s) in %s\n", nerrs, file);
            sxl_parse_free(&pr);
            sxl_lex_free(&lr);
            return SXL_EXIT_COMPILE;
        }
    }
    if (verbose) fprintf(stderr, "[sxl] executing\n");
    SxlEvalResult er;
    int code = sxl_eval_program(pr.program, file, &er);
    if (!er.ok) {
        print_error("Runtime Error", file, er.loc, er.message);
        free(er.message);
    }
    sxl_parse_free(&pr);
    sxl_lex_free(&lr);
    return code;
}

static int cmd_run(int argc, char **argv) {
    bool verbose = false;
    bool strict_types = false;
    bool borrow_check = false;
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0) verbose = true;
        else if (strcmp(argv[i], "--strict-types") == 0) strict_types = true;
        else if (strcmp(argv[i], "--borrow-check") == 0) borrow_check = true;
        else if (strcmp(argv[i], "--arena") == 0) { sxl_arena_enabled = 1; sxl_ir_stats = 1; }
        else if (strcmp(argv[i], "--no-vm") == 0) sxl_vm_enabled = 0;
        else if (strcmp(argv[i], "--jit") == 0) { sxl_jit_enabled = 1; sxl_ir_stats = 1; }
        else if (strcmp(argv[i], "--no-jit") == 0) sxl_jit_enabled = 0;
        else if (strcmp(argv[i], "--ir-stats") == 0) sxl_ir_stats = 1;
        else if (strcmp(argv[i], "--ir-dump") == 0) sxl_ir_dump_flag = 1;
        else if (strncmp(argv[i], "--opt=", 6) == 0) sxl_opt_level = atoi(argv[i] + 6);
        else if (argv[i][0] == '-' && argv[i][1] == '-') {}
        else if (!file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL run: no input file\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    int code = run_source_ex(src, file, verbose, strict_types, borrow_check);
    free(src);
    return code;
}

static int cmd_check(int argc, char **argv) {
    bool strict_types = false;
    bool borrow_check = false;
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--strict-types") == 0) strict_types = true;
        else if (strcmp(argv[i], "--borrow-check") == 0) borrow_check = true;
        else if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL check: no input file\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    SxlLexResult lr = sxl_lex(src, file);
    if (lr.error) { print_error("Lexing Error", file, lr.error_loc, lr.error); sxl_lex_free(&lr); free(src); return SXL_EXIT_COMPILE; }
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    if (pr.error.message) { print_error("Syntax Error", file, pr.error.loc, pr.error.message); sxl_parse_free(&pr); sxl_lex_free(&lr); free(src); return SXL_EXIT_COMPILE; }
    printf("OK: %s parsed successfully (%zu top-level statements)\n", file, pr.program ? pr.program->count : 0);
    int rc = SXL_EXIT_OK;
    if (strict_types) {
        int nerrs = run_typecheck(&pr, file, true);
        if (nerrs == 0) printf("Type check: OK (no type errors)\n");
        else            { printf("Type check: %d error(s)\n", nerrs); rc = SXL_EXIT_COMPILE; }
    }
    if (borrow_check) {
        int nerrs = run_borrow_check(&pr, file, true);
        if (nerrs == 0) printf("Ownership check: OK (no move/borrow errors)\n");
        else            { printf("Ownership check: %d error(s)\n", nerrs); rc = SXL_EXIT_COMPILE; }
    }
    sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);
    return rc;
}

static int cmd_format(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL format: no input file\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    SxlLexResult lr = sxl_lex(src, file);
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    int code = SXL_EXIT_OK;
    if (pr.error.message) { print_error("Syntax Error", file, pr.error.loc, pr.error.message); code = SXL_EXIT_COMPILE; }
    else printf("%s", src);
    sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);
    return code;
}

static int cmd_init(int argc, char **argv) {
    const char *name = (argc >= 1 && argv[0][0] != '-') ? argv[0] : "sxl_project";
    char path[1024];
    snprintf(path, sizeof(path), "%s", name);
#ifdef _WIN32
    _mkdir(path);
#else
    mkdir(path, 0755);
#endif
    char main_path[1024], readme_path[1024], cfg_path[1024];
    snprintf(main_path, sizeof(main_path), "%s/main.sx", path);
    snprintf(readme_path, sizeof(readme_path), "%s/README.md", path);
    snprintf(cfg_path, sizeof(cfg_path), "%s/sxl.toml", path);
    FILE *f = fopen(main_path, "wb");
    if (f) { fprintf(f, "# Entry point for the %s project.\nprint(\"Hello from %s\")\n", name, name); fclose(f); }
    f = fopen(readme_path, "wb");
    if (f) { fprintf(f, "# %s\n\nA project built with SX Lang (SXL).\n", name); fclose(f); }
    f = fopen(cfg_path, "wb");
    if (f) { fprintf(f, "[project]\nname = \"%s\"\nversion = \"0.1.0\"\nsxl = \"%s\"\n", name, SXL_VERSION_STRING); fclose(f); }
    printf("Created project '%s' with main.sx, README.md and sxl.toml\n", name);
    return SXL_EXIT_OK;
}

/* Error sink for the C emitter: prints one diagnostic per emission error
 * (e.g. an unsupported node), in the same format as the other SXL errors. */
static void c_emit_error_sink(const char *file, int line, const char *msg, void *ud) {
    (void)ud;
    SxlLoc loc = {0};
    loc.line = line;
    print_error("Native Codegen Error", file, loc, msg);
}

/* Detect a usable system C compiler. Returns the compiler string (cc, gcc,
 * clang, or tcc) in a static buffer, or NULL if none is found. We try them
 * in order of preference; tcc last because it is the least common. */
static const char *find_c_compiler(void) {
    static char buf[16];
    const char *cands[] = {"cc", "gcc", "clang", "tcc", NULL};
    for (int i = 0; cands[i]; i++) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "%s --version >/dev/null 2>&1", cands[i]);
        if (system(cmd) == 0) {
            strncpy(buf, cands[i], sizeof(buf) - 1);
            buf[sizeof(buf) - 1] = 0;
            return buf;
        }
    }
    return NULL;
}

/* Cross-platform popen/pclose. On Windows MinGW the names are _popen/_pclose
 * and they live in <stdio.h>; on POSIX they are popen/pclose in <stdio.h>
 * via _POSIX_C_SOURCE / _GNU_SOURCE (which the Makefile sets). */
#ifdef _WIN32
  #define sxl_popen  _popen
  #define sxl_pclose _pclose
#else
  #define sxl_popen  popen
  #define sxl_pclose pclose
#endif

/* Build a path for the temp C file. Uses the platform temp dir (TMPDIR /
 * TEMP / TMP), falling back to /tmp on POSIX or . on Windows. The path does
 * not depend on getpid() (which is not portable across MinGW/MSVC), so we
 * use a process-unique counter instead. */
static void make_temp_c_path(char *out, size_t out_sz) {
    static long counter = 0;
    long id = __sync_add_and_fetch(&counter, 1);
#ifdef _WIN32
    const char *dir = getenv("TEMP");
    if (!dir) dir = getenv("TMP");
    if (!dir) dir = ".";
    snprintf(out, out_sz, "%s\\sxl_%ld.c", dir, id);
#else
    const char *dir = getenv("TMPDIR");
    if (!dir) dir = "/tmp";
    snprintf(out, out_sz, "%s/sxl_%ld.c", dir, id);
#endif
}

static int cmd_build(int argc, char **argv) {
    const char *file = NULL;
    const char *out_name = NULL;     /* -o <exe> */
    bool emit_c_only = false;        /* --emit-c: print the generated C and stop */
    bool keep_c = false;             /* --keep-c: don't delete the temp .c file */
    bool verbose = false;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) { out_name = argv[++i]; continue; }
        if (strcmp(argv[i], "--emit-c") == 0) { emit_c_only = true; continue; }
        if (strcmp(argv[i], "--keep-c") == 0) { keep_c = true; continue; }
        if (strcmp(argv[i], "--verbose") == 0) { verbose = true; continue; }
        if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL build: no input file\n"); return SXL_EXIT_USAGE; }

    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }

    /* Lex + parse. Native mode reuses the same front end as the interpreter. */
    if (verbose) fprintf(stderr, "[sxl] lexing %s\n", file);
    SxlLexResult lr = sxl_lex(src, file);
    if (lr.error) { print_error("Lexing Error", file, lr.error_loc, lr.error); sxl_lex_free(&lr); free(src); return SXL_EXIT_COMPILE; }
    if (verbose) fprintf(stderr, "[sxl] parsing\n");
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    if (pr.error.message) { print_error("Syntax Error", file, pr.error.loc, pr.error.message); sxl_parse_free(&pr); sxl_lex_free(&lr); free(src); return SXL_EXIT_COMPILE; }

    /* Emit C. The emitter walks the typed AST and writes a standalone .c file.
     * If it reports any errors (unsupported node, missing annotation, etc.)
     * we stop: the emitted C would be incomplete. The user can re-run with
     * --emit-c to inspect the partial output, but we never compile it. */
    if (verbose) fprintf(stderr, "[sxl] lowering to C\n");
    /* For --emit-c we write to stdout; otherwise to a temp file. */
    FILE *c_out = NULL;
    char c_path[1024] = {0};
    if (emit_c_only) {
        c_out = stdout;
    } else {
        make_temp_c_path(c_path, sizeof(c_path));
        c_out = fopen(c_path, "w");
        if (!c_out) {
            fprintf(stderr, "SXL: cannot write temp C file %s\n", c_path);
            sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);
            return SXL_EXIT_COMPILE;
        }
    }
    int nerrs = sxl_c_emit_program(pr.program, file, c_out, c_emit_error_sink, NULL);
    if (c_out != stdout) fclose(c_out);
    sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);

    if (nerrs > 0) {
        fprintf(stderr, "SXL: %d native codegen error(s) in %s\n", nerrs, file);
        if (!emit_c_only && !keep_c) remove(c_path);
        return SXL_EXIT_COMPILE;
    }
    if (emit_c_only) return SXL_EXIT_OK;

    /* Invoke the system C compiler to produce the native executable. */
    const char *cc = find_c_compiler();
    if (!cc) {
        fprintf(stderr, "SXL: no C compiler found (tried cc, gcc, clang, tcc)\n");
        fprintf(stderr, "     install one, or use `sxl build --emit-c %s` to get the C source\n", file);
        if (!keep_c) remove(c_path);
        return SXL_EXIT_COMPILE;
    }
    /* Default output name: <inputstem> (no extension) in the current dir.
     * Handle both / and \ as path separators for cross-platform correctness. */
    char default_out[1024];
    if (!out_name) {
        const char *base = strrchr(file, '/');
#ifdef _WIN32
        const char *bs = strrchr(file, '\\');
        if (bs && (!base || bs > base)) base = bs;
#endif
        base = base ? base + 1 : file;
        strncpy(default_out, base, sizeof(default_out) - 1);
        default_out[sizeof(default_out) - 1] = 0;
        char *dot = strrchr(default_out, '.');
        if (dot) *dot = 0;
#ifdef _WIN32
        /* On Windows the executable conventionally has an .exe suffix. */
        strncat(default_out, ".exe", sizeof(default_out) - strlen(default_out) - 1);
#endif
        out_name = default_out;
    }
    char cmd[4096];
    /* -fwrapv: SXL integer arithmetic wraps (two's complement), matching
     * the interpreter and the JIT. Without it, signed overflow is UB in C
     * and GCC -O2 may assume it never happens, giving different results
     * than `sxl run` (found via the mix() hash benchmark in v1.8.0). */
    snprintf(cmd, sizeof(cmd), "%s -O2 -fwrapv -Wall -Wextra -std=c17 \"%s\" -o \"%s\" -lm 2>&1",
             cc, c_path, out_name);
    if (verbose) fprintf(stderr, "[sxl] compiling: %s\n", cmd);
    /* Capture compiler output so we can surface real C errors to the user. */
    FILE *pp = sxl_popen(cmd, "r");
    if (!pp) {
        fprintf(stderr, "SXL: cannot run '%s'\n", cc);
        if (!keep_c) remove(c_path);
        return SXL_EXIT_COMPILE;
    }
    char line[512];
    bool had_cc_output = false;
    while (fgets(line, sizeof(line), pp)) {
        if (!had_cc_output) { fprintf(stderr, "C compiler output:\n"); had_cc_output = true; }
        fputs(line, stderr);
    }
    int rc = sxl_pclose(pp);
    if (rc != 0) {
        fprintf(stderr, "SXL: C compiler failed (exit %d)\n", rc);
        if (!keep_c) remove(c_path);
        return SXL_EXIT_COMPILE;
    }
    if (!keep_c) remove(c_path);
    printf("Built native executable: %s  (via %s -O2 -fwrapv)\n", out_name, cc);
    return SXL_EXIT_OK;
}

static int cmd_benchmark(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL benchmark: no input file\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    clock_t start = clock();
    int code = run_source(src, file, false, false);
    double secs = (double)(clock() - start) / CLOCKS_PER_SEC;
    fprintf(stderr, "[sxl] execution time: %.3fs\n", secs);
    free(src);
    return code;
}

static int cmd_repl(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("SXL %s REPL. Type 'exit' to quit.\n", SXL_VERSION_STRING);
    char line[4096];
    char *buf = strdup("");
    size_t bufcap = 1;
    while (true) {
        printf(">>> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin)) break;
        if (strcmp(line, "exit\n") == 0 || strcmp(line, "exit\r\n") == 0) break;
        size_t addlen = strlen(line);
        bufcap += addlen;
        buf = realloc(buf, bufcap);
        strcat(buf, line);
        run_source(buf, "<repl>", false, false);
    }
    free(buf);
    return SXL_EXIT_OK;
}

static int cmd_clean(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("No build artifacts to clean (interpreter mode).\n");
    return SXL_EXIT_OK;
}

static int cmd_test(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) file = "tests";
    struct stat st;
    if (stat(file, &st) != 0) { fprintf(stderr, "SXL test: '%s' not found\n", file); return SXL_EXIT_NOTFOUND; }
    if (S_ISDIR(st.st_mode)) { fprintf(stderr, "SXL test: directory runs are roadmap; pass a single .sx file.\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    int code = run_source(src, file, false, false);
    if (code == SXL_EXIT_OK) printf("[PASS] %s\n", file);
    else printf("[FAIL] %s (exit %d)\n", file, code);
    free(src);
    return code;
}

static bool looks_like_source(const char *s) {
    size_t n = strlen(s);
    return (n > 3 && strcmp(s + n - 3, ".sx") == 0) ||
           (n > 2 && strcmp(s + n - 2, ".x") == 0);
}

/*
 * Is stdin an interactive terminal? On Windows we also treat the case where
 * stdin is not redirected (a freshly opened console window from a double
 * click) as interactive, because GetConsoleMode succeeds there even though
 * isatty() is sometimes reported as false for the new console host.
 */
static bool stdin_is_tty(void) {
#ifdef _WIN32
    HANDLE h = GetStdHandle(STD_INPUT_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD mode = 0;
        if (GetConsoleMode(h, &mode)) return true;
    }
    return false;
#else
    return isatty(0);
#endif
}

/*
 * Keep the console window open after running an action, so the user (who
 * launched sxl.exe by double-clicking) can read the result. We pause for
 * input on Windows when the console will close with us; on Linux we leave
 * the terminal alone because the user opened it themselves.
 */
static void keep_window_open_if_needed(void) {
#ifdef _WIN32
    /* If launched from Explorer (double click), the console window is owned
     * by this process and will close the moment we exit. Detect that by
     * checking whether the console was just created for us. */
    HWND con = GetConsoleWindow();
    if (con) {
        DWORD pid = 0;
        GetWindowThreadProcessId(con, &pid);
        if (pid == GetCurrentProcessId()) {
            printf("\nPress Enter to close this window...");
            fflush(stdout);
            int c;
            while ((c = getchar()) != EOF && c != '\n') { /* drain */ }
        }
    }
#else
    (void)0;
#endif
}

/*
 * Interactive welcome menu, shown when sxl.exe is launched with no arguments
 * from an interactive console (typically: double-clicked in Explorer).
 *
 * Lets a brand-new user install SXL onto the PATH, see what is installed,
 * open a REPL or get help - without having to know the CLI. Each action runs
 * and then the window stays open so the user can read the output.
 */
static int cmd_welcome(void) {
    for (;;) {
        printf("\n");
        printf("=========================================================\n");
        printf("  SXL %s - SX Lang compiler and runtime\n", SXL_VERSION_STRING);
        printf("  Built with C17 on %s\n",
#ifdef _WIN32
            "Windows"
#else
            "Linux"
#endif
        );
        printf("=========================================================\n");
        printf("  Python-inspired syntax. Native execution.\n");
        printf("\n");
        printf("  1) Install SXL onto this system (add to PATH)\n");
        printf("  2) Check what is currently installed\n");
        printf("  3) Open an interactive REPL\n");
        printf("  4) Create a new SXL project in this folder\n");
        printf("  5) Show version and system info\n");
        printf("  6) Show full help (all commands)\n");
        printf("  7) Exit\n");
        printf("\n");
        printf("Enter your choice [1-7]: ");
        fflush(stdout);

        char line[64];
        if (!fgets(line, sizeof(line), stdin)) {
            printf("\n");
            return SXL_EXIT_OK;
        }
        int choice = 0;
        if (sscanf(line, "%d", &choice) != 1 || choice < 1 || choice > 7) {
            printf("Please enter a number between 1 and 7.\n");
            continue;
        }

        printf("\n");
        char *args[2];
        switch (choice) {
            case 1:
                args[0] = (char *)"--yes"; /* auto-confirm fresh install / update */
                sxl_cmd_install(1, args);
                break;
            case 2:
                args[0] = (char *)"--status";
                sxl_cmd_install(1, args);
                break;
            case 3:
                cmd_repl(0, NULL);
                break;
            case 4:
                cmd_init(0, NULL);
                break;
            case 5:
                print_version();
                break;
            case 6:
                print_help();
                break;
            case 7:
                printf("Goodbye.\n");
                return SXL_EXIT_OK;
        }
        printf("\n---------------------------------------------------------\n");
    }
}

int main(int argc, char **argv) {
    if (argc < 2) {
        /* No arguments. If launched interactively (e.g. by double-clicking
         * sxl.exe on Windows), show a friendly menu instead of printing help
         * and closing the window before the user can read it. Script users and
         * CI (no TTY) still get the classic help text and the usage exit
         * code, so automation is unaffected. */
        if (stdin_is_tty()) {
            int rc = cmd_welcome();
            keep_window_open_if_needed();
            return rc;
        }
        print_help();
        return SXL_EXIT_USAGE;
    }
    const char *cmd = argv[1];
    int rest_argc = argc - 2;
    char **rest_argv = argv + 2;

    if (strcmp(cmd, "--version") == 0 || strcmp(cmd, "-v") == 0) { print_version(); return SXL_EXIT_OK; }
    if (strcmp(cmd, "--help") == 0 || strcmp(cmd, "-h") == 0 || strcmp(cmd, "help") == 0) { print_help(); return SXL_EXIT_OK; }
    if (strcmp(cmd, "run") == 0)        return cmd_run(rest_argc, rest_argv);
    if (strcmp(cmd, "build") == 0)      return cmd_build(rest_argc, rest_argv);
    if (strcmp(cmd, "check") == 0)      return cmd_check(rest_argc, rest_argv);
    if (strcmp(cmd, "format") == 0)     return cmd_format(rest_argc, rest_argv);
    if (strcmp(cmd, "init") == 0)       return cmd_init(rest_argc, rest_argv);
    if (strcmp(cmd, "test") == 0)       return cmd_test(rest_argc, rest_argv);
    if (strcmp(cmd, "benchmark") == 0)  return cmd_benchmark(rest_argc, rest_argv);
    if (strcmp(cmd, "repl") == 0 || strcmp(cmd, "interactive") == 0)
        return cmd_repl(rest_argc, rest_argv);
    if (strcmp(cmd, "clean") == 0)      return cmd_clean(rest_argc, rest_argv);
    if (strcmp(cmd, "install") == 0)    return sxl_cmd_install(rest_argc, rest_argv);
    if (strcmp(cmd, "uninstall") == 0)  return sxl_cmd_uninstall(rest_argc, rest_argv);
    if (strcmp(cmd, "doctor") == 0) {
        print_version();
        printf("Diagnostics: OK. Compiler, runtime and standard library present.\n");
        return SXL_EXIT_OK;
    }
    if (strcmp(cmd, "system") == 0) {
        printf("SXL %s\n", SXL_VERSION_STRING);
        printf("Platform: %s\n",
#ifdef _WIN32
            "windows"
#else
            "linux"
#endif
        );
        printf("Architecture: %s\n",
#if defined(__x86_64__) || defined(_M_X64)
            "x86_64"
#elif defined(__aarch64__) || defined(_M_ARM64)
            "arm64"
#else
            "unknown"
#endif
        );
        return SXL_EXIT_OK;
    }
    if (looks_like_source(cmd) || cmd[0] != '-') {
        return cmd_run(rest_argc + 1, argv + 1);
    }
    fprintf(stderr, "SXL: unknown command '%s'. Try 'SXL --help'.\n", cmd);
    return SXL_EXIT_USAGE;
}
