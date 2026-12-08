/*
 * SXL installer implementation. See install.h.
 *
 * All messages are in English by design (same as the rest of the CLI).
 */
#include "common.h"
#include "install.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <ctype.h>

#ifdef _WIN32
#  include <windows.h>
#  include <direct.h>
#  define popen  _popen
#  define pclose _pclose
#  define PATH_SEP ';'
#  define BIN_NAME "sxl.exe"
#else
#  include <unistd.h>
#  include <sys/types.h>
#  include <signal.h>
#  define PATH_SEP ':'
#  define BIN_NAME "sxl"
#endif

#define IBUF 2048

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
}

static int is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

/* mkdir -p for a single directory (creates missing parents). */
static int ensure_dir(const char *path) {
    char tmp[IBUF];
    size_t n = strlen(path);
    if (n == 0 || n >= sizeof(tmp)) return 0;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (size_t i = 1; i < n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            char save = tmp[i];
            tmp[i] = '\0';
#ifdef _WIN32
            if (tmp[1] == ':' && tmp[2] == '\0') { tmp[i] = save; continue; } /* "C:" */
            _mkdir(tmp);
#else
            mkdir(tmp, 0755);
#endif
            tmp[i] = save;
        }
    }
#ifdef _WIN32
    _mkdir(tmp);
#else
    mkdir(tmp, 0755);
#endif
    return is_dir(path);
}

/* Full path of the binary that is running right now. */
static int self_path(char *out, size_t outsz) {
#ifdef _WIN32
    DWORD n = GetModuleFileNameA(NULL, out, (DWORD)outsz);
    return n > 0 && n < outsz;
#else
    ssize_t n = readlink("/proc/self/exe", out, outsz - 1);
    if (n > 0) { out[n] = '\0'; return 1; }
    return 0;
#endif
}

