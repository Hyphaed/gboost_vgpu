/* Decoder tolerance for packets longer than known (macOS 27 display op 0x8, 40-byte payload): reported once per
 * (opcode, length), known prefix kept. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include "../protocol/gb_pvg_decode.h"

static uint8_t mem[256];
static int warns;
static char last[1024];

static bool rd(void *ctx, uint64_t a, void *d, uint32_t n)
{
    (void)ctx;
    if (a + n > sizeof(mem)) {
        return false;
    }
    memcpy(d, mem + a, n);
    return true;
}
static void warn(void *ctx, const char *l) { (void)ctx; warns++; snprintf(last, sizeof(last), "%s", l); }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

int main(void)
{
    static struct gbpvg_decode_state s;
    struct gbpvg_decode_ops ops = { .mem_read = rd, .log_warn = warn };
    uint32_t i;

    s.ops = &ops;
    for (i = 0; i < sizeof(mem); i++) {
        mem[i] = (uint8_t)i;
    }
    CHECK(!gbpvg_decode_note_long_payload(&s, false, 1, "DISPLAY_SWAP", 8, 0, 0, 25, 25));
    CHECK(warns == 0);
    CHECK(gbpvg_decode_note_long_payload(&s, false, 1, "DISPLAY_SWAP", 8, 0, 0, 40, 25));
    CHECK(warns == 1 && strstr(last, "undecoded=15") && strstr(last, "19 1a"));
    CHECK(gbpvg_decode_note_long_payload(&s, false, 1, "DISPLAY_SWAP", 8, 0, 0, 40, 25));
    CHECK(warns == 1);                       /* same (opcode,len): silent */
    CHECK(gbpvg_decode_note_long_payload(&s, false, 1, "DISPLAY_SWAP", 8, 0, 0, 44, 25));
    CHECK(warns == 2);                       /* new length: reported */
    CHECK(gbpvg_decode_note_long_payload(&s, false, 1, "DISPLAY_SWAP", 8, 250, 0, 40, 25));
    CHECK(warns == 2 || warns == 3);         /* unreadable tail must not crash */
    puts("test_decode_long: OK");
    return 0;
}
