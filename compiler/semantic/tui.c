/* SXL TUI core.  v1.41.0 - see tui.h for the design notes. */
#include "tui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <unistd.h>   /* write(); llvm-mingw provides it on Windows too */
#ifdef _WIN32
#include <windows.h>
/* live console state (VT processing, Windows 10+) */
static HANDLE g_hin = NULL, g_hout = NULL;
static DWORD g_inmode_saved = 0, g_outmode_saved = 0;
static UINT g_cp_saved = 0;
#endif
#ifndef _WIN32
#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <time.h>
#endif

/* ---- cell grid ---------------------------------------------------- */
typedef struct {
    uint32_t cp;
    int16_t fg, bg;   /* -1 = terminal default, 0..255 palette */
    uint8_t attr;     /* 1 bold, 2 dim, 4 underline, 8 reverse */
} Cell;

static Cell *g_back = NULL;   /* what the program drew this frame  */
static Cell *g_front = NULL;  /* what the terminal actually shows  */
static int g_w = 0, g_h = 0;
static bool g_active = false;
static bool g_headless = true;

/* headless: pending keys form a FIFO */
typedef struct KeyQ { int code; struct KeyQ *next; } KeyQ;
static KeyQ *g_qhead = NULL, *g_qtail = NULL;

static char *g_screen = NULL;      /* screen_text() dump buffer  */
static char *g_out = NULL;         /* frame flush buffer         */
static size_t g_out_cap = 0, g_out_len = 0;

#ifndef _WIN32
static struct termios g_saved;
static bool g_raw = false;
#endif

/* ---- small helpers ------------------------------------------------- */
static void grid_free(void) {
    free(g_back); free(g_front);
    g_back = g_front = NULL;
}

static void grid_alloc(int w, int h) {
    size_t n = (size_t)w * (size_t)h;
    g_back = realloc(g_back, n * sizeof(Cell));
    g_front = realloc(g_front, n * sizeof(Cell));
    if (!g_back || !g_front) { grid_free(); g_w = g_h = 0; return; }
    g_w = w; g_h = h;
    Cell blank = { ' ', -1, -1, 0 };
    for (size_t i = 0; i < n; i++) { g_back[i] = blank; g_front[i] = blank; }
    if (!g_headless)                       /* force a full first paint */
        for (size_t i = 0; i < n; i++) g_front[i].fg = -2;
}

static Cell *cell_at(int x, int y) {
    if (x < 0 || y < 0 || x >= g_w || y >= g_h) return NULL;
    return &g_back[(size_t)y * (size_t)g_w + (size_t)x];
}

/* decode one UTF-8 sequence; returns its length */
static int utf8_decode(const unsigned char *s, size_t len, uint32_t *cp) {
    if (!len) return 0;
    if (s[0] < 0x80) { *cp = s[0]; return 1; }
    int n; uint32_t v;
    if ((s[0] & 0xE0) == 0xC0) { n = 2; v = s[0] & 0x1F; }
    else if ((s[0] & 0xF0) == 0xE0) { n = 3; v = s[0] & 0x0F; }
    else if ((s[0] & 0xF8) == 0xF0) { n = 4; v = s[0] & 0x07; }
    else { *cp = s[0]; return 1; }
    if ((int)len < n) { *cp = s[0]; return 1; }
    for (int i = 1; i < n; i++) {
        if ((s[i] & 0xC0) != 0x80) { *cp = s[0]; return 1; }
        v = (v << 6) | (s[i] & 0x3F);
    }
    *cp = v ? v : ' ';
    return n;
}

static size_t utf8_encode(uint32_t cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (cp >> 18));
    out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static void out_add(const char *s, size_t n) {
    if (g_out_cap < g_out_len + n + 1) {
        while (g_out_cap < g_out_len + n + 1)
            g_out_cap = g_out_cap ? g_out_cap * 2 : 8192;
        g_out = realloc(g_out, g_out_cap);
    }
    memcpy(g_out + g_out_len, s, n);
    g_out_len += n;
    g_out[g_out_len] = 0;
}

static void out_str(const char *s) { out_add(s, strlen(s)); }

