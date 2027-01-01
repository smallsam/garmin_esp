/* cc -Wall -fsanitize=address,undefined -Imain -o /tmp/test_fit tools/test_fit.c main/fit.c && /tmp/test_fit [file.fit...]
 * With files, prints the product and serial number found in each. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fit.h"

static int fails;
static void check(const char *what, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); fails += !ok; }

int main(int argc, char **argv)
{
    /* header, definition (type, manufacturer, product, serial), data */
    static const uint8_t le[] = { 12, 0x10, 0, 0, 0, 0, 0, 0, '.', 'F', 'I', 'T',
        0x40, 0, 0, 0, 0, 4, 0, 1, 0, 1, 2, 0x84, 2, 2, 0x84, 3, 4, 0x8c,
        0x00, 4, 1, 0, 0x83, 0x0a, 0x78, 0x56, 0x34, 0xf2 };
    static const uint8_t be[] = { 12, 0x10, 0, 0, 0, 0, 0, 0, '.', 'F', 'I', 'T',
        0x40, 0, 1, 0, 0, 2, 3, 4, 0x8c, 2, 2, 0x84,
        0x00, 0xf2, 0x34, 0x56, 0x78, 0x0f, 0x1d };
    fit_id_t id;
    check("little endian", fit_parse_id(le, sizeof le, &id) && id.product == 2691 && id.serial == 0xf2345678);
    check("big endian", fit_parse_id(be, sizeof be, &id) && id.product == 3869 && id.serial == 0xf2345678);
    bool cut = false;
    for (size_t n = 0; n < sizeof le; n++) {        /* exact-size copies so the sanitizer sees any overread */
        uint8_t *c = malloc(n ? n : 1); memcpy(c, le, n); cut |= fit_parse_id(c, n, &id); free(c);
    }
    check("truncated files are refused", !cut);
    uint8_t junk[FIT_HEAD]; memset(junk, 0xff, sizeof junk);
    check("junk is refused", !fit_parse_id(junk, sizeof junk, &id));
    memcpy(junk, le, 18); junk[17] = 255;
    check("oversized field count is refused", !fit_parse_id(junk, sizeof junk, &id));
    for (int i = 1; i < argc; i++) {
        bool ok = fit_read_id(argv[i], &id);
        printf("%s product=%u serial=%lu\n", argv[i], id.product, (unsigned long)id.serial); fails += !ok;
    }
    return fails != 0;
}
