// Host half of the ARM64 checks (aarch64-linux-gnu or x86_64-linux-gnu): prints the game half's VMX results (to diff
// x86_64 against aarch64), runs the stack-probe function, and ping-pongs Win32 fibers (port/sdk/kernel/fibers_linux.c)
// checking that each side's locals, floating-point registers and rounding mode survive the switches.
#define _GNU_SOURCE
#include <fenv.h>
#include <stdio.h>
#include <string.h>
// PORT_MS_ABI: port/sdk/runtime/port_abi.h, which the runtime's flags -include

PORT_MS_ABI unsigned int vmx_run(unsigned int *out);
PORT_MS_ABI unsigned int big_frame(unsigned int seed);
void *PORT_MS_ABI ConvertThreadToFiber(void *parameter);
void *PORT_MS_ABI CreateFiber(unsigned long stack_size, void (PORT_MS_ABI *start)(void *), void *parameter);
void PORT_MS_ABI SwitchToFiber(void *fiber);
void *PORT_MS_ABI GetCurrentFiber(void);

static void *g_main_fiber, *g_worker;
static volatile double g_worker_sum;
static volatile int g_worker_round_ok = 1;

static PORT_MS_ABI void worker(void *parameter)
{
    if (parameter != (void *)0x1234 || *(void **)GetCurrentFiber() != (void *)0x1234)
        g_worker_round_ok = 0;
    fesetround(FE_TOWARDZERO);
    double a = 1.0, b = 0.5, c = 0.25, d = 3.0;
    for (int i = 0; i < 1000; i++) {
        a += 1.0 / 3.0; b *= 1.0000001; c += a * 1e-9; d -= 1e-7;
        if (fegetround() != FE_TOWARDZERO)
            g_worker_round_ok = 0;
        SwitchToFiber(g_main_fiber);
    }
    g_worker_sum = a + b + c + d;
    for (;;)
        SwitchToFiber(g_main_fiber);
}

int main(void)
{
    static unsigned int out[8192];
    unsigned int n = vmx_run(out);
    for (unsigned int i = 0; i < n; i++)
        printf("%08x%c", out[i], (i % 8) == 7 ? '\n' : ' ');
    printf("\nbig_frame %u\n", big_frame(7));

    fesetround(FE_UPWARD);
    g_main_fiber = ConvertThreadToFiber(0);
    g_worker = CreateFiber(64 * 1024, worker, (void *)0x1234);
    double x = 2.0, y = 0.125, z = 7.0, w = 1e10;
    long long k1 = 11, k2 = 13, k3 = 17;
    int round_ok = 1;
    for (int i = 0; i < 1000; i++) {
        SwitchToFiber(g_worker);
        x *= 1.000001; y += x * 1e-6; z -= 1e-6; w /= 1.0000001;
        k1 = k1 * 3 + 1; k2 ^= k1; k3 += k2 >> 3;
        if (fegetround() != FE_UPWARD)
            round_ok = 0;
    }
    SwitchToFiber(g_worker); // the worker's final sum
    printf("fibers main %.17g %lld worker %.17g rounding main %d worker %d\n", x + y + z + w, k1 + k2 + k3,
           (double)g_worker_sum, round_ok, (int)g_worker_round_ok);
    return 0;
}
