#ifndef SXL_WIN_COMPAT_H
#define SXL_WIN_COMPAT_H

#ifdef _WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <direct.h>

#define MAP_FAILED NULL

#define mkdir(p, m) _mkdir(p)

static inline ssize_t sxl_win_readlink(const char *path, char *buf, size_t size) {
    if (path && strcmp(path, "/proc/self/exe") == 0) {
        DWORD n = GetModuleFileNameA(NULL, buf, (DWORD)size);
        return (n > 0 && n < (DWORD)size) ? (ssize_t)n : -1;
    }
    return -1;
}
#define readlink(path, buf, size) ((ssize_t)sxl_win_readlink((path), (buf), (size)))

#define PROT_NONE    0x0
#define PROT_READ    0x1
#define PROT_WRITE   0x2
#define PROT_EXEC    0x4
#define MAP_PRIVATE  0
#define MAP_ANONYMOUS 0

#define _SC_PAGESIZE          1
#define _SC_NPROCESSORS_ONLN  2

static inline long sxl_win_sysconf(int name) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    if (name == _SC_PAGESIZE) return (long)si.dwPageSize;
    if (name == _SC_NPROCESSORS_ONLN) return (long)(si.dwNumberOfProcessors ? si.dwNumberOfProcessors : 1);
    return 1;
}
#define sysconf(name) sxl_win_sysconf(name)

static inline void *sxl_win_mmap(void *addr, size_t len, int prot,
                                 int flags, int fd, long off) {
    (void)flags; (void)fd; (void)off; (void)addr;
    DWORD p = (prot & PROT_EXEC) ? (PAGE_EXECUTE_READ | (prot & PROT_WRITE ? PAGE_EXECUTE_READWRITE : 0))
                                 : PAGE_READWRITE;
    if (p == 0) p = PAGE_READWRITE;
    return VirtualAlloc(NULL, len, MEM_COMMIT | MEM_RESERVE, p);
}
#define mmap(a, l, p, f, fd, o) sxl_win_mmap((a), (l), (p), (f), (fd), (o))

static inline int sxl_win_mprotect(void *addr, size_t len, int prot) {
    DWORD old;
    DWORD want = (prot & PROT_EXEC) ? ((prot & PROT_WRITE) ? PAGE_EXECUTE_READWRITE
                                        : PAGE_EXECUTE_READ)
                                    : PAGE_READONLY;
    if (prot & PROT_WRITE) want = (prot & PROT_EXEC) ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE;
    return VirtualProtect(addr, len, want, &old) ? 0 : -1;
}
#define mprotect(a, l, p) sxl_win_mprotect((a), (l), (p))

static inline int sxl_win_munmap(void *addr, size_t len) {
    (void)len;
    return VirtualFree(addr, 0, MEM_RELEASE) ? 0 : -1;
}
#define munmap(a, l) sxl_win_munmap((a), (l))

#endif
#endif