static void lower_copy(char *dst, size_t dstsz, const char *src) {
    size_t i = 0;
    for (; src[i] && i + 1 < dstsz; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = '\0';
}

/* Is `dir` already a component of the PATH string `pathenv`? */
static int path_has_dir(const char *pathenv, const char *dir) {
    if (!pathenv) return 0;
    char ldir[IBUF], lpath[IBUF * 2];
    lower_copy(ldir, sizeof(ldir), dir);
    lower_copy(lpath, sizeof(lpath), pathenv);
    size_t dl = strlen(ldir);
    const char *p = lpath;
    while (p && *p) {
        const char *sep = strchr(p, PATH_SEP);
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        while (len > 0 && (p[len - 1] == '/' || p[len - 1] == '\\')) len--;
        const char *rawdir = ldir;
        size_t rl = dl;
        while (rl > 0 && (rawdir[rl - 1] == '/' || rawdir[rl - 1] == '\\')) rl--;
        if (len == rl && strncmp(p, rawdir, len) == 0) return 1;
        if (!sep) break;
        p = sep + 1;
    }
    return 0;
}

/* Look for BIN_NAME in every PATH component. First hit wins. */
static int find_on_path(char *out, size_t outsz) {
    const char *pathenv = getenv("PATH");
    if (!pathenv) return 0;
    const char *p = pathenv;
    while (p && *p) {
        const char *sep = strchr(p, PATH_SEP);
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        if (len > 0 && len < outsz) {
            char dir[IBUF], cand[IBUF + 64];
            memcpy(dir, p, len);
            dir[len] = '\0';
            snprintf(cand, sizeof(cand), "%s%c%s", dir,
#ifdef _WIN32
                '\\',
#else
                '/',
#endif
                BIN_NAME);
            if (is_file(cand)) {
                snprintf(out, outsz, "%s", cand);
                return 1;
            }
        }
        if (!sep) break;
        p = sep + 1;
    }
    return 0;
}

/* Run `path --version` and parse "SXL x.y.z" out of the output. */
static int probe_version(const char *exe, int *maj, int *min, int *pat) {
    char cmd[IBUF + 32], buf[8192];
    size_t got = 0;
    snprintf(cmd, sizeof(cmd), "\"%s\" --version", exe);
    FILE *pp = popen(cmd, "r");
    if (!pp) return 0;
    while (got + 1 < sizeof(buf)) {
        size_t n = fread(buf + got, 1, sizeof(buf) - 1 - got, pp);
        if (n == 0) break;
        got += n;
    }
    buf[got] = '\0';
    pclose(pp);
    const char *mark = strstr(buf, "SXL ");
    if (!mark) return 0;
    return sscanf(mark, "SXL %d.%d.%d", maj, min, pat) == 3;
}

static int ver_cmp(int a[3], int b[3]) {
    for (int i = 0; i < 3; i++) {
        if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* PATH integration                                                    */
/* ------------------------------------------------------------------ */

#ifndef _WIN32
/* Append `export PATH=...` to ~/.bashrc and ~/.profile (idempotent). */
static void linux_update_rc(const char *dir) {
    const char *home = getenv("HOME");
    if (!home) {
        printf("  ! HOME is not set: could not update shell startup files.\n");
        printf("    Add '%s' to your PATH manually.\n", dir);
        return;
    }
    static const char *marker = "# Added by the SXL installer";
    static const char *files[] = { ".bashrc", ".profile" };
    char line[IBUF * 2];
    for (unsigned i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char rcpath[IBUF];
        snprintf(rcpath, sizeof(rcpath), "%s/%s", home, files[i]);
        int present = 0;
        FILE *rf = fopen(rcpath, "r");
        if (rf) {
            char ln[IBUF];
            while (fgets(ln, sizeof(ln), rf))
                if (strstr(ln, marker)) { present = 1; break; }
            fclose(rf);
        }
        if (present) continue;
        FILE *af = fopen(rcpath, "a");
        if (!af) continue;
        snprintf(line, sizeof(line),
            "\n%s (https://github.com/mahdixser/SXL)\n"
            "case \":$PATH:\" in *\":%s:\"*) ;; *) export PATH=\"%s:$PATH\" ;; esac\n",
            marker, dir, dir);
        fputs(line, af);
        fclose(af);
        printf("  + Added '%s' to PATH in ~/%s\n", dir, files[i]);
    }
}
#else
/* --- Windows: user PATH in HKCU\Environment + WM_SETTINGCHANGE --- */

typedef LONG (WINAPI *RegOpenKeyExA_t)(HKEY, LPCSTR, DWORD, REGSAM, PHKEY);
typedef LONG (WINAPI *RegQueryValueExA_t)(HKEY, LPCSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD);
typedef LONG (WINAPI *RegSetValueExA_t)(HKEY, LPCSTR, DWORD, DWORD, const BYTE *, DWORD);
typedef LONG (WINAPI *RegCloseKey_t)(HKEY);
typedef LRESULT (WINAPI *SendMessageTimeoutA_t)(HWND, UINT, WPARAM, LPARAM, UINT, UINT, PDWORD_PTR);

static int win_load_reg(RegOpenKeyExA_t *op, RegQueryValueExA_t *qv,
                        RegSetValueExA_t *sv, RegCloseKey_t *ck) {
    HMODULE adv = LoadLibraryA("advapi32.dll");
    if (!adv) return 0;
    *op = (RegOpenKeyExA_t)(void *)GetProcAddress(adv, "RegOpenKeyExA");
    *qv = (RegQueryValueExA_t)(void *)GetProcAddress(adv, "RegQueryValueExA");
    *sv = (RegSetValueExA_t)(void *)GetProcAddress(adv, "RegSetValueExA");
    *ck = (RegCloseKey_t)(void *)GetProcAddress(adv, "RegCloseKey");
    return *op && *qv && *sv && *ck;
}

static void win_broadcast_env(void) {
    HMODULE usr = LoadLibraryA("user32.dll");
    if (!usr) return;
    SendMessageTimeoutA_t smt =
        (SendMessageTimeoutA_t)(void *)GetProcAddress(usr, "SendMessageTimeoutA");
    if (!smt) return;
    DWORD_PTR res = 0;
    smt(HWND_BROADCAST, WM_SETTINGCHANGE, 0, (LPARAM)"Environment",
        SMTO_ABORTIFHUNG, 10000, &res);
}

/* Append `dir` to the user PATH (HKCU\Environment). Returns 1 if written. */
static int win_add_path(const char *dir) {
    RegOpenKeyExA_t op; RegQueryValueExA_t qv; RegSetValueExA_t sv; RegCloseKey_t ck;
    if (!win_load_reg(&op, &qv, &sv, &ck)) return 0;
    HKEY key = NULL;
    char oldval[16384] = "", newval[16400];
    DWORD type = 0, size = sizeof(oldval) - 1;
    if (op(HKEY_CURRENT_USER, "Environment", 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return 0;
    LONG qr = qv(key, "Path", NULL, &type, (LPBYTE)oldval, &size);
    oldval[size < sizeof(oldval) - 1 ? size : sizeof(oldval) - 1] = '\0';
    if (qr != ERROR_SUCCESS) oldval[0] = '\0';
    int already = path_has_dir(oldval, dir);
    if (!already) {
        if (oldval[0]) snprintf(newval, sizeof(newval), "%s;%s", oldval, dir);
        else           snprintf(newval, sizeof(newval), "%s", dir);
        sv(key, "Path", 0, REG_EXPAND_SZ, (const BYTE *)newval,
           (DWORD)(strlen(newval) + 1));
    }
    ck(key);
    if (!already) win_broadcast_env();
    return !already;
}

/* Remove `dir` from the user PATH. Returns 1 if rewritten. */
static int win_remove_path(const char *dir) {
    RegOpenKeyExA_t op; RegQueryValueExA_t qv; RegSetValueExA_t sv; RegCloseKey_t ck;
    if (!win_load_reg(&op, &qv, &sv, &ck)) return 0;
    HKEY key = NULL;
    char oldval[16384] = "", newval[16384] = "";
    DWORD type = 0, size = sizeof(oldval) - 1;
    if (op(HKEY_CURRENT_USER, "Environment", 0, KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS)
        return 0;
    if (qv(key, "Path", NULL, &type, (LPBYTE)oldval, &size) != ERROR_SUCCESS) {
        ck(key);
        return 0;
    }
    oldval[size < sizeof(oldval) - 1 ? size : sizeof(oldval) - 1] = '\0';
    ck(key);
    char ldir[IBUF];
    lower_copy(ldir, sizeof(ldir), dir);
    size_t dl = strlen(ldir);
    const char *p = oldval;
    int first = 1, changed = 0;
    while (p && *p) {
        const char *sep = strchr(p, ';');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        char comp[IBUF];
        memcpy(comp, p, len); comp[len] = '\0';
        char lcomp[IBUF];
        lower_copy(lcomp, sizeof(lcomp), comp);
        if (!(strlen(lcomp) == dl && strncmp(lcomp, ldir, dl) == 0)) {
            if (!first) strncat(newval, ";", sizeof(newval) - strlen(newval) - 1);
            strncat(newval, comp, sizeof(newval) - strlen(newval) - 1);
            first = 0;
        } else {
            changed = 1;
        }
        if (!sep) break;
        p = sep + 1;
    }
    if (!changed) return 0;
    HKEY wkey = NULL;
    if (op(HKEY_CURRENT_USER, "Environment", 0, KEY_SET_VALUE, &wkey) != ERROR_SUCCESS)
        return 0;
    sv(wkey, "Path", 0, REG_EXPAND_SZ, (const BYTE *)newval,
       (DWORD)(strlen(newval) + 1));
    ck(wkey);
    win_broadcast_env();
    return 1;
}
#endif

/* ------------------------------------------------------------------ */
/* Install target + existing-installation detection                    */
/* ------------------------------------------------------------------ */

/* Where this build installs itself by default. */
static int default_target_dir(char *out, size_t outsz) {
#ifdef _WIN32
    const char *base = getenv("LOCALAPPDATA");
    if (!base) base = getenv("APPDATA");
    if (base) {
        snprintf(out, outsz, "%s\\Programs\\SXL", base);
        return ensure_dir(out);
    }
    /* Last resort: next to the running binary. */
    return self_path(out, outsz) && 1;
#else
    if (access("/usr/local/bin", W_OK) == 0 && is_dir("/usr/local/bin")) {
        snprintf(out, outsz, "/usr/local/bin");
        return 1;
    }
    const char *home = getenv("HOME");
    if (home) {
        snprintf(out, outsz, "%s/.local/bin", home);
        if (!is_dir(out)) ensure_dir(out);
        return is_dir(out);
    }
    return 0;
#endif
}

static int exe_exists_in(const char *dir, char *out, size_t outsz) {
    char cand[IBUF + 64];
#ifdef _WIN32
    snprintf(cand, sizeof(cand), "%s\\%s", dir, BIN_NAME);
#else
    snprintf(cand, sizeof(cand), "%s/%s", dir, BIN_NAME);
#endif
    if (is_file(cand)) { snprintf(out, outsz, "%s", cand); return 1; }
    return 0;
}

/* Find an existing installation: target dir first, then PATH. */
static int find_existing(const char *targetdir, char *out, size_t outsz) {
    if (targetdir && exe_exists_in(targetdir, out, outsz)) return 1;
    return find_on_path(out, outsz);
}

/* Copy the running binary over `dst`. */
static int copy_self(const char *dst) {
    char src[IBUF];
    if (!self_path(src, sizeof(src))) {
        fprintf(stderr, "install: cannot locate the running sxl binary\n");
        return 0;
    }
    if (strcmp(src, dst) == 0) return 2; /* already this exact file */
    FILE *in = fopen(src, "rb");
    if (!in) return 0;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return 0; }
    char chunk[65536];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), in)) > 0) {
        if (fwrite(chunk, 1, n, out) != n) { fclose(in); fclose(out); return 0; }
    }
    fclose(in);
    fclose(out);
#ifndef _WIN32
    chmod(dst, 0755);
#endif
    return 1;
}

static void do_install(const char *targetdir) {
    char dst[IBUF + 64], msg[IBUF + 64];
#ifdef _WIN32
    snprintf(dst, sizeof(dst), "%s\\%s", targetdir, BIN_NAME);
#else
    snprintf(dst, sizeof(dst), "%s/%s", targetdir, BIN_NAME);
#endif
    int rc = copy_self(dst);
    if (rc == 0) {
        fprintf(stderr, "install: FAILED to write %s\n", dst);
        return;
    }
    if (rc == 2) {
        snprintf(msg, sizeof(msg), "SXL %s is already installed at this exact location", SXL_VERSION_STRING);
    } else {
        snprintf(msg, sizeof(msg), "Installed SXL %s to %s", SXL_VERSION_STRING, dst);
    }
    printf("  + %s\n", msg);

#ifndef _WIN32
    if (!path_has_dir(getenv("PATH"), targetdir)) linux_update_rc(targetdir);
    else printf("  = '%s' is already on the PATH\n", targetdir);
    printf("\nDone. Open a new terminal, then run: sxl --version\n");
#else
    if (!path_has_dir(getenv("PATH"), targetdir)) {
        if (win_add_path(targetdir))
            printf("  + Added '%s' to your user PATH\n", targetdir);
        else
            printf("  ! Could not update the PATH automatically. Add this folder\n"
                   "    to your PATH manually: %s\n", targetdir);
    } else {
        printf("  = '%s' is already on the PATH\n", targetdir);
    }
    printf("\nDone. Open a NEW terminal window, then run: sxl --version\n");
#endif
}

/* ------------------------------------------------------------------ */
/* sxl install                                                         */
/* ------------------------------------------------------------------ */

int sxl_cmd_install(int argc, char **argv) {
    int opt_status = 0, opt_replace = 0, opt_keep = 0;
    const char *opt_dir = NULL;
    char targetdir[IBUF];
    char self[IBUF];
    int have_self = self_path(self, sizeof(self));

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--status") == 0)       opt_status = 1;
        else if (strcmp(argv[i], "--replace") == 0 ||
                 strcmp(argv[i], "--update") == 0)  opt_replace = 1;
        else if (strcmp(argv[i], "--keep") == 0)    opt_keep = 1;
        else if (strcmp(argv[i], "--yes") == 0)     opt_replace = 1; /* non-interactive default */
        else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) opt_dir = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf(
                "USAGE: sxl install [options]\n\n"
                "Install the sxl command onto this system's PATH.\n\n"
                "  --status          Show what is installed; change nothing\n"
                "  --replace         Replace an existing installation (non-interactive)\n"
                "  --update          Alias for --replace\n"
                "  --keep            Keep any existing installation (non-interactive)\n"
                "  --yes             Accept the recommended action without prompting\n"
                "  --dir <path>      Install into a specific directory instead\n");
            return SXL_EXIT_OK;
        }
        else {
            fprintf(stderr, "install: unknown option '%s' (try: sxl install --help)\n", argv[i]);
            return SXL_EXIT_USAGE;
        }
    }

    printf("SXL %s installer (%s)\n", SXL_VERSION_STRING,
#ifdef _WIN32
        "Windows"
#else
        "Linux"
#endif
    );

    if (opt_dir) {
        snprintf(targetdir, sizeof(targetdir), "%s", opt_dir);
        if (!is_dir(targetdir) && !ensure_dir(targetdir)) {
            fprintf(stderr, "install: cannot create directory %s\n", targetdir);
            return SXL_EXIT_USAGE;
        }
    } else if (!default_target_dir(targetdir, sizeof(targetdir))) {
        fprintf(stderr,
            "install: no writable install target found.\n"
            "  Use --dir <path> to pick a directory that is on your PATH.\n");
        return SXL_EXIT_USAGE;
    }
    printf("Install target: %s\n", targetdir);

    char existing[IBUF + 64] = "";
    int have_existing = find_existing(targetdir, existing, sizeof(existing));
    /* The located file may be the running binary itself. */
    if (have_existing && have_self && strcmp(existing, self) == 0)
        have_existing = 0;

    int emaj = 0, emin = 0, epat = 0;
    int have_ver = have_existing ? probe_version(existing, &emaj, &emin, &epat) : 0;
    /* Compare current build vs existing: >0 means this build is newer. */
    int cur[3] = { SXL_VERSION_MAJOR, SXL_VERSION_MINOR, SXL_VERSION_PATCH };
    int cmp = 0;
    if (have_ver) {
        int ex[3] = { emaj, emin, epat };
        cmp = ver_cmp(cur, ex);
    }

    if (opt_status) {
        if (!have_existing) {
            printf("Status: SXL is not installed on this system (no '%s' found on the PATH).\n", BIN_NAME);
            printf("Run 'sxl install' to install it.\n");
        } else if (!have_ver) {
            printf("Status: found '%s' on the PATH, but it is not an SXL binary (version unknown).\n", existing);
        } else {
            printf("Status: installed SXL %d.%d.%d at %s\n", emaj, emin, epat, existing);
            printf("This build: SXL %s (%s)\n", SXL_VERSION_STRING,
                cmp == 0 ? "same version" :
                cmp < 0 ? "this build is OLDER - the installed version is newer" :
                          "this build is NEWER - update available");
        }
        return SXL_EXIT_OK;
    }

    if (!have_existing) {
        printf("No existing SXL installation found. Installing fresh.\n");
        do_install(targetdir);
        return SXL_EXIT_OK;
    }

    /* Something already exists - decide what to do. */
    int action_replace = 0;
    if (opt_replace)       action_replace = 1;
    else if (opt_keep)     action_replace = 0;
    else {
        /* Interactive menu (English). */
        if (!have_ver) {
            printf("Found an existing '%s' at %s (version unknown).\n", BIN_NAME, existing);
            printf("  [1] Replace it with SXL %s\n", SXL_VERSION_STRING);
            printf("  [2] Keep the existing installation and exit\n");
        } else if (cmp == 0) {
            printf("SXL %d.%d.%d is already installed at %s\n", emaj, emin, epat, existing);
            printf("  [1] Reinstall / replace it with this build (SXL %s)\n", SXL_VERSION_STRING);
            printf("  [2] Keep the existing installation and exit\n");
        } else if (cmp < 0) {
            printf("SXL %d.%d.%d is already installed at %s\n", emaj, emin, epat, existing);
            printf("This build is SXL %s.\n", SXL_VERSION_STRING);
            printf("  [1] Keep the existing (newer) SXL %d.%d.%d and exit\n", emaj, emin, epat);
            printf("  [2] Replace it anyway with SXL %s (downgrade)\n", SXL_VERSION_STRING);
        } else {
            printf("An older SXL %d.%d.%d was found at %s\n", emaj, emin, epat, existing);
            printf("  [1] Update it to SXL %s (recommended)\n", SXL_VERSION_STRING);
            printf("  [2] Keep the existing SXL %d.%d.%d and exit\n", emaj, emin, epat);
        }
        printf("Choice [1-2]: ");
        fflush(stdout);
        char line[64];
        int choice = 0;
        for (;;) {
            if (!fgets(line, sizeof(line), stdin)) {
                printf("\nNo input - keeping the existing installation. No changes made.\n");
                return SXL_EXIT_OK;
            }
            if (sscanf(line, "%d", &choice) == 1 && choice >= 1 && choice <= 2) break;
            printf("Please enter 1 or 2: ");
            fflush(stdout);
        }
        if (cmp < 0) action_replace = (choice == 2);
        else         action_replace = (choice == 1);
    }

    if (!action_replace) {
        printf("Keeping the existing installation. No changes made.\n");
        return SXL_EXIT_OK;
    }
    printf("Replacing %s with SXL %s...\n", existing, SXL_VERSION_STRING);
    do_install(targetdir);
    return SXL_EXIT_OK;
}

