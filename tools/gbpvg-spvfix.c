/* gbpvg-spvfix in.spv out.spv: apply gbpvg_spv_widen_io16 (test driver for protocol/gb_pvg_spvfix.h). */
#include <stdio.h>
#include <string.h>
#include "../protocol/gb_pvg_spvfix.h"


int main(int argc, char **argv)
{
    int lod_mode = argc >= 5 && !strcmp(argv[1], "lod");
    int bgra_mode = argc >= 5 && !strcmp(argv[1], "bgra");

    FILE *f;
    uint32_t *buf, *out;
    long n;
    size_t ow;

    if (lod_mode || bgra_mode) {
        argv++; argc--;
    }
    if (argc < 3 || !(f = fopen(argv[1], "rb"))) {
        return 2;
    }
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = malloc(n);
    if (fread(buf, 1, n, f) != (size_t)n) {
        return 2;
    }
    fclose(f);
    if (lod_mode || bgra_mode) {
        uint32_t b[16], nb = 0;
        int a;

        for (a = 3; a < argc && nb < 16; a++) {
            b[nb++] = (uint32_t)strtoul(argv[a], NULL, 0);
        }
        out = bgra_mode ? gbpvg_spv_storage_bgra_swap(buf, n / 4, b, nb, &ow) : gbpvg_spv_explicit_lod(buf, n / 4, b, nb, &ow);
    } else {
        out = gbpvg_spv_widen_io16(buf, n / 4, &ow);
    }
    if (!out) {
        fprintf(stderr, "%s\n", ow == SIZE_MAX ? "FAILED" : "unchanged");
        return ow == SIZE_MAX ? 1 : 0;
    }
    f = fopen(argv[2], "wb");
    fwrite(out, 4, ow, f);
    fclose(f);
    return 0;
}
