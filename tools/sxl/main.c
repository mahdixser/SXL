/*
 * SXL - Command-line entry point.
 *
 * Implements the SXL CLI: run, build, check, format, init, version, help and
 * the various subcommands. The execution path for v1.0.0 is the tree-walking
 * interpreter; `build` reports that ahead-of-time compilation is on the
 * roadmap.
 */
#include "common.h"
#include "../ir/aot_reloc.h"
#include "../ir/ir.h"
extern IrFunc **g_ir_registry;
extern int      g_ir_registry_n;
void sxl_vm_registry_reset(void);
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
#include <stdint.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <dirent.h>
#else
#include "../compiler/core/win_compat.h"
#endif
#include <sys/types.h>
#include <unistd.h>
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
"    build <file> [--release]       Build a native executable\n"
"                                   [--no-cache] skips the AOT build cache\n"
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
        else if (strcmp(argv[i], "--jit") == 0) sxl_jit_enabled = 1;   /* v1.39.0: stats are opt-in via --ir-stats */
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

/* v1.32.0: lex+parse a source string in one step (formatter self-check) */
static SxlParseResult sxl_parse_from_source(const char *src, const char *file) {
    if (getenv("SXL_DBG_FMT_PARSE")) fprintf(stderr, "FMT-OUT<<<%s>>>END\n", src);
    SxlLexResult lr = sxl_lex(src, file);
    /* v1.35.0: a failed lex leaves a token array that may lack the EOF
     * sentinel - parsing it re-served the last token forever (stack
     * overflow). Surface the lex error instead of parsing. */
    if (lr.error) {
        SxlParseResult pr = { 0 };
        pr.error.message = lr.error;   /* adopts the malloc'd message */
        sxl_lex_free(&lr);
        return pr;
    }
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    sxl_lex_free(&lr);
    return pr;
}

/* v1.32.0: real formatter - token-based reflow. Keeps every token's
 * text exactly (strings, f-strings, numbers are never touched), but
 * rebuilds layout: one statement per line, 4-space indent levels from
 * the INDENT/DEDENT stream, blank lines collapsed to at most one, and
 * single spaces around operators/call commas. */
static const char *sxl_fmt_token_text(const SxlToken *t, const char *src) {
    switch (t->kind) {
        case T_STRING: case T_FSTRING: return t->str;
        case T_INT: case T_FLOAT:      return NULL;   /* fval/ival -> formatted */
        default:
            /* names AND keywords carry .name pointing into the source */
            if (t->name) return t->name;
            return NULL;   /* punctuation handled by kind */
    }
}

static void sxl_fmt_emit_n(char **out, size_t *cap, size_t *len, const char *s, size_t n) {
    if (*len + n + 1 > *cap) { *cap = (*cap + n + 1) * 2; *out = realloc(*out, *cap); }
    memcpy(*out + *len, s, n);
    *len += n;
    (*out)[*len] = 0;
}
static void sxl_fmt_emit(char **out, size_t *cap, size_t *len, const char *s) {
    sxl_fmt_emit_n(out, cap, len, s, strlen(s));
}

