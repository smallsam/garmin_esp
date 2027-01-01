#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "health.h"
#include "fit.h"

/* ---------------------------------------------------------------- reading */
typedef struct {
    void (*hr)(void *ctx, uint32_t t, uint8_t bpm);
    void (*steps)(void *ctx, uint32_t t, int type, uint32_t total);     /* total since local midnight, per activity type */
    void *ctx;
    uint32_t last, max; int tz_min; bool have_tz;
} scan_t;
enum { RUNNING = 1, WALKING = 6 };

static void on_msg(void *ctx, const fit_msg_t *m)
{
    scan_t *s = ctx; uint32_t v, t = m->ts;
    if (m->global == 20) {
        if (t && s->hr && fit_get(m, 3, &v) && v) s->hr(s->ctx, t + FIT_EPOCH, v);
        return;
    }
    if (m->global == 103 && t && fit_get(m, 0, &v)) { s->tz_min = (int32_t)(v - t) / 60; s->have_tz = true; }
    if (m->global != 55) return;
    if (t) s->last = t;
    else if (s->last && fit_get(m, 26, &v)) {
        /* the low 16 bits of the time; records can be a little older than the last full timestamp */
        uint16_t d = v - s->last;
        t = d > 0xffff - 7200 ? s->last - (uint16_t)-d : s->last + d;
        if (t > s->last) s->last = t;
    }
    if (!t) return;
    if (t > s->max) s->max = t;
    if (s->hr && fit_get(m, 27, &v) && v) s->hr(s->ctx, t + FIT_EPOCH, v);
    uint32_t type, total;
    if (fit_get(m, 5, &type)) { }
    else if (fit_get(m, 24, &type)) type &= 0x1f;
    else return;
    /* for walking and running the raw number is steps, not cycles */
    if ((type == RUNNING || type == WALKING) && s->steps && (fit_get(m, 3, &total) || fit_get(m, 9, &total))) s->steps(s->ctx, t + FIT_EPOCH, type, total);
}

/* the count is reset at midnight, and what is stamped midnight still belongs to the day before */
static int32_t day_of(uint32_t t, int tz_min) { return ((int64_t)t + tz_min * 60 - 1) / 86400; }
static uint32_t day_start(int32_t day, int tz_min) { return (int64_t)day * 86400 - tz_min * 60; }

typedef struct { scan_t s; watch_t w; health_found_t n; uint32_t seen[2]; } ingest_t;
static void in_hr(void *ctx, uint32_t t, uint8_t bpm)
{
    ingest_t *i = ctx; i->n.hr++;
    if (t >= i->w.hr_at) { i->w.hr_at = t; i->w.hr = bpm; }
}
static void new_day(watch_t *w, int32_t day) { if (day > w->day) { w->day = day; w->walk = w->run = w->live = 0; } }
static void in_steps(void *ctx, uint32_t t, int type, uint32_t total)
{
    ingest_t *i = ctx;
    if (i->seen[type == RUNNING] != total + 1) { i->seen[type == RUNNING] = total + 1; i->n.steps++; }
    if (i->s.have_tz) i->w.tz_min = i->s.tz_min;
    int32_t day = day_of(t, i->w.tz_min);
    if (day < i->w.day) return;
    new_day(&i->w, day);
    uint32_t *v = type == RUNNING ? &i->w.run : &i->w.walk;
    if (total > *v) *v = total;
    if (t > i->w.steps_at) i->w.steps_at = t;
}

bool health_ingest(const char *path, watch_t *w, health_found_t *found)
{
    ingest_t i = { .w = *w };
    i.s = (scan_t){ .hr = in_hr, .steps = in_steps, .ctx = &i, .tz_min = w->tz_min };
    memset(found, 0, sizeof *found);
    if (!fit_walk(path, on_msg, &i.s)) return false;
    if (i.s.max && i.s.max + FIT_EPOCH > i.w.steps_at) {     /* no news until then is news too: no more steps */
        if (i.s.have_tz) i.w.tz_min = i.s.tz_min;
        i.w.steps_at = i.s.max + FIT_EPOCH;
        new_day(&i.w, day_of(i.w.steps_at, i.w.tz_min));
    }
    *w = i.w; *found = i.n;
    return true;
}

void health_live(watch_t *w, uint32_t now, int64_t steps, uint8_t hr)
{
    int32_t day = day_of(now, w->tz_min);
    if (steps >= 0 && day >= w->day) {
        new_day(w, day);
        w->live = steps;        /* not the highest: around midnight the watch may still say yesterday's count, and that must not stay */
        w->steps_at = now;
    }
    if (hr) { w->hr = hr; w->hr_at = now; }
}
uint32_t health_steps(const watch_t *w) { uint32_t n = w->walk + w->run; return w->live > n ? w->live : n; }

/* ---------------------------------------------------------------- writing */
static void __attribute__((format(printf, 2, 3))) put(const sink_t *s, const char *fmt, ...)
{
    char b[400]; va_list a;
    va_start(a, fmt); int n = vsnprintf(b, sizeof b, fmt, a); va_end(a);
    if (n > 0) s->put(s->ctx, b, n < (int)sizeof b ? n : (int)sizeof b - 1);
}

void health_time(char out[32], uint32_t t, int tz)
{
    time_t l = (time_t)t + tz * 60; struct tm tm; gmtime_r(&l, &tm);
    size_t n = strftime(out, 32, "%Y-%m-%dT%H:%M:%S", &tm);
    if (!tz) strcpy(out + n, "Z");
    else { unsigned a = (tz < 0 ? -tz : tz) % 6000; snprintf(out + n, 32 - n, "%c%02u:%02u", tz < 0 ? '-' : '+', a / 60, a % 60); }
}