/* ------------------------------------------------------------------ */
/* sxl uninstall                                                       */
/* ------------------------------------------------------------------ */

int sxl_cmd_uninstall(int argc, char **argv) {
    int opt_yes = 0;
    const char *opt_dir = NULL;
    char targetdir[IBUF];
    char self[IBUF];
    int have_self = self_path(self, sizeof(self));

    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--yes") == 0) opt_yes = 1;
        else if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) opt_dir = argv[++i];
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("USAGE: sxl uninstall [--yes] [--dir <path>]\n"
                   "Removes the installed sxl binary (and its PATH entry on Windows).\n");
            return SXL_EXIT_OK;
        }
        else {
            fprintf(stderr, "uninstall: unknown option '%s'\n", argv[i]);
            return SXL_EXIT_USAGE;
        }
    }

    if (opt_dir) snprintf(targetdir, sizeof(targetdir), "%s", opt_dir);
    else if (!default_target_dir(targetdir, sizeof(targetdir))) targetdir[0] = '\0';

    char found[IBUF + 64] = "";
    int have = 0;
    if (targetdir[0] && exe_exists_in(targetdir, found, sizeof(found))) have = 1;
    if (!have && find_on_path(found, sizeof(found))) have = 1;
    /* Refuse to delete the binary we are running from. */
    if (have && have_self && strcmp(found, self) == 0) {
        printf("The running binary at %s IS the installed one.\n", found);
        printf("Delete it manually after use, or run this from a different copy.\n");
        return SXL_EXIT_OK;
    }

    if (!have) {
        printf("No installed SXL binary found. Nothing to uninstall.\n");
        return SXL_EXIT_OK;
    }

    if (!opt_yes) {
        printf("This will remove %s.\nProceed? [y/N]: ", found);
        fflush(stdout);
        char line[64];
        if (!fgets(line, sizeof(line), stdin)) { printf("\nAborted. No changes made.\n"); return SXL_EXIT_OK; }
        char c = (char)toupper((unsigned char)line[0]);
        if (c != 'Y') { printf("Aborted. No changes made.\n"); return SXL_EXIT_OK; }
    }

#ifdef _WIN32
    char dirpart[IBUF];
    const char *slash = strrchr(found, '\\');
    if (slash && (size_t)(slash - found) < sizeof(dirpart)) {
        memcpy(dirpart, found, (size_t)(slash - found));
        dirpart[slash - found] = '\0';
        if (win_remove_path(dirpart))
            printf("  - Removed '%s' from your user PATH\n", dirpart);
    }
#else
    (void)0;
#endif

    if (remove(found) != 0) {
        fprintf(stderr, "uninstall: FAILED to remove %s\n", found);
        return SXL_EXIT_USAGE;
    }
    printf("  - Removed %s\n", found);
    printf("SXL uninstalled. Restart your terminal so the PATH refreshes.\n");
    return SXL_EXIT_OK;
}