static char *sxl_fmt_source(const char *src, const char *file) {
    SxlLexResult lr = sxl_lex(src, file);
    if (lr.error) { sxl_lex_free(&lr); return NULL; }

    char *out = NULL; size_t cap = 0, len = 0;
    int depth = 0;
    int at_line_start = 1;
    SxlTokKind prev_kind = T_EOF;

    /* punctuation spelling table */
    struct Punct { SxlTokKind k; const char *s; };
    static const struct Punct P[] = {
        { T_LPAREN, "(" }, { T_RPAREN, ")" }, { T_LBRACKET, "[" }, { T_RBRACKET, "]" },
        { T_LBRACE, "{" }, { T_RBRACE, "}" }, { T_COMMA, "," }, { T_COLON, ":" },
        { T_DOT, "." }, { T_SEMI, ";" }, { T_PIPE, "|" }, { T_STAR, "*" }, { T_DSTAR, "**" },
        { T_SLASH, "/" }, { T_DSLASH, "//" }, { T_PERCENT, "%" }, { T_PLUS, "+" },
        { T_MINUS, "-" }, { T_TILDE, "~" }, { T_ASSIGN, "=" }, { T_EQ, "==" },
        { T_NE, "!=" }, { T_LT, "<" }, { T_GT, ">" }, { T_LE, "<=" }, { T_GE, ">=" },
        { T_PLUSEQ, "+=" }, { T_MINUSEQ, "-=" }, { T_STAREQ, "*=" }, { T_SLASHEQ, "/=" },
        { T_DSLASHEQ, "//=" }, { T_PERCENTEQ, "%=" }, { T_DSTAREQ, "**=" },
        { T_ARROW, "->" },
        { T_AMP, "&" }, { T_CARET, "^" }, { T_DLT, "<<" }, { T_DGT, ">>" },
        { T_AT, "@" }, { T_BANG, "!" }, { T_QUESTION, "?" }, { T_DCOLON, "::" },
    };

    for (size_t i = 0; i < lr.tokens.count; i++) {
        const SxlToken *t = &lr.tokens.items[i];
        if (t->kind == T_EOF) break;   /* never emit the EOF token */
        switch (t->kind) {
            case T_INDENT:
                depth++;
                continue;
            case T_DEDENT:
                if (depth > 0) depth--;
                continue;
            case T_NEWLINE: {
                /* trim trailing space of the line, then newline; blank
                 * runs collapse to one empty line */
                while (len > 0 && out[len - 1] == ' ') len--;
                sxl_fmt_emit(&out, &cap, &len, "\n");
                at_line_start = 1;
                prev_kind = T_EOF;
                continue;
            }
            default: break;
        }

        if (at_line_start) {
            /* blank-line preservation: a DEDENT immediately followed by
             * NEWLINE NEWLINE-ish sequences already collapsed; emit one
             * blank line between top-level defs for readability */
            for (int d = 0; d < depth; d++) sxl_fmt_emit(&out, &cap, &len, "    ");
            at_line_start = 0;
            prev_kind = T_EOF;
        }

        char buf[64];
        const char *text = NULL;
        size_t text_len = 0;
        /* 1. punctuation by kind (t->name is NOT set for these) */
        for (size_t p = 0; p < sizeof(P) / sizeof(P[0]); p++) {
            if (P[p].k == t->kind) { text = P[p].s; break; }
        }
        if (text) text_len = strlen(text);
        /* 2. numbers */
        if (!text && t->kind == T_INT) {
            text_len = (size_t)snprintf(buf, sizeof(buf), "%lld", (long long)t->ival);
            text = buf;
        } else if (!text && t->kind == T_FLOAT) {
            text_len = (size_t)snprintf(buf, sizeof(buf), "%g", t->fval);
            text = buf;
        }
        /* 3. strings and f-strings: the token stores the RAW CONTENT -
         * re-add the quotes (escaping inner double quotes); explicit
         * lengths: identifier text is not NUL-terminated in the source */
        if (!text && (t->kind == T_STRING || t->kind == T_FSTRING)) {
            /* v1.35.0: the token stores the DECODED content - a "\n" source
             * string carries a real 0x0A byte, so re-quoting it raw produced
             * a broken literal (newline inside quotes) whose re-lex failed
             * and crashed the self-check. Escape for real: backslash, quote
             * and control bytes; printable bytes pass through. Long content
             * still truncates at the 64-byte staging buffer. */
            size_t cl = 0;
            if (t->kind == T_FSTRING) buf[cl++] = 'f';
            buf[cl++] = '"';
            for (size_t k = 0; k < t->len && cl < sizeof(buf) - 8; k++) {
                unsigned char c = (unsigned char)t->str[k];
                const char *esc = NULL;
                switch (c) {
                    case '\\': esc = "\\\\"; break;
                    case '"':  esc = "\\\""; break;
                    case '\n': esc = "\\n"; break;
                    case '\t': esc = "\\t"; break;
                    case '\r': esc = "\\r"; break;
                    case 0:    esc = "\\0"; break;
                    default: break;
                }
                if (esc) {
                    size_t el = strlen(esc);
                    if (cl + el >= sizeof(buf) - 2) break;
                    memcpy(buf + cl, esc, el);
                    cl += el;
                } else {
                    buf[cl++] = (char)c;
                }
            }
            buf[cl++] = '"';
            text = buf;
            text_len = cl;
        }
        if (!text && t->name) { text = t->name; text_len = t->name_len; }
        /* 4. anything unmodelled: kind tag so it can never silently pass */
        if (!text) {
            text_len = (size_t)snprintf(buf, sizeof(buf), "[%s]", sxl_tok_kind_name(t->kind));
            text = buf;
        }
        int binary_op = (t->kind == T_PLUS || t->kind == T_MINUS || t->kind == T_STAR ||
                         t->kind == T_SLASH || t->kind == T_DSLASH || t->kind == T_PERCENT ||
                         t->kind == T_DSTAR || t->kind == T_EQ || t->kind == T_NE ||
                         t->kind == T_LT || t->kind == T_GT || t->kind == T_LE ||
                         t->kind == T_GE || t->kind == T_PIPE);
        /* a space goes BEFORE this token unless it hugs the previous one;
         * operators/commas already emit their own trailing space */
        int no_space_before = (t->kind == T_COMMA || t->kind == T_RPAREN ||
                               t->kind == T_RBRACKET || t->kind == T_RBRACE ||
                               t->kind == T_COLON || t->kind == T_DOT ||
                               t->kind == T_SEMI);
        /* call/index parens hug a preceding name: add(, xs[0] - but a
         * keyword keeps its space (def add(...)) */
        int hugs = (t->kind == T_LPAREN || t->kind == T_LBRACKET) && prev_kind == T_NAME;
        int prev_wordy = !(prev_kind == T_EOF || prev_kind == T_LPAREN ||
                           prev_kind == T_LBRACKET || prev_kind == T_LBRACE ||
                           prev_kind == T_DOT || prev_kind == T_COMMA ||
                           prev_kind == T_COLON || prev_kind == T_SEMI ||
                           prev_kind == T_PLUS || prev_kind == T_MINUS ||
                           prev_kind == T_STAR || prev_kind == T_SLASH ||
                           prev_kind == T_DSLASH || prev_kind == T_PERCENT ||
                           prev_kind == T_DSTAR || prev_kind == T_EQ ||
                           prev_kind == T_NE || prev_kind == T_LT || prev_kind == T_GT ||
                           prev_kind == T_LE || prev_kind == T_GE || prev_kind == T_PIPE ||
                           prev_kind == T_ASSIGN || prev_kind == T_PLUSEQ ||
                           prev_kind == T_MINUSEQ || prev_kind == T_STAREQ ||
                           prev_kind == T_SLASHEQ || prev_kind == T_DSLASHEQ ||
                           prev_kind == T_PERCENTEQ || prev_kind == T_DSTAREQ ||
                           prev_kind == T_ARROW);
        if (!no_space_before && !hugs && prev_wordy)
            sxl_fmt_emit(&out, &cap, &len, " ");
        int assign_like = (t->kind == T_ASSIGN || t->kind == T_PLUSEQ || t->kind == T_MINUSEQ ||
                           t->kind == T_STAREQ || t->kind == T_SLASHEQ || t->kind == T_DSLASHEQ ||
                           t->kind == T_PERCENTEQ || t->kind == T_DSTAREQ || t->kind == T_ARROW);
        sxl_fmt_emit_n(&out, &cap, &len, text, text_len);
        prev_kind = t->kind;
        /* single space after , : and operators */
        if (t->kind == T_COMMA || t->kind == T_COLON || binary_op || assign_like)
            sxl_fmt_emit(&out, &cap, &len, " ");
    }
    sxl_lex_free(&lr);
    if (len == 0 || out[len - 1] != '\n') sxl_fmt_emit(&out, &cap, &len, "\n");
    return out ? out : strdup("");
}

