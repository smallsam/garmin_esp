#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "sent.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#ifndef STORE
#define STORE "/spiffs"
#endif
#define PATH STORE "/" SENT_FILE
#define PATH_NEW STORE "/SENT.NEW"
#define MAX 512                         /* a watch lists a bit over 100 files */
#define KEEP 384

typedef struct { uint32_t serial, ts, size; uint16_t idx; char letter; uint8_t zero; } rec_t;
static SemaphoreHandle_t mx;

static bool rec(rec_t *r, uint32_t serial, const char *name, uint32_t size)
{
    unsigned long ts; unsigned idx; memset(r, 0, sizeof *r);
    if (sscanf(name, "%c_%8lx_%4x", &r->letter, &ts, &idx) != 3) return false;      /* the serial number after that is known */
    r->serial = serial; r->ts = ts; r->idx = idx; r->size = size;
    return true;
}
static bool has(const rec_t *want)
{
    FILE *f = fopen(PATH, "rb"); rec_t r[16]; size_t n; bool yes = false;
    if (!f) return false;
    while (!yes && (n = fread(r, sizeof *r, 16, f)) > 0) for (size_t i = 0; i < n; i++) yes |= !memcmp(&r[i], want, sizeof *want);
    fclose(f);
    return yes;
}
static void shorten(void)
{
    struct stat st; if (stat(PATH, &st) || st.st_size < (long)(MAX * sizeof(rec_t))) return;
    FILE *in = fopen(PATH, "rb"), *out = fopen(PATH_NEW, "wb"); rec_t r; int n = 0; bool ok = in && out;
    if (ok) fseek(in, (st.st_size / sizeof r - KEEP) * sizeof r, SEEK_SET);
    while (ok && n < KEEP && fread(&r, sizeof r, 1, in) == 1) { ok = fwrite(&r, sizeof r, 1, out) == 1; n++; }
    if (in) fclose(in);
    if (out && fclose(out)) ok = false;
    if (!ok || n != KEEP) { unlink(PATH_NEW); return; }
    unlink(PATH); rename(PATH_NEW, PATH);
}
void sent_init(void)
{
    mx = xSemaphoreCreateMutex();
    struct stat st;
    if (stat(PATH, &st)) rename(PATH_NEW, PATH); else unlink(PATH_NEW);      /* the power went in between */
    if (!stat(PATH, &st) && st.st_size % sizeof(rec_t)) {                    /* ... or while one was written: align the next */
        FILE *f = fopen(PATH, "ab"); static const char pad[sizeof(rec_t)];
        if (f) { fwrite(pad, 1, sizeof(rec_t) - st.st_size % sizeof(rec_t), f); fclose(f); }
    }
}
void sent_add(uint32_t serial, const char *name, uint32_t size)
{
    rec_t r; if (!rec(&r, serial, name, size)) return;
    xSemaphoreTake(mx, portMAX_DELAY);
    if (!has(&r)) {
        shorten();
        FILE *f = fopen(PATH, "ab");
        if (f) { fwrite(&r, sizeof r, 1, f); fclose(f); }
    }
    xSemaphoreGive(mx);
}
bool sent_has(uint32_t serial, const char *name, uint32_t size)
{
    rec_t r; if (!rec(&r, serial, name, size)) return false;
    xSemaphoreTake(mx, portMAX_DELAY); bool yes = has(&r); xSemaphoreGive(mx);
    return yes;
}