/* flush the pending escape buffer; g_out_len resets to 0 either way */
static void out_flush(void) {
    if (!g_out_len) return;
#ifdef _WIN32
    DWORD wr = 0;
    WriteFile(g_hout, g_out, (DWORD)g_out_len, &wr, NULL);
#else
    write(1, g_out, g_out_len);
#endif
    g_out_len = 0;
}

/* ---- lifecycle ------------------------------------------------------ */
bool sxl_tui_init(void) {
    if (g_active) return !g_headless;
    g_headless = getenv("SXL_TUI_HEADLESS") != NULL;
#ifndef _WIN32
    if (!g_headless && isatty(1) && isatty(0)) {
        struct winsize ws;
        if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 2 && ws.ws_row > 2) {
            if (tcgetattr(0, &g_saved) == 0) {
                struct termios raw = g_saved;
                cfmakeraw(&raw);
                raw.c_cc[VMIN] = 0;
                raw.c_cc[VTIME] = 0;
                tcsetattr(0, TCSANOW, &raw);
                g_raw = true;
            }
            out_str("\x1b[?1049h\x1b[?25l\x1b[2J");   /* alt screen, no cursor */
            out_flush();
            grid_alloc(ws.ws_col, ws.ws_row);
            g_headless = false;
            g_active = true;
            return true;
        }
    }
#endif
#ifdef _WIN32
    /* live path: Windows 10+ consoles speak VT. Enable the output
     * processing + the VT input (raw), UTF-8 output code page, then the
     * SAME escape sequences as the Unix path drive the console. Any
     * failure unwinds into the headless driver below. */
    if (!g_headless) {
        g_hin = GetStdHandle(STD_INPUT_HANDLE);
        g_hout = GetStdHandle(STD_OUTPUT_HANDLE);
        if (g_hin != INVALID_HANDLE_VALUE && g_hout != INVALID_HANDLE_VALUE &&
            GetConsoleMode(g_hout, &g_outmode_saved) &&
            GetConsoleMode(g_hin, &g_inmode_saved)) {
            DWORD om = g_outmode_saved, im = g_inmode_saved;
            om |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
            /* v1.44.0: raw record input - keys AND mouse come from
             * ReadConsoleInputW, so the classic console gets mouse
             * support too (VT input mode no longer needed) */
            im &= ~(DWORD)(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT |
                           ENABLE_PROCESSED_INPUT);
            im |= ENABLE_EXTENDED_FLAGS | ENABLE_MOUSE_INPUT |
                  ENABLE_WINDOW_INPUT;
            im &= ~(DWORD)ENABLE_QUICK_EDIT_MODE;
            if (SetConsoleMode(g_hout, om) && SetConsoleMode(g_hin, im)) {
                CONSOLE_SCREEN_BUFFER_INFO csbi;
                if (GetConsoleScreenBufferInfo(g_hout, &csbi)) {
                    int w = csbi.srWindow.Right - csbi.srWindow.Left + 1;
                    int h = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
                    if (w > 2 && h > 2) {
                        g_cp_saved = GetConsoleOutputCP();
                        SetConsoleOutputCP(65001);   /* UTF-8 output */
                        g_out_len = 0;
                        out_str("\x1b[?1049h\x1b[?25l\x1b[2J");
                        out_flush();
                        grid_alloc(w, h);
                        g_headless = false;
                        g_active = true;
                        return true;
                    }
                }
                /* undo the half-enabled modes, fall back to headless */
                SetConsoleMode(g_hout, g_outmode_saved);
                SetConsoleMode(g_hin, g_inmode_saved);
            }
        }
    }
#endif
    /* headless: a deterministic 80x24 grid + injectable keys */
    g_headless = true;
    grid_alloc(80, 24);
    g_active = true;
    return false;
}