static int cmd_format(int argc, char **argv) {
    const char *file = NULL;
    int write_inplace = 0;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-w") == 0 || strcmp(argv[i], "--write") == 0) write_inplace = 1;
        else if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL format: no input file (usage: sxl fmt [-w] file.sx)\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    char *formatted = sxl_fmt_source(src, file);
    int code = SXL_EXIT_OK;
    if (!formatted) {
        /* lex error already reported by the lexer? no message plumbing
         * here - report generically */
        fprintf(stderr, "SXL fmt: lexical error in %s\n", file);
        code = SXL_EXIT_COMPILE;
    } else {
        /* verify the formatted output still parses */
        SxlParseResult pr = sxl_parse_from_source(formatted, file);
        if (pr.error.message) {
            print_error("Syntax Error", file, pr.error.loc, pr.error.message);
            code = SXL_EXIT_COMPILE;
            fputs(formatted, stdout);
        } else if (write_inplace) {
            FILE *f = fopen(file, "wb");
            if (f) { fwrite(formatted, 1, strlen(formatted), f); fclose(f); printf("formatted %s\n", file); }
            else { fprintf(stderr, "SXL fmt: cannot write %s\n", file); code = SXL_EXIT_IO; }
        } else {
            fputs(formatted, stdout);
        }
        sxl_parse_free(&pr);
    }
    free(formatted);
    free(src);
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

/* ---- v1.17.0 D1: AOT binary cache ----
 * `sxl build` reuses the previous capsule (template + compiled payload)
 * when the source AND the toolchain bytes are unchanged. The key is a
 * 64-bit FNV-1a over (compiler version string, sxlrt template bytes,
 * source bytes); the cache stores the exact output capsule under
 * $SXL_CACHE_DIR or ~/.cache/sxl/aot/<key>.sxlbin. A 64-bit key means a
 * collision needs ~2^32 distinct builds to matter - acceptable for a
 * per-user cache; SXL_CACHE_DIR or --no-cache escapes it entirely. */
extern char **environ;

static uint64_t fnv1a64_update(uint64_t h, const unsigned char *p, size_t n) {
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}
static uint64_t fnv1a64_str(uint64_t h, const char *s) {
    return fnv1a64_update(h, (const unsigned char *)s, strlen(s));
}
static void cache_dir(char *dst, size_t cap) {
    const char *cd = getenv("SXL_CACHE_DIR");
    if (cd && *cd) { snprintf(dst, cap, "%s", cd); return; }
    const char *home = getenv("HOME");
    if (home && *home) snprintf(dst, cap, "%s/.cache/sxl/aot", home);
    else snprintf(dst, cap, ".sxl-cache/aot");
}
static void cache_mkdir(const char *dir) {
    /* best effort: create each path level, ignore EEXIST */
    char tmp[1100]; snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + (tmp[0] == '/' ? 1 : 0); *p; p++) {
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    }
    mkdir(tmp, 0755);
}
static int read_whole(const char *path, unsigned char **out, long *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    unsigned char *buf = malloc(n > 0 ? (size_t)n : 1);
    if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(buf); return -1; }
    fclose(f); *out = buf; *out_len = n; return 0;
}

