/* Just enough FIT for product and serial number, steps and heart rate. */
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "fit.h"

static uint32_t rd(const uint8_t *p, size_t n, bool be)
{
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) v |= (uint32_t)p[i] << 8 * (be ? n - 1 - i : i);
    return v;
}

bool fit_parse_id(const uint8_t *d, size_t n, fit_id_t *out)
{
    memset(out, 0, sizeof *out);
    if (n < 12 || d[0] < 12 || memcmp(d + 8, ".FIT", 4)) return false;
    size_t o = d[0];
    /* definition: header, reserved, byte order, global number(2), field count, then 3 bytes per field */
    if (o + 6 > n || (d[o] & 0xc0) != 0x40) return false;
    uint8_t local = d[o] & 0x0f; bool dev = d[o] & 0x20, be = d[o + 2] == 1;
    if (rd(d + o + 3, 2, be) != 0) return false;
    size_t nf = d[o + 5]; const uint8_t *f = d + o + 6;
    o += 6 + 3 * nf;
    if (dev) { if (o >= n) return false; o += 1 + 3 * d[o]; }
    if (o >= n || d[o] != local) return false;     /* the data message must follow its definition */
    o++;
    for (size_t i = 0; i < nf; i++, f += 3) {
        if (o + f[1] > n) return false;
        if (f[0] == 2 && f[1] == 2) out->product = rd(d + o, 2, be);
        if (f[0] == 3 && f[1] == 4) out->serial = rd(d + o, 4, be);
        o += f[1];
    }
    return out->serial != 0;
}

bool fit_read_id(const char *path, fit_id_t *out)
{
    uint8_t b[FIT_HEAD];
    memset(out, 0, sizeof *out);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    ssize_t n = read(fd, b, sizeof b);
    close(fd);
    return n > 0 && fit_parse_id(b, n, out);
}

const char *fit_model(uint16_t product)
{
    switch (product) {      /* the second of each is the Asian edition */
    case 2691: case 2833: return "Forerunner 935";
    case 3869: case 4033: return "Forerunner 55";
    default: return NULL;
    }
}

bool fit_get(const fit_msg_t *m, uint8_t num, uint32_t *v)
{
    for (int i = 0; i < m->n; i++) if (m->f[i].num == num) {
        *v = m->f[i].v;
        return *v != (m->f[i].size == 1 ? 0xffu : m->f[i].size == 2 ? 0xffffu : 0xffffffffu);
    }
    return false;
}

typedef struct { bool set, be, want; uint16_t global, size; uint8_t n; struct { uint8_t num, size, elem; } f[32]; } def_t;
typedef struct { int fd; uint8_t b[256]; size_t n, i; uint32_t left; bool bad; def_t def[16]; fit_msg_t m; } walk_t;

static uint8_t next(walk_t *w)
{
    if (w->bad || !w->left) { w->bad = true; return 0; }
    if (w->i == w->n) {
        ssize_t r = read(w->fd, w->b, sizeof w->b);
        if (r <= 0) { w->bad = true; return 0; }
        w->n = r; w->i = 0;
    }
    w->left--;
    return w->b[w->i++];
}
static void skip(walk_t *w, uint32_t n) { while (n-- && !w->bad) next(w); }

static void definition(walk_t *w, uint8_t h)
{
    def_t *d = &w->def[h & 0x0f]; memset(d, 0, sizeof *d);
    next(w); d->be = next(w) == 1;
    uint8_t g[2]; g[0] = next(w); g[1] = next(w); d->global = rd(g, 2, d->be);
    d->want = d->global == 0 || d->global == 20 || d->global == 55 || d->global == 103;
    int nf = next(w);
    for (int i = 0; i < nf; i++) {
        uint8_t num = next(w), size = next(w), type = next(w) & 0x1f;
        d->size += size;
        if (i >= 32) { d->want = false; continue; }     /* none of ours is that long */
        uint8_t elem = type == 3 || type == 4 || type == 11 ? 2 : type == 5 || type == 6 || type == 8 || type == 12 ? 4 : 1;
        d->f[i].num = num; d->f[i].size = size; d->f[i].elem = elem < size ? elem : size; d->n = i + 1;
    }
    if (h & 0x20) for (int i = next(w); i > 0; i--) { next(w); d->size += next(w); next(w); }
    d->set = !w->bad;
}

bool fit_walk(const char *path, void (*fn)(void *, const fit_msg_t *), void *ctx)
{
    walk_t *w = calloc(1, sizeof *w);
    if (!w) return false;
    uint8_t h[12]; uint32_t last = 0; bool ok = false;
    w->fd = open(path, O_RDONLY);
    if (w->fd < 0) { free(w); return false; }
    if (read(w->fd, h, 12) == 12 && h[0] >= 12 && !memcmp(h + 8, ".FIT", 4)) {
        w->left = h[0] - 12 + rd(h + 4, 4, false);
        skip(w, h[0] - 12);
        while (w->left && !w->bad) {
            uint8_t b = next(w);
            bool compressed = b & 0x80;
            if (!compressed && (b & 0x40)) { definition(w, b); continue; }
            const def_t *d = &w->def[compressed ? (b >> 5) & 3 : b & 0x0f];
            if (!d->set) { w->bad = true; break; }
            if (!d->want) { skip(w, d->size); continue; }
            fit_msg_t *m = &w->m; m->global = d->global; m->ts = 0; m->n = d->n;
            uint32_t used = 0;
            for (int i = 0; i < d->n; i++) {
                uint8_t v[4] = { 0 };
                for (int k = 0; k < d->f[i].elem; k++) v[k] = next(w);
                skip(w, d->f[i].size - d->f[i].elem); used += d->f[i].size;
                m->f[i].num = d->f[i].num; m->f[i].size = d->f[i].elem; m->f[i].v = rd(v, d->f[i].elem, d->be);
                if (d->f[i].num == 253 && d->f[i].elem == 4 && m->f[i].v != 0xffffffff) last = m->ts = m->f[i].v;
            }
            skip(w, d->size - used);
            if (compressed && last) { last += ((b & 0x1f) - last) & 0x1f; m->ts = last; }
            if (!w->bad) fn(ctx, m);
        }
        ok = !w->bad;
    }
    close(w->fd); free(w);
    return ok;
}