void sxl_tui_end(void) {
    if (!g_active) return;
    if (!g_headless) {
        g_out_len = 0;
        out_str("\x1b[0m\x1b[?25h\x1b[?1049l");
        out_flush();
#ifndef _WIN32
        if (g_raw) { tcsetattr(0, TCSANOW, &g_saved); g_raw = false; }
#else
        SetConsoleMode(g_hin, g_inmode_saved);
        SetConsoleMode(g_hout, g_outmode_saved);
        SetConsoleOutputCP(g_cp_saved);
#endif
    }
    while (g_qhead) { KeyQ *n = g_qhead->next; free(g_qhead); g_qhead = n; }
    g_qtail = NULL;
    grid_free();
    free(g_screen); g_screen = NULL;
    g_active = false;
}

bool sxl_tui_active(void)   { return g_active; }
bool sxl_tui_headless(void) { return !g_active || g_headless; }
int  sxl_tui_w(void)        { return g_w; }
int  sxl_tui_h(void)        { return g_h; }

/* ---- drawing --------------------------------------------------------- */
void sxl_tui_clear(int fg, int bg) {
    if (!g_active) return;
    Cell blank = { ' ', (int16_t)fg, (int16_t)bg, 0 };
    size_t n = (size_t)g_w * (size_t)g_h;
    for (size_t i = 0; i < n; i++) g_back[i] = blank;
}

void sxl_tui_put(uint32_t cp, int x, int y, int fg, int bg, int attr) {
    if (!g_active) return;
    Cell *c = cell_at(x, y);
    if (!c) return;
    c->cp = cp ? cp : ' ';
    c->fg = (int16_t)fg; c->bg = (int16_t)bg;
    c->attr = (uint8_t)attr;
}

void sxl_tui_fill(int x, int y, int w, int h, uint32_t cp,
                  int fg, int bg, int attr) {
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++)
            sxl_tui_put(cp, x + i, y + j, fg, bg, attr);
}

void sxl_tui_text(int x, int y, const char *utf8, int fg, int bg, int attr) {
    if (!g_active || !utf8) return;
    const unsigned char *s = (const unsigned char *)utf8;
    int cx = x;
    while (*s) {
        uint32_t cp;
        int n = utf8_decode(s, strlen((const char *)s), &cp);
        sxl_tui_put(cp, cx++, y, fg, bg, attr);
        s += n;
    }
}

/* border codepoints: hl, vl, tl, tr, bl, br */
static const uint32_t box_glyphs[4][6] = {
    { 0x2500, 0x2502, 0x250C, 0x2510, 0x2514, 0x2518 },   /* 0 light   */
    { 0x2501, 0x2503, 0x250F, 0x2513, 0x2517, 0x251B },   /* 1 heavy   */
    { 0x2500, 0x2502, 0x256D, 0x256E, 0x256F, 0x2570 },   /* 2 rounded */
    { '-',     '|',   '+',    '+',    '+',    '+'    },    /* 3 ascii   */
};

void sxl_tui_box(int x, int y, int w, int h, int style,
                 const char *title, int fg, int bg, int attr) {
    if (w < 2 || h < 2 || style < 0 || style > 3) return;
    const uint32_t *g = box_glyphs[style];
    sxl_tui_fill(x + 1, y, w - 2, 1, g[0], fg, bg, attr);
    sxl_tui_fill(x + 1, y + h - 1, w - 2, 1, g[0], fg, bg, attr);
    sxl_tui_fill(x, y + 1, 1, h - 2, g[1], fg, bg, attr);
    sxl_tui_fill(x + w - 1, y + 1, 1, h - 2, g[1], fg, bg, attr);
    sxl_tui_put(g[2], x, y, fg, bg, attr);
    sxl_tui_put(g[3], x + w - 1, y, fg, bg, attr);
    sxl_tui_put(g[4], x, y + h - 1, fg, bg, attr);
    sxl_tui_put(g[5], x + w - 1, y + h - 1, fg, bg, attr);
    if (title && *title && w > 4) {
        int tl = (int)strlen(title);
        if (tl > w - 4) tl = w - 4;
        sxl_tui_put(' ', x + 2, y, fg, bg, attr);
        sxl_tui_text(x + 3, y, title, fg, bg, attr);
        sxl_tui_put(' ', x + 3 + tl, y, fg, bg, attr);
    }
}