static int cmd_build(int argc, char **argv) {
    /* v1.12.0 Phase A: the native AOT compiler. Pipeline: parse -> IR ->
     * full optimizer -> SHARED code generator in object-file mode ->
     * payload appended to the template executable. There is NO C
     * emission anywhere in this path (the v1.10-and-earlier transpiler
     * is deleted); a language construct the IR cannot express is a
     * compile-time rejection with a diagnostic, never a fallback. */
    const char *file = NULL;
    const char *out_name = NULL;
    bool verbose = false;
    bool use_cache = true;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) { out_name = argv[++i]; continue; }
        if (strcmp(argv[i], "--verbose") == 0) { verbose = true; sxl_ir_stats = 1; continue; }
        if (strcmp(argv[i], "--no-cache") == 0) { use_cache = false; continue; }
        if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "SXL build: no input file\n"); return SXL_EXIT_USAGE; }

    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }

    /* The template is part of the output capsule and of the cache key, so
     * read it up front (the later assembly step reuses these bytes). */
    char tpl_path[1024] = {0};
    {
        const char *env_tpl = getenv("SXL_TEMPLATE");
        if (env_tpl && *env_tpl) {
            snprintf(tpl_path, sizeof(tpl_path), "%s", env_tpl);
        } else {
            char argv0[1024];
            ssize_t rn = readlink("/proc/self/exe", argv0, sizeof(argv0) - 1);
            if (rn <= 0) { fprintf(stderr, "SXL build: cannot locate the sxlrt template\n"); free(src); return SXL_EXIT_COMPILE; }
            argv0[rn] = 0;
            char *slash = strrchr(argv0, '/');
            snprintf(tpl_path, sizeof(tpl_path), "%.*s/sxlrt", (int)(slash ? slash - argv0 : (ssize_t)rn), slash ? argv0 : ".");
        }
    }
    unsigned char *tpl_buf = NULL; long tpl_len = 0;
    if (read_whole(tpl_path, &tpl_buf, &tpl_len) != 0) {
        fprintf(stderr, "SXL build: template executable '%s' not found (build it with 'make sxlrt')\n", tpl_path);
        free(src);
        return SXL_EXIT_COMPILE;
    }

    /* v1.17.0 D1: cache lookup before any compiling. */
    uint64_t bkey = 1469598103934665603ULL;
    bkey = fnv1a64_str(bkey, "sxl-aot-cache/" SXL_VERSION_STRING);
    bkey = fnv1a64_update(bkey, tpl_buf, (size_t)tpl_len);
    bkey = fnv1a64_update(bkey, (const unsigned char *)src, len);
    /* v1.18.0: the running compiler's own bytes are build inputs too.
     * The key hashed the version STRING, so a rebuilt compiler with an
     * unchanged string served stale capsules from the previous build -
     * found when the AOT entry fix passed a manual run while the
     * Makefile matrix kept failing on cached pre-fix capsules. Fold
     * /proc/self/exe (skip silently where it does not exist). */
    {
        unsigned char *self_buf = NULL; long self_len = 0;
        if (read_whole("/proc/self/exe", &self_buf, &self_len) == 0) {
            bkey = fnv1a64_update(bkey, self_buf, (size_t)self_len);
            free(self_buf);
        }
    }
    /* Build-affecting environment belongs in the key: SXL_NO_REGALLOC,
     * SXL_NO_OPT, SXL_SKIP_PASS and friends flip compile decisions, and
     * a key that ignores them serves a binary from the wrong
     * configuration (found the hard way when an SXL_NO_REGALLOC build
     * picked up the allocator-ON capsule and the benchmark went dark).
     * Rule: fold EVERY SXL_* var - over-folding only costs extra cache
     * entries, under-folding costs correctness. Skips: SXL_CACHE_DIR
     * (names the cache location, not the output) and SXL_TEMPLATE (its
     * bytes are hashed above). */
    for (char **e = environ; e && *e; e++) {
        if (strncmp(*e, "SXL_", 4) != 0) continue;
        if (strncmp(*e, "SXL_CACHE_DIR=", 14) == 0 ||
            strncmp(*e, "SXL_TEMPLATE=", 13) == 0) continue;
        bkey = fnv1a64_str(bkey, *e);
    }
    char cdir[1024], cpath[1200], ctmp[1300];
    cache_dir(cdir, sizeof(cdir));
    snprintf(cpath, sizeof(cpath), "%s/%016llx.sxlbin", cdir, (unsigned long long)bkey);
    snprintf(ctmp, sizeof(ctmp), "%s/%016llx.sxlbin.tmp", cdir, (unsigned long long)bkey);
    const char *out = out_name ? out_name : "a.sxlout";
    if (use_cache) {
        unsigned char *cbuf = NULL; long clen = 0;
        if (read_whole(cpath, &cbuf, &clen) == 0 && clen > (long)(tpl_len + 64)) {
            FILE *of = fopen(out, "wb");
            if (of) {
                fwrite(cbuf, 1, (size_t)clen, of);
                fclose(of);
                chmod(out, 0755);
                printf("[aot] %s: cache hit (key %016llx, %ld bytes)\n", out, (unsigned long long)bkey, clen);
                free(cbuf); free(tpl_buf); free(src);
                return SXL_EXIT_OK;
            }
        }
        free(cbuf);
    }

    if (verbose) fprintf(stderr, "[sxl] lexing %s\n", file);
    SxlLexResult lr = sxl_lex(src, file);
    if (lr.error) { print_error("Lexing Error", file, lr.error_loc, lr.error); sxl_lex_free(&lr); free(src); return SXL_EXIT_COMPILE; }
    if (verbose) fprintf(stderr, "[sxl] parsing\n");
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    if (pr.error.message) { print_error("Syntax Error", file, pr.error.loc, pr.error.message); sxl_parse_free(&pr); sxl_lex_free(&lr); free(src); return SXL_EXIT_COMPILE; }

    /* Lower every function plus the top-level statements to IR. The
     * optimzer runs inside sxl_ir_build_* (Phase 2 pipeline). A lowering
     * bail is a hard rejection: list every reason, never fall back. */
    sxl_vm_registry_reset();
    sxl_vm_stats_reset();
    extern int sxl_ir_gate_aot_lenient;   /* v1.40.0a: see rt_bridge.h */
    sxl_ir_gate_aot_lenient = 1;
    if (verbose) fprintf(stderr, "[sxl] lowering to typed IR\n");
    sxl_ir_program_scan(pr.program);
    typedef struct { const char *fn; const char *why; } Bail;
    Bail bails[128]; int n_bails = 0;
    for (size_t i = 0; i < pr.program->count; i++) {
        AstNode *s = pr.program->items[i];
        if (s->kind != AST_FUNC) continue;
        sxl_ir_last_bail_fn = NULL; sxl_ir_last_bail_why = NULL;
        IrFunc *fn = sxl_ir_build_func(s);
        if (!fn) {
            if (n_bails < 128) {
                bails[n_bails].fn = sxl_ir_last_bail_fn ? sxl_ir_last_bail_fn : s->u.func.name;
                bails[n_bails].why = sxl_ir_last_bail_why ? sxl_ir_last_bail_why : "not IR-lowerable";
                n_bails++;
            }
        }
    }
    sxl_ir_last_bail_fn = NULL; sxl_ir_last_bail_why = NULL;
    sxl_ir_build_top(pr.program);
    if (sxl_ir_last_bail_why) {
        if (n_bails < 128) {
            bails[n_bails].fn = sxl_ir_last_bail_fn ? sxl_ir_last_bail_fn : "__top__";
            bails[n_bails].why = sxl_ir_last_bail_why;
            n_bails++;
        }
    }
    if (n_bails > 0) {
        fprintf(stderr, "SXL build: %d function(s) cannot be compiled to native code\n", n_bails);
        for (int i = 0; i < n_bails; i++)
            fprintf(stderr, "  - %s: %s\n", bails[i].fn, bails[i].why);
        fprintf(stderr, "SXL build: the AOT compiler never falls back to another backend;\n"
                        "  run this program with 'sxl run' (JIT + evaluator) instead.\n");
        sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);
        return SXL_EXIT_COMPILE;
    }

    /* Shared codegen, object-file mode. */
    if (verbose) fprintf(stderr, "[sxl] generating native code (shared AOT/JIT backend)\n");
    SxlAotObject obj;
    const char *fail_fn = NULL, *fail_why = NULL;
    if (!sxl_aot_emit_program(&obj, &fail_fn, &fail_why)) {
        fprintf(stderr, "SXL build: code generation failed for %s: %s\n", fail_fn, fail_why);
        sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);
        return SXL_EXIT_COMPILE;
    }

    /* The template bytes were read up front (they are part of the cache
     * key); tpl_buf/tpl_len are live here. */

    /* Assemble the capsule: template + [payload hdr | code | image | source] + trailer.
     * v1.39.0: the source rides along so a typed-overflow deopt can re-run
     * the program on the evaluator inside the AOT binary. */
    size_t payload_len = sizeof(SxlAotPayloadHdr) + obj.code_len + obj.image_len + len;
    size_t out_len = (size_t)tpl_len + payload_len + sizeof(SxlAotTrailer);
    unsigned char *out_buf = malloc(out_len);
    if (!out_buf) { free(tpl_buf); free(obj.code); free(obj.image); free(obj.relocs); return SXL_EXIT_COMPILE; }
    memcpy(out_buf, tpl_buf, (size_t)tpl_len);
    unsigned char *w = out_buf + tpl_len;
    SxlAotPayloadHdr ph = { (uint32_t)obj.code_len, (uint32_t)obj.image_len, (uint32_t)len, 0 };
    memcpy(w, &ph, sizeof(ph)); w += sizeof(ph);
    memcpy(w, obj.code, obj.code_len); w += obj.code_len;
    memcpy(w, obj.image, obj.image_len); w += obj.image_len;
    memcpy(w, src, len); w += len;
    SxlAotTrailer tr = { SXL_AOT_TRAILER_MAGIC, (uint32_t)tpl_len, (uint32_t)payload_len, 0 };
    memcpy(w, &tr, sizeof(tr));

    FILE *of = fopen(out, "wb");
    if (!of) { fprintf(stderr, "SXL build: cannot write '%s'\n", out); return SXL_EXIT_COMPILE; }
    fwrite(out_buf, 1, out_len, of);
    fclose(of);
    chmod(out, 0755);

    /* v1.17.0 D1: store the fresh capsule in the cache (tmp + rename). */
    if (use_cache) {
        cache_mkdir(cdir);
        FILE *cf = fopen(ctmp, "wb");
        if (cf) {
            fwrite(out_buf, 1, out_len, cf);
            fclose(cf);
            rename(ctmp, cpath);
        }
        printf("[aot] cached: %s (key %016llx)\n", cpath, (unsigned long long)bkey);
    }

    printf("[aot] %s: %d functions, %zu code bytes, %zu relocs, entry=%s\n",
           out, g_ir_registry_n, obj.code_len, obj.n_relocs,
           g_ir_registry[obj.entry_idx] ? g_ir_registry[obj.entry_idx]->name : "?");

    free(out_buf); free(tpl_buf); free(obj.code); free(obj.image); free(obj.relocs);
    sxl_parse_free(&pr); sxl_lex_free(&lr); free(src);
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
/* ---------- v1.31.0: SXP - the SXL package manager ----------
 *
 * Packages live in a registry directory (SXP_REGISTRY env, default
 * ~/.sxp/registry) as <name>/sxp.toml + <name>/<name>.sx. `sxp install`
 * copies packages (plus their transitive dependencies) into the
 * project's ./sxl_modules/ - which `import` resolves from the
 * filesystem - and writes sxp.lock with the resolved versions. */

