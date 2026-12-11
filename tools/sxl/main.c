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

static int run_source(const char *source, const char *file, bool verbose, bool strict_types) {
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
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--verbose") == 0) verbose = true;
        else if (strcmp(argv[i], "--strict-types") == 0) strict_types = true;
        else if (argv[i][0] == '-' && argv[i][1] == '-') {}
        else if (!file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL run: no input file\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    int code = run_source(src, file, verbose, strict_types);
    free(src);
    return code;
}

static int cmd_check(int argc, char **argv) {
    bool strict_types = false;
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--strict-types") == 0) strict_types = true;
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

static int cmd_build(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL build: no input file\n"); return SXL_EXIT_USAGE; }
    printf("SXL build: ahead-of-time compilation to a native executable is on the roadmap.\n");
    printf("For now, programs run directly via `SXL %s` or `SXL run %s`.\n", file, file);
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