/* ---- render (diff flush) ---------------------------------------------- */
static void term_size_check(void) {
#ifdef _WIN32
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    if (GetConsoleScreenBufferInfo(g_hout, &csbi)) {
        int w = csbi.srWindow.Right - csbi.srWindow.Left + 1;
        int h = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
        if (w > 2 && h > 2 && (w != g_w || h != g_h))
            grid_alloc(w, h);
    }
#else
    struct winsize ws;
    if (ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 2 && ws.ws_row > 2 &&
        ((int)ws.ws_col != g_w || (int)ws.ws_row != g_h))
        grid_alloc(ws.ws_col, ws.ws_row);
#endif
}

static int sgr_emit(char *buf, size_t cap, int fg, int bg, uint8_t attr) {
    int n = 0;
    if (attr & 1) n += snprintf(buf + n, cap - (size_t)n, "\x1b[1m");
    if (attr & 2) n += snprintf(buf + n, cap - (size_t)n, "\x1b[2m");
    if (attr & 4) n += snprintf(buf + n, cap - (size_t)n, "\x1b[4m");
    if (attr & 8) n += snprintf(buf + n, cap - (size_t)n, "\x1b[7m");
    if (fg >= 0 && fg < 8)       n += snprintf(buf + n, cap - (size_t)n, "\x1b[%dm", 30 + fg);
    else if (fg >= 8 && fg < 16) n += snprintf(buf + n, cap - (size_t)n, "\x1b[%dm", 90 + fg - 8);
    else if (fg >= 16)           n += snprintf(buf + n, cap - (size_t)n, "\x1b[38;5;%dm", fg);
    if (bg >= 0 && bg < 8)       n += snprintf(buf + n, cap - (size_t)n, "\x1b[%dm", 40 + bg);
    else if (bg >= 8 && bg < 16) n += snprintf(buf + n, cap - (size_t)n, "\x1b[%dm", 100 + bg - 8);
    else if (bg >= 16)           n += snprintf(buf + n, cap - (size_t)n, "\x1b[48;5;%dm", bg);
    return n;
}

void sxl_tui_render(void) {
    if (!g_active) return;
    if (!g_headless) {
        term_size_check();
        int cx = -1, cy = -1;
        int fg = -3, bg = -3;
        uint8_t attr = 0;
        /* v1.43.0: a whole unchanged row costs one memcmp instead of a
         * per-cell scan; static UIs skip nearly every row every frame */
        size_t rowb = (size_t)g_w * sizeof(Cell);
        for (int y = 0; y < g_h; y++) {
            Cell *rb = &g_back[(size_t)y * g_w];
            Cell *rf = &g_front[(size_t)y * g_w];
            if (!memcmp(rb, rf, rowb)) continue;
            for (int x = 0; x < g_w; x++) {
                Cell *c = rb + x;
                Cell *f = rf + x;
                if (c->cp == f->cp && c->fg == f->fg &&
                    c->bg == f->bg && c->attr == f->attr) continue;
                if (x != cx + 1 || y != cy) {
                    char mv[32];
                    int n = snprintf(mv, sizeof(mv), "\x1b[%d;%dH", y + 1, x + 1);
                    out_add(mv, (size_t)n);
                }
                if (c->fg != fg || c->bg != bg || c->attr != attr) {
                    char sgr[80];
                    int n = snprintf(sgr, sizeof(sgr), "\x1b[0m");
                    n += sgr_emit(sgr + n, sizeof(sgr) - (size_t)n, c->fg, c->bg, c->attr);
                    out_add(sgr, (size_t)n);
                    fg = c->fg; bg = c->bg; attr = c->attr;
                }
                char u[4];
                size_t n2 = utf8_encode(c->cp ? c->cp : ' ', u);
                out_add(u, n2);
                *f = *c;
                cx = x; cy = y;
            }
        }
        out_flush();
    } else {
        size_t n = (size_t)g_w * (size_t)g_h;
        for (size_t i = 0; i < n; i++) g_front[i] = g_back[i];
    }
}

/* v1.45.0: headless-only size override - the live size always comes
 * from the real tty (term_size_check) and is never overridden */