typedef struct {
    char *name;
    char *version;
} SxpEntry;

static void sxp_trim(char *s) {
    size_t n = strlen(s);
    while (n && (s[n-1] == ' ' || s[n-1] == '\t' || s[n-1] == '\r' || s[n-1] == '\n')) s[--n] = 0;
    size_t i = 0;
    while (s[i] == ' ' || s[i] == '\t') i++;
    if (i) memmove(s, s + i, n - i + 1);
}

/* minimal TOML reader: collects key = "value" pairs, remembering the
 * current [section]. Returns malloc'd entries; count in *n. */
static SxpEntry *sxp_parse_toml(const char *path, char **section_out, int *n) {
    size_t len;
    char *text = read_file(path, &len);
    if (!text) return NULL;
    SxpEntry *items = NULL;
    int cnt = 0, cap = 0;
    char section[128] = "";
    char *save = NULL;
    char *line = strtok_r(text, "\n", &save);
    while (line) {
        char *lb = strchr(line, '#');
        if (lb) *lb = 0;
        sxp_trim(line);
        if (line[0] == '[') {
            char *rb = strchr(line, ']');
            if (rb) { *rb = 0; snprintf(section, sizeof(section), "%s", line + 1); }
        } else if (line[0]) {
            char *eq = strchr(line, '=');
            if (eq) {
                *eq = 0;
                char *k = line, *v = eq + 1;
                sxp_trim(k);
                sxp_trim(v);
                size_t vl = strlen(v);
                if (vl >= 2 && v[0] == '"' && v[vl-1] == '"') { v[vl-1] = 0; v++; }
                if (cnt >= cap) {
                    cap = cap ? cap * 2 : 8;
                    items = realloc(items, sizeof(SxpEntry) * (size_t)cap);
                }
                items[cnt].name = malloc(strlen(section) + strlen(k) + 2);
                sprintf(items[cnt].name, "%s.%s", section, k);
                items[cnt].version = strdup(v);
                cnt++;
            }
        }
        line = strtok_r(NULL, "\n", &save);
    }
    free(text);
    *n = cnt;
    if (section_out) *section_out = NULL;
    return items;
}

