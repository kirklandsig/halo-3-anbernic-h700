// A sampling CPU profiler for the handheld (no perf there): LD_PRELOAD it into halo3_probe. After CPUPROF_START seconds
// (default 60) it samples the process's CPU time every CPUPROF_US microseconds (default 1000, ITIMER_PROF: the thread
// that used the time takes the signal) for CPUPROF_SECONDS (default 20), each sample the thread, its pc, lr and the
// frame-pointer chain (as biglog.c: the game is built with frame pointers), then writes CPUPROF_FILE (default
// /userdata/h3/runs/cpuprof.txt): the executable's mapping, then "tid pc lr return-addresses..." per sample in hex.
//   LD_PRELOAD=/userdata/h3/cpuprof.so CPUPROF_START=120 ./halo3_probe ...
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

enum { k_frames = 24, k_samples = 40000 };
struct sample {
    uint32_t tid, count;
    uint64_t pc[k_frames + 2]; // pc, lr, then return addresses
};
static struct sample g_samples[k_samples];
static volatile uint32_t g_next;
static volatile int g_on;

static void on_prof(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)info;
    if (!g_on)
        return;
    const uint32_t i = __atomic_fetch_add(&g_next, 1u, __ATOMIC_RELAXED);
    if (i >= k_samples)
        return;
    const ucontext_t *uc = (const ucontext_t *)context;
    struct sample *s = &g_samples[i];
    s->tid = (uint32_t)syscall(SYS_gettid);
    s->pc[0] = uc->uc_mcontext.pc;
    s->pc[1] = uc->uc_mcontext.regs[30];
    uint32_t n = 2;
    // the frame chain, only while it stays within 8 MB above the interrupted stack pointer and grows
    const uintptr_t low = (uintptr_t)uc->uc_mcontext.sp, high = low + (8u << 20);
    uintptr_t fp = (uintptr_t)uc->uc_mcontext.regs[29];
    while (n < k_frames + 2 && fp >= low && fp < high && (fp & 15u) == 0) {
        const uintptr_t next = ((const uintptr_t *)fp)[0], ret = ((const uintptr_t *)fp)[1];
        if (ret == 0)
            break;
        s->pc[n++] = ret;
        if (next <= fp)
            break;
        fp = next;
    }
    s->count = n;
}

static double env_number(const char *name, double fallback)
{
    const char *v = getenv(name);
    return v != 0 ? atof(v) : fallback;
}

static void *controller(void *unused)
{
    (void)unused;
    const double start = env_number("CPUPROF_START", 60.0), seconds = env_number("CPUPROF_SECONDS", 20.0);
    const long us = (long)env_number("CPUPROF_US", 1000.0);
    usleep((useconds_t)(start * 1e6));
    struct itimerval timer = { { 0, us }, { 0, us } };
    g_on = 1;
    setitimer(ITIMER_PROF, &timer, 0);
    usleep((useconds_t)(seconds * 1e6));
    struct itimerval off = { { 0, 0 }, { 0, 0 } };
    setitimer(ITIMER_PROF, &off, 0);
    g_on = 0;
    usleep(100000); // (a handler still running)
    const char *path = getenv("CPUPROF_FILE");
    FILE *f = fopen(path != 0 ? path : "/userdata/h3/runs/cpuprof.txt", "w");
    if (f == 0)
        return 0;
    // the executable's mappings (its base for symbolizing)
    FILE *maps = fopen("/proc/self/maps", "r");
    char line[512];
    while (maps != 0 && fgets(line, sizeof(line), maps) != 0)
        if (strstr(line, "halo3_probe") != 0)
            fprintf(f, "map %s", line);
    if (maps != 0)
        fclose(maps);
    const uint32_t count = g_next < k_samples ? g_next : k_samples;
    fprintf(f, "samples %u over %.1f s at %ld us\n", count, seconds, us);
    for (uint32_t i = 0; i < count; i++) {
        fprintf(f, "%u", g_samples[i].tid);
        for (uint32_t k = 0; k < g_samples[i].count; k++)
            fprintf(f, " %llx", (unsigned long long)g_samples[i].pc[k]);
        fprintf(f, "\n");
    }
    fclose(f);
    return 0;
}

__attribute__((constructor)) static void cpuprof_start(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = on_prof;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGPROF, &action, 0);
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&thread, &attr, controller, 0);
    pthread_attr_destroy(&attr);
}