void sxl_tui_set_size(int w, int h) {
    if (!g_active || !g_headless) return;
    if (w < 4) w = 4;
    if (h < 2) h = 2;
    if (w > 500) w = 500;
    if (h > 200) h = 200;
    grid_alloc(w, h);
}

const char *sxl_tui_screen_text(void) {
    if (!g_active) return "";
    /* a codepoint encodes to up to 4 UTF-8 bytes: size for the worst
     * case (box glyphs are 3 bytes), not 1 byte per cell */
    size_t need = ((size_t)g_w * 4 + 1) * (size_t)g_h + 16;
    g_screen = realloc(g_screen, need);
    char *p = g_screen;
    for (int y = 0; y < g_h; y++) {
        for (int x = 0; x < g_w; x++) {
            Cell *c = &g_back[(size_t)y * g_w + x];
            p += utf8_encode(c->cp ? c->cp : ' ', p);
        }
        *p++ = '\n';
    }
    *p = 0;
    return g_screen;
}

/* ---- keys -------------------------------------------------------------- */
void sxl_tui_inject(const char *keyname) {
    const char *s = keyname ? keyname : "";
    int code = 0;
    if (!*s) return;
    if (!strncmp(s, "ctrl+", 5) && s[5]) {
        int c = (unsigned char)s[5];
        if (c >= 'a' && c <= 'z') code = c - 'a' + 1;
    } else if (strlen(s) == 1) {
        code = (unsigned char)s[0];
    } else if (!strcmp(s, "Enter")) code = SXLK_ENTER;
    else if (!strcmp(s, "Tab")) code = SXLK_TAB;
    else if (!strcmp(s, "Backspace")) code = SXLK_BACKSPACE;
    else if (!strcmp(s, "Escape")) code = SXLK_ESCAPE;
    else if (!strcmp(s, "Up")) code = SXLK_UP;
    else if (!strcmp(s, "Down")) code = SXLK_DOWN;
    else if (!strcmp(s, "Left")) code = SXLK_LEFT;
    else if (!strcmp(s, "Right")) code = SXLK_RIGHT;
    else if (!strcmp(s, "Home")) code = SXLK_HOME;
    else if (!strcmp(s, "End")) code = SXLK_END;
    else if (!strcmp(s, "PageUp")) code = SXLK_PGUP;
    else if (!strcmp(s, "PageDown")) code = SXLK_PGDN;
    else if (!strcmp(s, "Insert")) code = SXLK_INS;
    else if (!strcmp(s, "Delete")) code = SXLK_DEL;
    else if (s[0] == 'F' && s[1] >= '1' && s[1] <= '9' && !s[2]) {
        int f = s[1] - '0';
        if (f >= 1 && f <= 9) code = SXLK_F1 + f - 1;
    } else if (s[0] == 'F' && s[1] == '1' && s[2] >= '0' && s[2] <= '2' && !s[3]) {
        code = SXLK_F10 + (s[2] - '0');
    }
    if (!code) return;
    KeyQ *k = malloc(sizeof(KeyQ));
    k->code = code; k->next = NULL;
    if (g_qtail) g_qtail->next = k; else g_qhead = k;
    g_qtail = k;
}

static const char *special_name(int code) {
    switch (code) {
        case SXLK_ENTER: return "Enter";
        case SXLK_TAB: return "Tab";
        case SXLK_BACKSPACE: return "Backspace";
        case SXLK_ESCAPE: return "Escape";
        case SXLK_UP: return "Up";
        case SXLK_DOWN: return "Down";
        case SXLK_LEFT: return "Left";
        case SXLK_RIGHT: return "Right";
        case SXLK_HOME: return "Home";
        case SXLK_END: return "End";
        case SXLK_PGUP: return "PageUp";
        case SXLK_PGDN: return "PageDown";
        case SXLK_INS: return "Insert";
        case SXLK_DEL: return "Delete";
    }
    static char fn[8];
    if (code >= SXLK_F1 && code <= SXLK_F12) {
        snprintf(fn, sizeof(fn), "F%d", code - SXLK_F1 + 1);
        return fn;
    }
    return NULL;
}