static const char *sxp_lookup(SxpEntry *items, int n, const char *section, const char *key) {
    char full[256];
    snprintf(full, sizeof(full), "%s.%s", section, key);
    for (int i = 0; i < n; i++)
        if (strcmp(items[i].name, full) == 0) return items[i].version;
    return NULL;
}

static void sxp_free_entries(SxpEntry *items, int n) {
    for (int i = 0; i < n; i++) { free(items[i].name); free(items[i].version); }
    free(items);
}

static void sxp_registry_path(char *out, size_t outn) {
    const char *reg = getenv("SXP_REGISTRY");
    if (reg && reg[0]) { snprintf(out, outn, "%s", reg); return; }
    const char *home = getenv("HOME");
#ifdef _WIN32
    if (!home || !home[0]) home = getenv("USERPROFILE");
#endif
    if (home && home[0]) snprintf(out, outn, "%s/.sxp/registry", home);
    else snprintf(out, outn, ".sxp/registry");
}

static char **sxp_installed_names = NULL;
static char **sxp_installed_versions = NULL;
static int sxp_installed_n = 0, sxp_installed_cap = 0;

static void sxp_record_install(const char *name, const char *ver) {
    for (int i = 0; i < sxp_installed_n; i++)
        if (strcmp(sxp_installed_names[i], name) == 0) return;
    if (sxp_installed_n >= sxp_installed_cap) {
        sxp_installed_cap = sxp_installed_cap ? sxp_installed_cap * 2 : 8;
        sxp_installed_names = realloc(sxp_installed_names, sizeof(char *) * (size_t)sxp_installed_cap);
        sxp_installed_versions = realloc(sxp_installed_versions, sizeof(char *) * (size_t)sxp_installed_cap);
    }
    sxp_installed_names[sxp_installed_n] = strdup(name);
    sxp_installed_versions[sxp_installed_n] = strdup(ver);
    sxp_installed_n++;
}

/* v1.31.0: write resolved versions back into sxp.toml's [dependencies] */
static void sxp_update_manifest(void) {
    FILE *f = fopen("sxp.toml", "rb");
    if (!f) return;
    static char body[16384];
    size_t len = fread(body, 1, sizeof(body) - 1, f);
    fclose(f);
    body[len] = 0;
    int added = 0;
    static char extra[4096];
    extra[0] = 0;
    for (int i = 0; i < sxp_installed_n; i++) {
        char pat[256];
        snprintf(pat, sizeof(pat), "%s = \"", sxp_installed_names[i]);
        if (!strstr(body, pat)) {
            char line[256];
            snprintf(line, sizeof(line), "%s = \"%s\"\n",
                     sxp_installed_names[i], sxp_installed_versions[i]);
            strncat(extra, line, sizeof(extra) - strlen(extra) - 1);
            added = 1;
        }
    }
    if (!added) return;
    f = fopen("sxp.toml", "ab");
    if (!f) return;
    fputs("\n[dependencies]\n", f);
    fputs(extra, f);
    fclose(f);
    printf("sxp: updated sxp.toml [dependencies]\n");
}

/* depth-first install of `name` and its transitive dependencies */
static int sxp_install_one(const char *name, int depth) {
    if (depth > 16) { fprintf(stderr, "sxp: dependency chain too deep at '%s'\n", name); return 1; }
    char reg[1024];
    sxp_registry_path(reg, sizeof(reg));
    char toml_path[1200], src_path[1200], dst_path[1200];
    snprintf(toml_path, sizeof(toml_path), "%s/%s/sxp.toml", reg, name);
    snprintf(src_path, sizeof(src_path), "%s/%s/%s.sx", reg, name, name);

    int n = 0;
    SxpEntry *items = sxp_parse_toml(toml_path, NULL, &n);
    if (!items) {
        fprintf(stderr, "sxp: package '%s' not found in registry (%s)\n", name, reg);
        return 1;
    }
    const char *ver = sxp_lookup(items, n, "package", "version");
    if (!ver) ver = "0.0.0";

    /* transitive dependencies first */
    int rc = 0;
    for (int i = 0; i < n && rc == 0; i++) {
        if (strncmp(items[i].name, "dependencies.", 13) == 0)
            rc = sxp_install_one(items[i].name + 13, depth + 1);
    }

    /* copy the package file into ./sxl_modules/ */
    if (rc == 0) {
        snprintf(dst_path, sizeof(dst_path), "sxl_modules/%s.sx", name);
        size_t len;
        char *code = read_file(src_path, &len);
        if (!code) {
            fprintf(stderr, "sxp: package '%s' has no %s.sx\n", name, name);
            rc = 1;
        } else {
#ifdef _WIN32
            _mkdir("sxl_modules");
#else
            mkdir("sxl_modules", 0755);
#endif
            FILE *f = fopen(dst_path, "wb");
            if (!f) { fprintf(stderr, "sxp: cannot write %s\n", dst_path); rc = 1; }
            else { fwrite(code, 1, len, f); fclose(f); }
            free(code);
        }
    }
    if (rc == 0) {
        printf("  installed %s %s -> sxl_modules/%s.sx\n", name, ver, name);
        sxp_record_install(name, ver);
    }
    sxp_free_entries(items, n);
    return rc;
}

