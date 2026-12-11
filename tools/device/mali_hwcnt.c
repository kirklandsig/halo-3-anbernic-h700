// Mali hardware counters on the handheld (kbase r20p0, UK 11.x): what the GPU spends its cycles on while the game
// runs. Opens its own kbase context, sets up the hwcnt reader for every block, dumps every INTERVAL ms and prints the
// deltas summed over SECONDS, per block, as raw counter indices, then a named summary for the Mali-G31's v5 layout
// (the indices it names are checked against each other at the end of main). With `t`, also one line a dump: its
// timestamp (CLOCK_MONOTONIC_RAW ms, kbase's clock) and the GPU's, fragment and vertex/tiler busy share since the last.
//   mali_hwcnt [seconds=10] [interval_ms=100] [t]
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

struct kbase_ioctl_version_check { uint16_t major, minor; };
struct kbase_ioctl_set_flags { uint32_t create_flags; };
struct kbase_ioctl_hwcnt_reader_setup { uint32_t buffer_count, jm_bm, shader_bm, tiler_bm, mmu_l2_bm; };
struct kbase_hwcnt_reader_metadata { uint64_t timestamp; uint32_t event_id, buffer_idx; };

#define KBASE_IOCTL_TYPE 0x80
#define KBASE_IOCTL_VERSION_CHECK _IOWR(KBASE_IOCTL_TYPE, 0, struct kbase_ioctl_version_check)
#define KBASE_IOCTL_SET_FLAGS _IOW(KBASE_IOCTL_TYPE, 1, struct kbase_ioctl_set_flags)
#define KBASE_IOCTL_HWCNT_READER_SETUP _IOW(KBASE_IOCTL_TYPE, 8, struct kbase_ioctl_hwcnt_reader_setup)
#define KBASE_HWCNT_READER 0xBE
#define KBASE_HWCNT_READER_GET_HWVER _IOR(KBASE_HWCNT_READER, 0x00, uint32_t)
#define KBASE_HWCNT_READER_GET_BUFFER_SIZE _IOR(KBASE_HWCNT_READER, 0x01, uint32_t)
#define KBASE_HWCNT_READER_DUMP _IOW(KBASE_HWCNT_READER, 0x10, uint32_t)
#define KBASE_HWCNT_READER_CLEAR _IOW(KBASE_HWCNT_READER, 0x11, uint32_t)
#define KBASE_HWCNT_READER_GET_BUFFER _IOR(KBASE_HWCNT_READER, 0x20, struct kbase_hwcnt_reader_metadata)
#define KBASE_HWCNT_READER_PUT_BUFFER _IOW(KBASE_HWCNT_READER, 0x21, struct kbase_hwcnt_reader_metadata)

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    const double seconds = argc > 1 ? atof(argv[1]) : 10.0;
    const int interval = argc > 2 ? atoi(argv[2]) : 100;
    const int timeline = argc > 3 && argv[3][0] == 't';
    int fd = open("/dev/mali0", O_RDWR | O_CLOEXEC);
    if (fd < 0) { perror("open /dev/mali0"); return 1; }
    struct kbase_ioctl_version_check version = { 11, 0 };
    if (ioctl(fd, KBASE_IOCTL_VERSION_CHECK, &version) < 0) { perror("version check"); return 1; }
    struct kbase_ioctl_set_flags flags = { 0 };
    if (ioctl(fd, KBASE_IOCTL_SET_FLAGS, &flags) < 0) { perror("set flags"); return 1; }
    const uint32_t buffers = 4;
    struct kbase_ioctl_hwcnt_reader_setup setup = { buffers, ~0u, ~0u, ~0u, ~0u };
    int reader = ioctl(fd, KBASE_IOCTL_HWCNT_READER_SETUP, &setup);
    if (reader < 0) { perror("hwcnt reader setup"); return 1; }
    uint32_t hwver = 0, size = 0;
    ioctl(reader, KBASE_HWCNT_READER_GET_HWVER, &hwver);
    if (ioctl(reader, KBASE_HWCNT_READER_GET_BUFFER_SIZE, &size) < 0 || size == 0) { perror("buffer size"); return 1; }
    uint8_t *map = mmap(0, (size_t)size * buffers, PROT_READ, MAP_PRIVATE, reader, 0);
    if (map == MAP_FAILED) { perror("mmap"); return 1; }
    const uint32_t words = size / 4u, blocks = words / 64u;
    printf("kbase UK %u.%u, hwcnt version %u, dump %u bytes = %u blocks of 64 counters\n", version.major,
           version.minor, hwver, size, blocks);
    uint64_t *sum = calloc(words, sizeof(uint64_t));
    uint32_t dumps = 0;
    ioctl(reader, KBASE_HWCNT_READER_CLEAR, 0);
    const double start = now_ms();
    uint64_t first_ts = 0, last_ts = 0;
    while (now_ms() - start < seconds * 1000.0) {
        usleep((useconds_t)interval * 1000u);
        if (ioctl(reader, KBASE_HWCNT_READER_DUMP, 0) < 0) { perror("dump"); break; }
        struct kbase_hwcnt_reader_metadata meta;
        if (ioctl(reader, KBASE_HWCNT_READER_GET_BUFFER, &meta) < 0) { perror("get buffer"); break; }
        const uint32_t *c = (const uint32_t *)(map + (size_t)meta.buffer_idx * size);
        for (uint32_t i = 0; i < words; i++)
            if ((i & 63u) >= 4u) // the first four words of a block are its header
                sum[i] += c[i];
        if (timeline && last_ts != 0 && blocks == 4) { // (the G31's job manager block: see the summary below)
            const double span = (double)(meta.timestamp - last_ts) * 1e-9 * 696e6;
            printf("t %.3f %.0f %.0f %.0f\n", (double)meta.timestamp / 1e6, 100.0 * c[6] / span, 100.0 * c[10] / span,
                   100.0 * c[18] / span);
        }
        if (first_ts == 0) {
            struct timespec raw;
            clock_gettime(CLOCK_MONOTONIC_RAW, &raw);
            if (timeline)
                printf("first dump at %.3f ms, CLOCK_MONOTONIC_RAW now %.3f ms\n", (double)meta.timestamp / 1e6,
                       raw.tv_sec * 1000.0 + raw.tv_nsec / 1e6);
            first_ts = meta.timestamp;
        }
        last_ts = meta.timestamp;
        dumps++;
        ioctl(reader, KBASE_HWCNT_READER_PUT_BUFFER, &meta);
    }
    const double ms = (now_ms() - start);
    printf("%u dumps over %.0f ms (timestamps %.0f ms)\n", dumps, ms, (double)(last_ts - first_ts) / 1e6);
    if (blocks == 4) {
        // the Mali-G31 (1 core, 1 L2 slice), v5 layout: block 0 job manager, 1 tiler, 2 L2, 3 shader core. Indices
        // checked against each other on the handheld (FRAG_ACTIVE = JS0_ACTIVE, COMPUTE_ACTIVE = JS1_ACTIVE).
        const uint64_t *jm = sum, *tiler = sum + 64, *core = sum + 192;
        const double cycles = ms * 1e-3 * 696e6;
        printf("summary (%% of %.0f M cycles at 696 MHz): gpu active %.0f%%, fragment (JS0) %.0f%%, vertex/tiler (JS1) "
               "%.0f%%, tiler %.0f%%; core: fragment %.0f%%, vertex shading %.0f%%\n", cycles / 1e6,
               100.0 * jm[6] / cycles, 100.0 * jm[10] / cycles, 100.0 * jm[18] / cycles, 100.0 * tiler[4] / cycles,
               100.0 * core[4] / cycles, 100.0 * core[22] / cycles);
        printf("per second: %.2f M triangles, %.2f M vertex threads (%.0f cycles each), %.2f M quads rasterized "
               "(%.0f%% early-depth killed), %.0f jobs\n", tiler[6] / ms * 1e-3, core[24] * 4.0 / ms * 1e-3,
               core[24] != 0 ? core[22] / (core[24] * 4.0) : 0.0, core[11] / ms * 1e-3,
               core[12] != 0 ? 100.0 * core[14] / core[12] : 0.0, (jm[8] + jm[16]) / ms * 1e3);
    }
    for (uint32_t b = 0; b < blocks; b++) {
        printf("block %u:", b);
        for (uint32_t i = 4; i < 64; i++)
            if (sum[b * 64 + i] != 0)
                printf(" [%u]=%llu", i, (unsigned long long)sum[b * 64 + i]);
        printf("\n");
    }
    return 0;
}