const char *sxl_tui_key_name(int code) {
    static char buf[16];
    if (code <= 0) return "";
    if (code >= SXLK_MOUSE_BASE) return "mouse";
    const char *sp = special_name(code);
    if (sp) return sp;
    uint32_t cp = (uint32_t)code;
    if (cp < 0x80) {
        if (cp >= 1 && cp <= 26 && cp != 9 && cp != 10 && cp != 13) {
            snprintf(buf, sizeof(buf), "ctrl+%c", 'a' + (int)cp - 1);
        } else {
            buf[0] = (char)cp; buf[1] = 0;
        }
        return buf;
    }
    size_t n = utf8_encode(cp, buf);
    buf[n] = 0;
    return buf;
}

uint32_t sxl_tui_key_cp(int code) {
    if (code > 0 && code < SXLK_SPECIAL) return (uint32_t)code;
    if (code == SXLK_ENTER) return '\r';
    if (code == SXLK_TAB) return '\t';
    return 0;
}

int sxl_tui_key_mods(int code) {
    if (code >= 1 && code <= 26 && code != 9 && code != 10 && code != 13)
        return SXLK_MOD_CTRL;
    return 0;
}

/* decode one key from pre-read bytes; consumed = bytes used.
 * Shared with the Windows VT-input path (same escape grammar). */
static int decode_key(const unsigned char *b, size_t len, size_t *consumed) {
    if (!len) return 0;
    *consumed = 1;
    unsigned char c = b[0];
    if (c == 0x1b) {
        if (len == 1) return SXLK_ESCAPE;
        if (b[1] == '[') {
            if (len < 3) return SXLK_ESCAPE;
            /* v1.42.0: SGR mouse ESC [ < b ; x ; y (M = press, m = release) */
            if (b[2] == '<') {
                size_t i = 3;
                int bnum = 0, px = 0, py = 0;
                while (i < len && b[i] >= '0' && b[i] <= '9') {
                    bnum = bnum * 10 + (b[i] - '0'); i++;
                }
                if (i < len && b[i] == ';') i++;
                else { *consumed = len; return 0; }
                while (i < len && b[i] >= '0' && b[i] <= '9') {
                    px = px * 10 + (b[i] - '0'); i++;
                }
                if (i < len && b[i] == ';') i++;
                else { *consumed = len; return 0; }
                while (i < len && b[i] >= '0' && b[i] <= '9') {
                    py = py * 10 + (b[i] - '0'); i++;
                }
                if (i < len && (b[i] == 'M' || b[i] == 'm')) {
                    *consumed = i + 1;
                    int action = (b[i] == 'm') ? 1 : 0;
                    int base = bnum & 63;
                    int btn = base & 3;
                    if (base >= 32 && base < 64) {   /* button-held move */
                        action = 3;                  /* 3 = drag */
                        btn = base - 32;
                    } else if (base == 64 || base == 65) {  /* wheel */
                        action = 2;
                        btn = base - 64;
                    }
                    int x = px > 0 ? px - 1 : 0;   /* 1-based -> cell 0-based */
                    int y = py > 0 ? py - 1 : 0;
                    if (x > 8191) x = 8191;
                    if (y > 8191) y = 8191;
                    return (int)SXLK_MOUSE_BASE | (action << 28) |
                           (btn << 24) | (x << 13) | y;
                }
                *consumed = len;   /* the partial mouse event: swallow */
                return 0;
            }
            if (b[2] >= 'A' && b[2] <= 'D') {
                *consumed = 3;
                static const int ar[] = { SXLK_UP, SXLK_DOWN, SXLK_RIGHT, SXLK_LEFT };
                return ar[b[2] - 'A'];
            }
            if (b[2] == 'H') { *consumed = 3; return SXLK_HOME; }
            if (b[2] == 'F') { *consumed = 3; return SXLK_END; }
            if (b[2] >= '0' && b[2] <= '9') {
                int num = 0;
                size_t i = 2;
                while (i < len && b[i] >= '0' && b[i] <= '9') {
                    num = num * 10 + (b[i] - '0'); i++;
                }
                if (i < len && b[i] == '~') {
                    *consumed = i + 1;
                    switch (num) {
                        case 1: case 7: return SXLK_HOME;
                        case 2: return SXLK_INS;
                        case 3: return SXLK_DEL;
                        case 4: case 8: return SXLK_END;
                        case 5: return SXLK_PGUP;
                        case 6: return SXLK_PGDN;
                        case 15: return SXLK_F5;
                        case 17: return SXLK_F6;
                        case 18: return SXLK_F7;
                        case 19: return SXLK_F8;
                        case 20: return SXLK_F9;
                        case 21: return SXLK_F10;
                        case 23: return SXLK_F11;
                        case 24: return SXLK_F12;
                    }
                    return 0;
                }
                *consumed = len;   /* xterm modifiers etc.: swallow */
                return 0;
            }
            if (b[2] == 'O' && len >= 4 && b[3] >= 'P' && b[3] <= 'S') {
                *consumed = 4;
                return SXLK_F1 + (b[3] - 'P');
            }
            *consumed = len;       /* unknown CSI: swallow */
            return 0;
        }
        if (b[1] == 'O') {
            if (len < 3) return SXLK_ESCAPE;
            *consumed = 3;
            if (b[2] >= 'P' && b[2] <= 'S') return SXLK_F1 + (b[2] - 'P');
            return 0;
        }
        /* ESC + printable = Alt+key */
        if (b[1] >= 32) {
            uint32_t cp;
            int n = utf8_decode(b + 1, len - 1, &cp);
            *consumed = 1 + (size_t)n;
            return (int)cp | (SXLK_MOD_ALT << 21);
        }
        return SXLK_ESCAPE;
    }
    if (c == '\r' || c == '\n') return SXLK_ENTER;
    if (c == '\t') return SXLK_TAB;
    if (c == 0x7f || c == 0x08) return SXLK_BACKSPACE;  /* 0x08: Windows */
    if (c >= 1 && c <= 26) return c;   /* ctrl+a..z */
    uint32_t cp;
    *consumed = (size_t)utf8_decode(b, len, &cp);
    return (int)cp;
}