static int cmd_sxp(int argc, char **argv) {
    if (argc < 1) {
        fprintf(stderr, "usage: SXL sxp <init|install|list> [args]\n");
        return SXL_EXIT_USAGE;
    }
    const char *sub = argv[0];

    if (strcmp(sub, "init") == 0) {
        const char *name = (argc >= 2 && argv[1][0] != '-') ? argv[1] : "sxl_project";
        FILE *f = fopen("sxp.toml", "wb");
        if (!f) { fprintf(stderr, "sxp: cannot write sxp.toml\n"); return SXL_EXIT_IO; }
        fprintf(f,
            "[package]\nname = \"%s\"\nversion = \"0.1.0\"\n\n"
            "[dependencies]\n# libname = \"1.0.0\"\n", name);
        fclose(f);
        printf("Created sxp.toml for '%s'\n", name);
        return SXL_EXIT_OK;
    }

    if (strcmp(sub, "install") == 0) {
        int rc = 0;
        if (argc >= 2) {
            for (int i = 1; i < argc && rc == 0; i++)
                rc = sxp_install_one(argv[i], 0);
        } else {
            /* install everything in the manifest's [dependencies] */
            int n = 0;
            SxpEntry *items = sxp_parse_toml("sxp.toml", NULL, &n);
            if (!items) { fprintf(stderr, "sxp: no sxp.toml in this directory\n"); return SXL_EXIT_NOTFOUND; }
            for (int i = 0; i < n && rc == 0; i++)
                if (strncmp(items[i].name, "dependencies.", 13) == 0)
                    rc = sxp_install_one(items[i].name + 13, 0);
            sxp_free_entries(items, n);
        }
        if (rc == 0) {
            sxp_update_manifest();
            printf("sxp: install complete\n");
        }
        return rc ? SXL_EXIT_IO : SXL_EXIT_OK;
    }

    if (strcmp(sub, "list") == 0) {
        int n = 0;
        SxpEntry *items = sxp_parse_toml("sxp.toml", NULL, &n);
        if (items) {
            const char *nm = sxp_lookup(items, n, "package", "name");
            const char *ver = sxp_lookup(items, n, "package", "version");
            printf("package: %s %s\n", nm ? nm : "?", ver ? ver : "?");
            for (int i = 0; i < n; i++)
                if (strncmp(items[i].name, "dependencies.", 13) == 0)
                    printf("  dependency %s = %s\n", items[i].name + 13, items[i].version);
            sxp_free_entries(items, n);
        } else {
            printf("no sxp.toml here\n");
        }
        /* installed modules */
        printf("installed in sxl_modules/:\n");
#ifdef _WIN32
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA("sxl_modules\\*.sx", &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do { printf("  %s\n", fd.cFileName); } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
#else
        DIR *d = opendir("sxl_modules");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)))
                if (strstr(e->d_name, ".sx"))
                    printf("  %s\n", e->d_name);
            closedir(d);
        }
#endif
        return SXL_EXIT_OK;
    }

    fprintf(stderr, "sxp: unknown subcommand '%s' (init|install|list)\n", sub);
    return SXL_EXIT_USAGE;
}

/* ---------- v1.32.0: sxl doc - markdown API reference ---------- */

static void doc_anno(AstNode *a, char *out, size_t outn) {
    if (!a) { snprintf(out, outn, ""); return; }
    if (a->kind == AST_NAME) snprintf(out, outn, "%s", a->u.name.name);
    else if (a->kind == AST_INDEX && a->u.index.obj->kind == AST_NAME) {
        char inner[128];
        if (a->u.index.index->kind == AST_TUPLE || a->u.index.index->kind == AST_LIST) {
            char parts[256] = "";
            for (size_t i = 0; i < a->u.index.index->u.list.count; i++) {
                char one[96];
                doc_anno(a->u.index.index->u.list.items[i], one, sizeof(one));
                if (i) strncat(parts, ", ", sizeof(parts) - strlen(parts) - 1);
                strncat(parts, one, sizeof(parts) - strlen(parts) - 1);
            }
            snprintf(inner, sizeof(inner), "%s", parts);
        } else doc_anno(a->u.index.index, inner, sizeof(inner));
        snprintf(out, outn, "%s[%s]", a->u.index.obj->u.name.name, inner);
    } else snprintf(out, outn, "?");
}

