/* cc -Wall -fsanitize=address,undefined -Imain -o /tmp/test_health tools/test_health.c main/health.c main/fit.c && /tmp/test_health [m_*.fit...]
 * With files, takes them in one after the other and prints the state after each. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fit.h"
#include "health.h"

static int fails;
static void check(const char *what, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); fails += !ok; }

static uint8_t f[2048]; static size_t n;
static void b(const void *p, size_t l) { memcpy(f + n, p, l); n += l; }
static void u8(unsigned v) { f[n++] = v; }
static void u16(unsigned v) { u8(v & 255); u8(v >> 8); }
static void u32(uint32_t v) { u16(v & 0xffff); u16(v >> 16); }
static void def(int local, int global, int nf, const uint8_t *fields) { u8(0x40 | local); u8(0); u8(0); u16(global); u8(nf); b(fields, nf * 3); }

static const char *path;
static void begin(uint32_t t, int32_t tz)
{
    n = 0; u8(12); u8(16); u16(0); u32(0); b(".FIT", 4);
    def(0, 103, 2, (uint8_t[]){ 253, 4, 0x86, 0, 4, 0x86 }); u8(0); u32(t); u32(t + tz);
    def(1, 55, 1, (uint8_t[]){ 253, 4, 0x86 }); u8(1); u32(t);
    def(2, 55, 3, (uint8_t[]){ 26, 2, 0x84, 24, 1, 13, 3, 4, 0x86 });       /* steps */
    def(3, 55, 2, (uint8_t[]){ 26, 2, 0x84, 27, 1, 2 });                    /* heart rate */
}
static void steps(uint32_t t, int type, uint32_t v) { u8(2); u16(t); u8(type | 2 << 5); u32(v); }
static void hr(uint32_t t, int bpm) { u8(3); u16(t); u8(bpm); }
static void full(uint32_t t) { u8(1); u32(t); }
static bool take(watch_t *w, health_found_t *c)
{
    uint32_t l = n - 12; memcpy(f + 4, &l, 4); u16(0);
    FILE *o = fopen(path, "wb"); fwrite(f, 1, n, o); fclose(o);
    return health_ingest(path, w, c);
}

int main(int argc, char **argv)
{
    char tmp[] = "/tmp/healthXXXXXX"; close(mkstemp(tmp)); path = tmp;
    watch_t w = { .serial = 1 }; health_found_t c;
    const int32_t tz = 36000;
    const uint32_t mid = 1160956800 - tz;       /* local midnight in +10:00 */

    begin(mid - 7200, tz); steps(mid - 7300, 6, 100); hr(mid - 7000, 60); steps(mid - 3600, 6, 250); steps(mid - 3000, 1, 40); hr(mid - 60, 0); full(mid);
    check("read", take(&w, &c) && c.hr == 1 && c.steps == 3);
    check("walking and running", w.walk == 250 && w.run == 40);
    check("midnight belongs to the day before", w.day == (int32_t)((mid + FIT_EPOCH + tz) / 86400) - 1 && w.steps_at == mid + FIT_EPOCH);
    check("no heart rate is not zero", w.hr == 60 && w.hr_at == mid - 7000 + FIT_EPOCH);
    check("time zone", w.tz_min == 600);
    watch_t before = w;
    begin(mid - 9000, tz); steps(mid - 8000, 6, 90); hr(mid - 8000, 99);
    check("an older file changes nothing", take(&w, &c) && !memcmp(&w, &before, sizeof w));
    begin(mid, tz); full(mid + 3600);
    check("a new day starts at 0", take(&w, &c) && w.walk + w.run == 0 && w.day == before.day + 1 && c.steps == 0);
    begin(mid + 3600, tz); steps(mid + 3600 + 50000, 6, 7);
    check("time goes on across 65536 s", take(&w, &c) && w.steps_at == mid + 53600 + FIT_EPOCH && w.walk == 7);
    before = w; bool all = true;
    begin(mid + 60000, tz); steps(mid + 60000, 6, 5000); hr(mid + 60000, 70); size_t full_n = n;
    for (size_t k = 0; k < full_n; k++) { FILE *o = fopen(path, "wb"); uint32_t l = full_n - 12; memcpy(f + 4, &l, 4); fwrite(f, 1, k, o); fclose(o); all &= !health_ingest(path, &w, &c) && !memcmp(&w, &before, sizeof w); }
    check("a cut off file is refused and changes nothing", all);
    watch_t l = before; l.tz_min = tz / 60; uint32_t noon = mid + FIT_EPOCH + 86400 + 43200;
    health_live(&l, noon, 4321, 88); check("live values start the new day", l.day == before.day + 1 && health_steps(&l) == 4321 && l.hr == 88 && l.steps_at == noon && l.hr_at == noon);
    health_live(&l, noon + 600, -1, 0); check("what is not known changes nothing", health_steps(&l) == 4321 && l.hr == 88 && l.steps_at == noon && l.hr_at == noon);
    health_live(&l, noon + 600, 12, 0); check("the last live count holds", health_steps(&l) == 12);
    l.walk = 5000; l.run = 100; check("a file can know more", health_steps(&l) == 5100);
    char t[32]; health_time(t, 0, -210); check("half-hour zones west", !strcmp(t, "1969-12-31T20:30:00-03:30"));
    unlink(tmp);

    memset(&w, 0, sizeof w);
    for (int i = 1; i < argc; i++) {
        bool ok = health_ingest(argv[i], &w, &c); char a[32], h[32]; health_time(a, w.steps_at, w.tz_min); health_time(h, w.hr_at, w.tz_min);
        printf("%s %s found hr=%d steps=%d | steps %lu at %s | hr %u at %s\n", argv[i], ok ? "ok" : "BAD", c.hr, c.steps, (unsigned long)(w.walk + w.run), a, w.hr, h); fails += !ok;
    }
    return fails != 0;
}