#ifdef _WIN32
/* v1.44.0: one INPUT_RECORD -> key or mouse code (0 = ignored) */
static int win_translate(const INPUT_RECORD *r) {
    if (r->EventType == MOUSE_EVENT) {
        const MOUSE_EVENT_RECORD *m = &r->Event.MouseEvent;
        int action = 0, btn = 0;
        DWORD st = m->dwButtonState;
        if (m->dwEventFlags & MOUSE_WHEELED) {
            action = 2;
            short delta = (short)(st >> 16);
            btn = delta > 0 ? 0 : 1;   /* up=0, down=1 like SGR 64/65 */
        } else if (m->dwEventFlags & MOUSE_MOVED && st != 0) {
            action = 3;                /* button-held move = drag */
        } else if (st == 0) {
            return 0;                  /* release record: ignore */
        } else {
            /* press: left=0, middle=1, right=2 (SGR convention) */
            if (st & 1) btn = 0;
            else if (st & 4) btn = 1;
            else if (st & 2) btn = 2;
        }
        int x = m->dwMousePosition.X;
        int y = m->dwMousePosition.Y;
        if (x > 8191) x = 8191;
        if (y > 8191) y = 8191;
        return (int)SXLK_MOUSE_BASE | (action << 28) | (btn << 24) |
               (x << 13) | y;
    }
    if (r->EventType != KEY_EVENT) return 0;   /* resize etc: the
                                                  render picks it up */
    const KEY_EVENT_RECORD *k = &r->Event.KeyEvent;
    if (!k->bKeyDown) return 0;
    /* navigation / function keys via the virtual codes */
    switch (k->wVirtualKeyCode) {
    case VK_UP:     return SXLK_UP;
    case VK_DOWN:   return SXLK_DOWN;
    case VK_LEFT:   return SXLK_LEFT;
    case VK_RIGHT:  return SXLK_RIGHT;
    case VK_HOME:   return SXLK_HOME;
    case VK_END:    return SXLK_END;
    case VK_PRIOR:  return SXLK_PGUP;
    case VK_NEXT:   return SXLK_PGDN;
    case VK_INSERT: return SXLK_INS;
    case VK_DELETE: return SXLK_DEL;
    case VK_SHIFT: case VK_CONTROL: case VK_MENU: return 0;
    default:
        if (k->wVirtualKeyCode >= VK_F1 && k->wVirtualKeyCode <= VK_F12)
            return SXLK_F1 + (k->wVirtualKeyCode - VK_F1);
        break;
    }
    WCHAR ch = k->uChar.UnicodeChar;
    if (ch) {
        if (ch == L'\r' || ch == L'\n') return SXLK_ENTER;
        if (ch == L'\t') return SXLK_TAB;
        if (ch == 0x7f || ch == 0x08) return SXLK_BACKSPACE;
        if (ch == 27) return SXLK_ESCAPE;
        if (ch >= 1 && ch <= 26) return (int)ch;   /* ctrl+a..z */
        if (ch < 0x80) return (int)ch;
        return (int)ch;   /* non-ASCII unicode = the codepoint */
    }
    /* alt+letter arrives with a zero char: encode like the Unix path */
    if (k->dwControlKeyState & (LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED)) {
        int vk = k->wVirtualKeyCode;
        if (vk >= 'A' && vk <= 'Z')
            return (vk - 'A' + 'a') | (SXLK_MOD_ALT << 21);
    }
    return 0;
}
#endif