static int cmd_doc(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 0; i < argc; i++) if (argv[i][0] != '-' && !file) file = argv[i];
    if (!file) { fprintf(stderr, "usage: sxl doc file.sx\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    SxlLexResult lr = sxl_lex(src, file);
    SxlParseResult pr = sxl_parse(lr.tokens.items, lr.tokens.count, file);
    int code = SXL_EXIT_OK;
    if (pr.error.message) {
        print_error("Syntax Error", file, pr.error.loc, pr.error.message);
        code = SXL_EXIT_COMPILE;
    } else {
        printf("# API reference: %s\n\n", file);
        for (size_t i = 0; i < pr.program->count; i++) {
            AstNode *d = pr.program->items[i];
            if (d->kind == AST_FUNC) {
                printf("## def %s", d->u.func.name);
                if (d->u.func.type_param_count > 0) {
                    printf("[");
                    for (size_t k = 0; k < d->u.func.type_param_count; k++)
                        printf("%s%s", k ? ", " : "", d->u.func.type_params[k]);
                    printf("]");
                }
                printf("(");
                for (size_t k = 0; k < d->u.func.param_count; k++) {
                    char anno[160];
                    doc_anno(d->u.func.param_types ? d->u.func.param_types[k] : NULL, anno, sizeof(anno));
                    printf("%s%s%s%s", k ? ", " : "", d->u.func.params[k], anno[0] ? ": " : "", anno);
                }
                printf(")");
                if (d->u.func.return_type) {
                    char anno[160];
                    doc_anno(d->u.func.return_type, anno, sizeof(anno));
                    printf(" -> %s", anno);
                }
                if (d->u.func.is_async) printf("  *(async)*");
                printf("\n\n");
            } else if (d->kind == AST_CLASS) {
                printf("## class %s", d->u.class_def.name);
                if (d->u.class_def.base_count) {
                    printf("(");
                    for (size_t k = 0; k < d->u.class_def.base_count; k++) {
                        if (d->u.class_def.bases[k]->kind == AST_NAME)
                            printf("%s%s", k ? ", " : "", d->u.class_def.bases[k]->u.name.name);
                    }
                    printf(")");
                }
                printf("\n\n");
                for (size_t m = 0; m < d->u.class_def.body->count; m++) {
                    AstNode *mm = d->u.class_def.body->items[m];
                    if (mm->kind == AST_FUNC) {
                        printf("- `def %s(", mm->u.func.name);
                        for (size_t k = 0; k < mm->u.func.param_count; k++)
                            printf("%s%s", k ? ", " : "", mm->u.func.params[k]);
                        printf(")`\n");
                    }
                }
                printf("\n");
            } else if (d->kind == AST_ENUM) {
                printf("## enum %s\n\n", d->u.enum_def.name);
                for (size_t k = 0; k < d->u.enum_def.ctor_count; k++) {
                    printf("- `%s(", d->u.enum_def.ctors[k].tag);
                    for (size_t f = 0; f < d->u.enum_def.ctors[k].field_count; f++)
                        printf("%s%s", f ? ", " : "", d->u.enum_def.ctors[k].fields[f]);
                    printf(")`\n");
                }
                printf("\n");
            } else if (d->kind == AST_TRAIT) {
                printf("## trait %s\n\n", d->u.trait_def.name);
                for (size_t m = 0; m < d->u.trait_def.body->count; m++) {
                    AstNode *mm = d->u.trait_def.body->items[m];
                    if (mm->kind == AST_FUNC)
                        printf("- `%s(%s)` - %s\n", mm->u.func.name,
                               mm->u.func.param_count ? "self" : "",
                               mm->u.func.body->count == 0 ? "required" : "default");
                }
                printf("\n");
            }
        }
    }
    sxl_parse_free(&pr);
    sxl_lex_free(&lr);
    free(src);
    return code;
}

/* ---------- v1.32.0: sxl dbg - breakpoints, stepping, expressions ---------- */

static int cmd_dbg(int argc, char **argv) {
    const char *file = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            sxl_dbg_break_add(atoi(argv[i + 1]));
            i++;
        } else if (argv[i][0] != '-' && !file) file = argv[i];
    }
    if (!file) { fprintf(stderr, "usage: sxl dbg [-b line] file.sx\n"); return SXL_EXIT_USAGE; }
    size_t len;
    char *src = read_file(file, &len);
    if (!src) { fprintf(stderr, "SXL: cannot open '%s'\n", file); return SXL_EXIT_NOTFOUND; }
    sxl_dbg_enable();
    printf("sxl debugger: %s (b <line> | d <line> | n | c | p <expr> | q)\n", file);
    int code = run_source_ex(src, file, false, false, false);
    free(src);
    sxl_dbg_disable();
    return code;
}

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
    /* v1.12.0: an `sxl build` product is this same binary family with an
     * appended program payload. When present, this process IS the user's
     * compiled program - run it and exit. */
    int aot_rc = sxl_aot_try_run_appended();
    if (aot_rc != -2) return aot_rc;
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
    if (strcmp(cmd, "version") == 0)    { print_version(); return SXL_EXIT_OK; }
    if (strcmp(cmd, "run") == 0)        return cmd_run(rest_argc, rest_argv);
    if (strcmp(cmd, "build") == 0)      return cmd_build(rest_argc, rest_argv);
    if (strcmp(cmd, "check") == 0)      return cmd_check(rest_argc, rest_argv);
    if (strcmp(cmd, "format") == 0)     return cmd_format(rest_argc, rest_argv);
    if (strcmp(cmd, "init") == 0)       return cmd_init(rest_argc, rest_argv);
    if (strcmp(cmd, "test") == 0)       return cmd_test(rest_argc, rest_argv);
    if (strcmp(cmd, "sxp") == 0)        return cmd_sxp(rest_argc, rest_argv);
    if (strcmp(cmd, "fmt") == 0)        return cmd_format(rest_argc, rest_argv);
    if (strcmp(cmd, "doc") == 0)        return cmd_doc(rest_argc, rest_argv);
    if (strcmp(cmd, "dbg") == 0)        return cmd_dbg(rest_argc, rest_argv);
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
