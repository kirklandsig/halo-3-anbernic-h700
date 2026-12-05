// biglog: an LD_PRELOAD logger of large allocations (malloc / calloc / realloc / memalign family, anonymous mmap) of at
// least BIGLOG_MIN bytes (default 2 MB), each with its thread, size and call stack (library + offset per frame, via
// dladdr) and address, appended to BIGLOG_FILE (default /userdata/h3/runs/biglog.txt); also frees and munmaps of that size.
// Build (WSL): tools/device/build_biglog.sh (needs frame pointers in the program, the AArch64 default)
// Run: LD_PRELOAD=/userdata/h3/biglog.so ./halo3_probe
#define _GNU_SOURCE
#include <dlfcn.h>
#include <malloc.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static void *(*real_malloc)(size_t);
static void *(*real_calloc)(size_t, size_t);
static void *(*real_realloc)(void *, size_t);
static int (*real_posix_memalign)(void **, size_t, size_t);
static void *(*real_memalign)(size_t, size_t);
static void *(*real_mmap)(void *, size_t, int, int, int, off_t);
static int (*real_munmap)(void *, size_t);
static size_t min_size = 2u << 20;
static int log_fd = -1;
static __thread int busy;
static char bootstrap[65536];
static size_t bootstrap_used;

static void init(void)
{
    if (real_malloc)
        return;
    real_malloc = dlsym(RTLD_NEXT, "malloc");
    real_calloc = dlsym(RTLD_NEXT, "calloc");
    real_realloc = dlsym(RTLD_NEXT, "realloc");
    real_posix_memalign = dlsym(RTLD_NEXT, "posix_memalign");
    real_memalign = dlsym(RTLD_NEXT, "memalign");
    real_mmap = dlsym(RTLD_NEXT, "mmap");
    real_munmap = dlsym(RTLD_NEXT, "munmap");
    const char *m = getenv("BIGLOG_MIN");
    if (m)
        min_size = strtoul(m, 0, 10);
    const char *f = getenv("BIGLOG_FILE");
    log_fd = open(f ? f : "/userdata/h3/runs/biglog.txt", O_WRONLY | O_CREAT | O_APPEND, 0644);
}

// The call stack by frame pointers (AArch64: [fp] = the caller's fp, [fp + 8] = the return address). backtrace()
// unwinds by CFI and crashed in the game's ms_abi functions; this walk only follows frames that stay on this stack.
static int walk(void **frames, int max)
{
    uintptr_t *fp = (uintptr_t *)__builtin_frame_address(0);
    const uintptr_t low = (uintptr_t)fp, high = low + (8u << 20);
    int n = 0;
    while (n < max && (uintptr_t)fp >= low && (uintptr_t)fp < high && !((uintptr_t)fp & 15)) {
        const uintptr_t next = fp[0], ret = fp[1];
        if (!ret)
            break;
        frames[n++] = (void *)ret;
        if (next <= (uintptr_t)fp)
            break;
        fp = (uintptr_t *)next;
    }
    return n;
}

static void record(const char *what, size_t size, const void *address)
{
    if (busy || log_fd < 0)
        return;
    busy = 1;
    void *frames[24];
    const int n = walk(frames, 24);
    char line[4096];
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    int len = snprintf(line, sizeof(line), "%ld.%03ld tid %ld %s %zu KB at %p:", (long)t.tv_sec, t.tv_nsec / 1000000,
                       (long)syscall(SYS_gettid), what, size >> 10, address);
    for (int i = 0; i < n && len < (int)sizeof(line) - 128; i++) {
        Dl_info info;
        if (dladdr(frames[i], &info) && info.dli_fname) {
            const char *name = strrchr(info.dli_fname, '/');
            len += snprintf(line + len, sizeof(line) - len, " %s+%lx", name ? name + 1 : info.dli_fname,
                            (unsigned long)((char *)frames[i] - (char *)info.dli_fbase));
        } else {
            len += snprintf(line + len, sizeof(line) - len, " %p", frames[i]);
        }
    }
    line[len++] = '\n';
    write(log_fd, line, len);
    busy = 0;
}

void *malloc(size_t size)
{
    if (!real_malloc) {
        // dlsym itself may allocate: serve it from a static block
        if (bootstrap_used + size > sizeof(bootstrap))
            return 0;
        void *p = bootstrap + bootstrap_used;
        bootstrap_used += (size + 15) & ~(size_t)15;
        init();
        return p;
    }
    void *result = real_malloc(size);
    if (size >= min_size)
        record("malloc", size, result);
    return result;
}

void *calloc(size_t n, size_t size)
{
    if (!real_calloc) {
        void *p = malloc(n * size);
        if (p)
            memset(p, 0, n * size);
        return p;
    }
    void *result = real_calloc(n, size);
    if (n * size >= min_size)
        record("calloc", n * size, result);
    return result;
}

void *realloc(void *p, size_t size)
{
    init();
    void *result = real_realloc(p, size);
    if (size >= min_size)
        record("realloc", size, result);
    return result;
}

int posix_memalign(void **out, size_t alignment, size_t size)
{
    init();
    const int result = real_posix_memalign(out, alignment, size);
    if (size >= min_size)
        record("posix_memalign", size, result == 0 ? *out : 0);
    return result;
}

void *memalign(size_t alignment, size_t size)
{
    init();
    void *result = real_memalign(alignment, size);
    if (size >= min_size)
        record("memalign", size, result);
    return result;
}

void *mmap(void *addr, size_t size, int prot, int flags, int fd, off_t offset)
{
    init();
    void *result = real_mmap(addr, size, prot, flags, fd, offset);
    if ((flags & MAP_ANONYMOUS) && size >= min_size)
        record("mmap", size, result);
    return result;
}

int munmap(void *addr, size_t size)
{
    init();
    if (size >= min_size)
        record("munmap", size, addr);
    return real_munmap(addr, size);
}

void free(void *p)
{
    if ((char *)p >= bootstrap && (char *)p < bootstrap + sizeof(bootstrap))
        return;
    static void (*real_free)(void *);
    if (!real_free)
        real_free = dlsym(RTLD_NEXT, "free");
    if (p && real_malloc && malloc_usable_size(p) >= min_size)
        record("free", malloc_usable_size(p), p);
    real_free(p);
}