int sxl_tui_poll_key(int ms) {
    if (!g_active) return -1;
    if (g_qhead) {   /* injected keys win on any backend (test driving) */
        KeyQ *k = g_qhead;
        int code = k->code;
        g_qhead = k->next;
        if (!g_qhead) g_qtail = NULL;
        free(k);
        return code;
    }
    if (g_headless) { sxl_tui_sleep_ms(ms); return 0; }
#ifdef _WIN32
    {
        while (true) {
            DWORD wr = WaitForSingleObject(g_hin,
                                           ms < 0 ? INFINITE : (DWORD)ms);
            if (wr != WAIT_OBJECT_0) return 0;
            INPUT_RECORD rec[16];
            DWORD rd = 0;
            if (!ReadConsoleInputW(g_hin, rec, 16, &rd) || rd == 0)
                return -1;
            for (DWORD i = 0; i < rd; i++) {
                int code = win_translate(&rec[i]);
                if (code > 0) return code;
            }
            ms = 0;    /* records without a key: keep polling */
        }
    }
#endif
#ifndef _WIN32
    struct pollfd pf = { 0, POLLIN, 0 };
    unsigned char buf[64];
    while (true) {
        int r = poll(&pf, 1, ms);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) return 0;
        ssize_t n = read(0, buf, sizeof(buf));
        if (n <= 0) return -1;
        size_t used = 0;
        int code = decode_key(buf, (size_t)n, &used);
        if (code > 0) return code;
        ms = 0;    /* swallowed bytes: keep draining without waiting */
        if ((size_t)n >= sizeof(buf)) return 0;
    }
#endif
    return 0;
}

/* ---- misc --------------------------------------------------------------- */
void sxl_tui_sleep_ms(int ms) {
    if (ms <= 0) return;
#ifndef _WIN32
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#else
    Sleep((DWORD)ms);
#endif
}

void sxl_tui_set_title(const char *s) {
    if (g_headless || !g_active) return;
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "\x1b]0;%s\x07", s ? s : "");
    out_add(buf, (size_t)n);
    out_flush();
}

/* v1.42.0: SGR mouse tracking on POSIX (1000 clicks, 1002 drag,
 * 1006 SGR encoding); the classic Windows console gets its own mouse
 * path through ReadConsoleInputW since v1.44.0 */
void sxl_tui_mouse(bool on) {
    if (!g_active || g_headless) return;
#ifdef _WIN32
    (void)on;
#else
    out_str(on ? "\x1b[?1000h\x1b[?1002h\x1b[?1006h"
               : "\x1b[?1000l\x1b[?1002l\x1b[?1006l");
    out_flush();
#endif
}