static void put_envelope(const sink_t *s, const event_t *e, const char *type, uint32_t serial, const char *subject)
{
    char t[32]; health_time(t, e->time, 0);
    put(s, "{\"specversion\":\"1.0\",\"id\":\"%s\",\"source\":\"/garmin-esp/watches/%lu\",\"type\":\"%s\",\"time\":\"%s\",", e->id, (unsigned long)serial, type, t);
    if (subject) put(s, "\"subject\":\"%s\",", subject);
    put(s, "\"datacontenttype\":\"application/json\",\"data\":{");
}
static void put_watch(const sink_t *s, const watch_t *w)
{
    const char *model = fit_model(w->product);
    put(s, "\"watch\":{\"serial\":%lu,\"product\":%u", (unsigned long)w->serial, w->product);
    if (model) put(s, ",\"model\":\"%s\"", model);
    put(s, "}");
}
static void put_header(const sink_t *s, const event_t *e, const char *part, const char *ns, const char *schema, const char *version, uint32_t created, int tz)
{
    char name[96], uuid[37], t[32];
    snprintf(name, sizeof name, "%s#%s", e->id, part); e->uuid(uuid, name); health_time(t, created, tz);
    put(s, "{\"header\":{\"uuid\":\"%s\",\"schema_id\":{\"namespace\":\"%s\",\"name\":\"%s\",\"version\":\"%s\"},\"source_creation_date_time\":\"%s\",\"modality\":\"sensed\"},\"body\":",
        uuid, ns, schema, version, t);
}
static void put_hr(const sink_t *s, uint32_t t, int tz, unsigned bpm)
{
    char at[32]; health_time(at, t, tz);
    put(s, "{\"heart_rate\":{\"value\":%u,\"unit\":\"beats/min\"},\"effective_time_frame\":{\"date_time\":\"%s\"}}", bpm, at);
}
static void put_steps(const sink_t *s, const char *what, uint32_t steps, int32_t day, uint32_t until, int tz)
{
    char a[32], b[32]; health_time(a, day_start(day, tz), tz); health_time(b, until, tz);
    put(s, "{\"activity_name\":\"%s\",\"base_movement_quantity\":{\"value\":%lu,\"unit\":\"steps\"},\"effective_time_frame\":{\"time_interval\":{\"start_date_time\":\"%s\",\"end_date_time\":\"%s\"}}}",
        what, (unsigned long)steps, a, b);
}

#define STEPS "ieee-1752", "physical-activity", "1.0"
#define HEART "omh", "heart-rate", "2.0"

typedef struct { scan_t s; const sink_t *out; const event_t *e; int tz, n; bool comma; uint32_t seen[2]; } series_t;
static void begin(series_t *h, const char *part, const char *ns, const char *schema, const char *version)
{
    if (h->n++) { put(h->out, ","); return; }
    if (h->comma) put(h->out, ",");
    h->comma = true;
    put_header(h->out, h->e, part, ns, schema, version, h->e->time, h->tz);
    put(h->out, "[");
}
static void out_hr(void *ctx, uint32_t t, uint8_t bpm)
{
    series_t *h = ctx; begin(h, "heart-rate", HEART);
    put_hr(h->out, t, h->tz, bpm);
}
static void out_steps(void *ctx, uint32_t t, int type, uint32_t total)
{
    series_t *h = ctx;
    if (h->seen[type == RUNNING] == total + 1) return;
    h->seen[type == RUNNING] = total + 1;
    begin(h, "steps", STEPS);
    put_steps(h->out, type == RUNNING ? "running" : "walking", total, day_of(t, h->tz), t, h->tz);
}

void health_put_history(const sink_t *s, const event_t *e, const watch_t *w, const char *path, const char *name)
{
    put_envelope(s, e, "garmin_esp.health.history", w->serial, name);
    put_watch(s, w); put(s, ",\"data_series\":[");
    series_t h = { .out = s, .e = e, .tz = w->tz_min };
    h.s = (scan_t){ .steps = out_steps, .ctx = &h };
    fit_walk(path, on_msg, &h.s);
    if (h.n) put(s, "]}");
    h.n = 0; h.s = (scan_t){ .hr = out_hr, .ctx = &h };
    fit_walk(path, on_msg, &h.s);
    if (h.n) put(s, "]}");
    put(s, "]}}");
}

void health_put_state(const sink_t *s, const event_t *e, const watch_t *w)
{
    put_envelope(s, e, "garmin_esp.health.state", w->serial, NULL);
    put_watch(s, w);
    if (w->last_sync) { char t[32]; health_time(t, w->last_sync, 0); put(s, ",\"synced_at\":\"%s\"", t); }
    put(s, ",\"data_points\":[");
    if (w->steps_at) {
        put_header(s, e, "steps", STEPS, w->steps_at, w->tz_min);
        put_steps(s, w->run || w->live > w->walk ? "walking and running" : "walking", health_steps(w), w->day, w->steps_at, w->tz_min); put(s, "}");
    }
    if (w->hr_at) {
        if (w->steps_at) put(s, ",");
        put_header(s, e, "heart-rate", HEART, w->hr_at, w->tz_min);
        put_hr(s, w->hr_at, w->tz_min, w->hr); put(s, "}");
    }
    put(s, "]}}");
}

void health_put_test(const sink_t *s, const event_t *e, uint32_t serial)
{
    put_envelope(s, e, "garmin_esp.test", serial, NULL);
    put(s, "\"message\":\"Test from Garmin ESP Bridge\"}}");
}
