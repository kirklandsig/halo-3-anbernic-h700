// On the handheld: how much of halo3_probe's Xbox physical memory (the memfd:xbox mappings) is resident pages that hold
// only zeros (candidates to give back: a punched hole reads as zeros again). Read-only, through /proc/PID/mem and
// /proc/PID/pagemap (root).
//   zeropages PID
#define _DEFAULT_SOURCE // (not _GNU_SOURCE: newer headers would redirect strtoul to glibc 2.38's C23 symbols)
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: zeropages PID\n");
        return 1;
    }
    char path[64];
    snprintf(path, sizeof(path), "/proc/%s/maps", argv[1]);
    FILE *maps = fopen(path, "r");
    snprintf(path, sizeof(path), "/proc/%s/mem", argv[1]);
    const int mem = open(path, O_RDONLY);
    snprintf(path, sizeof(path), "/proc/%s/pagemap", argv[1]);
    const int pagemap = open(path, O_RDONLY);
    if (maps == 0 || mem < 0 || pagemap < 0) {
        perror("open");
        return 1;
    }
    char line[512];
    static uint8_t page[4096];
    uint64_t total_resident = 0, total_zero = 0;
    while (fgets(line, sizeof(line), maps) != 0) {
        if (strstr(line, "memfd:xbox") == 0)
            continue;
        char *end = 0;
        const unsigned long lo = strtoul(line, &end, 16);
        const unsigned long hi = strtoul(end + 1, &end, 16);
        char perms[8] = {0};
        memcpy(perms, end + 1, 4);
        uint64_t resident = 0, zero = 0, zero_runs_64k = 0, run = 0;
        for (unsigned long a = lo; a < hi; a += 4096) {
            uint64_t entry = 0;
            if (pread(pagemap, &entry, 8, (off_t)(a / 4096) * 8) != 8 || !(entry >> 63)) {
                run = 0;
                continue;
            }
            resident++;
            if (pread(mem, page, sizeof(page), (off_t)a) != (ssize_t)sizeof(page)) {
                run = 0;
                continue;
            }
            const uint64_t *w = (const uint64_t *)page;
            uint64_t any = 0;
            for (int i = 0; i < 512; i++)
                any |= w[i];
            if (any == 0) {
                zero++;
                if (++run == 16)
                    zero_runs_64k++;
            } else {
                run = 0;
            }
        }
        printf("%lx-%lx %s: resident %llu MB, zero %llu MB (%llu runs of 64 KB+)\n", lo, hi, perms,
               (unsigned long long)(resident * 4096 >> 20), (unsigned long long)(zero * 4096 >> 20),
               (unsigned long long)zero_runs_64k);
        if (perms[1] == 'w') { // the read-only views alias the writable ones' pages
            total_resident += resident;
            total_zero += zero;
        }
    }
    printf("writable views: resident %llu MB, zero %llu MB\n", (unsigned long long)(total_resident * 4096 >> 20),
           (unsigned long long)(total_zero * 4096 >> 20));
    return 0;
}
