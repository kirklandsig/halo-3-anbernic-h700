// Game-side half of the ARM64 checks: compiled exactly like a game unit (aarch64- or x86_64-pc-windows-msvc-elf) and
// called from the host half (abi_host.c). Writes the VMX helpers' results for edge-case inputs, and runs a function
// whose frame needs the stack probe (__chkstk).
#include <vectorintrinsics.h>

static unsigned int f2u(float f) { unsigned int u; __builtin_memcpy(&u, &f, 4); return u; }
static float u2f(unsigned int u) { float f; __builtin_memcpy(&f, &u, 4); return f; }

static const unsigned int k_values[] = {
    0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x7f800000u, 0xff800000u, // 0, -0, 1, -1, inf, -inf
    0x7fc00000u, 0xffc00001u, 0x7f800001u, 0xff812345u,                         // quiet and signalling NaNs
    0x00000001u, 0x80000001u, 0x4f000000u, 0xcf000000u, 0x4f000001u, 0xcf000001u, // denormals, +-2^31 and past
    0x3fc00000u, 0xbfc00000u, 0x461c4000u, 0x7f7fffffu,                         // 1.5, -1.5, 10000, FLT_MAX
};
enum { k_count = sizeof(k_values) / sizeof(k_values[0]) };

static __vector4 v4(unsigned int a, unsigned int b, unsigned int c, unsigned int d)
{
    __vector4 v;
    unsigned int w[4] = { a, b, c, d };
    __builtin_memcpy(&v, w, 16);
    return v;
}

static unsigned int *put(unsigned int *out, __vector4 v)
{
    __builtin_memcpy(out, &v, 16);
    return out + 4;
}

extern "C" unsigned int vmx_run(unsigned int *out)
{
    unsigned int *start = out;
    // max / min of every pair, four pairs per vector
    for (int i = 0; i < k_count; i++) {
        for (int j = 0; j < k_count; j += 4) {
            __vector4 a = v4(k_values[i], k_values[i], k_values[i], k_values[i]);
            __vector4 b = v4(k_values[j], k_values[(j + 1) % k_count], k_values[(j + 2) % k_count], k_values[(j + 3) % k_count]);
            out = put(out, __vmaxfp(a, b));
            out = put(out, __vminfp(a, b));
        }
    }
    // convert to signed fixed point, saturating, at three scales
    for (int i = 0; i < k_count; i += 4) {
        __vector4 a = v4(k_values[i], k_values[(i + 1) % k_count], k_values[(i + 2) % k_count], k_values[(i + 3) % k_count]);
        out = put(out, __vctsxs(a, 0));
        out = put(out, __vctsxs(a, 1));
        out = put(out, __vctsxs(a, 31));
    }
    // compare-and-record: the CR6 summary of all-true, all-false and mixed masks
    __vector4 ones = v4(f2u(1.0f), f2u(1.0f), f2u(1.0f), f2u(1.0f));
    __vector4 mixed = v4(f2u(1.0f), f2u(2.0f), f2u(1.0f), f2u(u2f(0x7fc00000u)));
    __vector4 twos = v4(f2u(2.0f), f2u(2.0f), f2u(2.0f), f2u(2.0f));
    unsigned int cr = 0;
    out = put(out, __vcmpeqfpR(ones, ones, &cr)); *out++ = cr;
    out = put(out, __vcmpeqfpR(ones, twos, &cr)); *out++ = cr;
    out = put(out, __vcmpeqfpR(ones, mixed, &cr)); *out++ = cr;
    out = put(out, __vcmpgtfpR(twos, ones, &cr)); *out++ = cr;
    out = put(out, __vcmpgefpR(mixed, ones, &cr)); *out++ = cr;
    return (unsigned int)(out - start);
}

// A frame past one page: the compiler probes it through __chkstk (Windows on ARM64: x15 = size / 16).
extern "C" unsigned int big_frame(unsigned int seed)
{
    volatile unsigned char buffer[256 * 1024];
    for (unsigned int i = 0; i < sizeof(buffer); i += 4096)
        buffer[i] = (unsigned char)(seed + i / 4096);
    unsigned int sum = 0;
    for (unsigned int i = 0; i < sizeof(buffer); i += 4096)
        sum += buffer[i];
    return sum;
}
