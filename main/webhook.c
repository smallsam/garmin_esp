#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/stat.h>
#include "webhook.h"
#include "sent.h"
#include "watches.h"
#include "fit.h"
#include "app.h"
#include "pbhttp.h"
#include "wifi_mgr.h"
#include "nvs.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mbedtls/sha1.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#ifndef STORE
#define STORE "/spiffs"
#endif

static SemaphoreHandle_t mx;
#define LOCK() xSemaphoreTake(mx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(mx)
static uint32_t uptime(void) { return esp_timer_get_time() / 1000000; }

#define QMAX 128
static uint32_t due[QMAX];      /* uptime at which each queued event is tried; not kept across a restart */

/* ---------------------------------------------------------------- configuration */
static void cfg_key(char out[16], hook_kind_t k, uint32_t serial) { snprintf(out, 16, "%c%08lx", k == HOOK_FILES ? 'f' : 'h', (unsigned long)serial); }

void hook_get(hook_kind_t k, uint32_t serial, hook_t *out)
{
    nvs_handle_t h; char key[16]; size_t n = sizeof *out; cfg_key(key, k, serial);
    bool ok = false;
    if (nvs_open("hooks", NVS_READONLY, &h) == ESP_OK) { ok = nvs_get_blob(h, key, out, &n) == ESP_OK && n == sizeof *out; nvs_close(h); }
    if (!ok) { memset(out, 0, sizeof *out); out->mode = serial ? HOOK_GLOBAL : HOOK_OFF; out->history = out->state = true; }
}
static size_t secret_key(const char *s, uint8_t key[64])
{
    size_t n = 0;
    return !strncmp(s, "whsec_", 6) && mbedtls_base64_decode(key, 64, &n, (const uint8_t *)s + 6, strlen(s + 6)) == 0 ? n : 0;
}
const char *hook_set(hook_kind_t k, uint32_t serial, const hook_t *c)
{
    uint8_t key[64];
    if (c->mode == HOOK_OWN) {
        const char *host = !strncasecmp(c->url, "https://", 8) ? c->url + 8 : !strncasecmp(c->url, "http://", 7) ? c->url + 7 : NULL;
        if (!host || !*host || *host == '/') return "The address must start with http:// or https://";
        for (const char *p = c->url; *p; p++) if (*p <= ' ' || *p > '~') return "The address has a character that must be percent-encoded";
    }
    if (c->secret[0] && secret_key(c->secret, key) < 24) return "The secret must be whsec_ followed by 24 to 64 bytes in base64";
    nvs_handle_t h; char id[16]; cfg_key(id, k, serial);
    if (nvs_open("hooks", NVS_READWRITE, &h) != ESP_OK) return "Could not open the settings";
    esp_err_t e = serial && c->mode == HOOK_GLOBAL ? nvs_erase_key(h, id) : nvs_set_blob(h, id, c, sizeof *c);
    if (e == ESP_ERR_NVS_NOT_FOUND) e = ESP_OK;
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    LOCK(); memset(due, 0, sizeof due); UNLOCK();       /* try what waits with the new settings */
    return e == ESP_OK ? NULL : "Could not save: the settings storage is full";
}
/* which: the serial under which the endpoint is stored */
static bool active(hook_kind_t k, uint32_t serial, hook_t *out, uint32_t *which)
{
    *which = serial; hook_get(k, serial, out);
    if (serial && out->mode == HOOK_GLOBAL) { *which = 0; hook_get(k, 0, out); }
    return out->mode == HOOK_OWN && !out->gone;
}
bool hook_active(hook_kind_t k, uint32_t serial, hook_t *out) { uint32_t w; return active(k, serial, out, &w); }

/* ---------------------------------------------------------------- queue */
enum { Q_FILE, Q_HISTORY, Q_STATE, Q_TEST_FILES, Q_TEST_HEALTH };
typedef struct { uint8_t what, tries; uint16_t idx; uint32_t serial, ts; char letter; uint8_t suffixed; uint16_t zero; } item_t;
static item_t q[QMAX];
static int qn; static uint32_t dropped;
static bool lost;                       /* given up on something since the last delivery */
static uint32_t ok_at, wait_from;       /* uptime of the last delivery, and since when something waits */
#define FAILING_S (3 * 3600)
static volatile bool running;
static hook_log_t hlog[8]; static int hlog_n;

static hook_kind_t kind_of(const item_t *i) { return i->what == Q_FILE || i->what == Q_TEST_FILES ? HOOK_FILES : HOOK_HEALTH; }
static bool parse_name(const char *s, item_t *i)
{
    unsigned long ts, own; unsigned idx; char l; int end = 0;
    if (sscanf(s, "%c_%8lx_%4x.fit%n", &l, &ts, &idx, &end) == 3 && end && !s[end]) i->suffixed = 0;
    else if (end = 0, sscanf(s, "%c_%8lx_%4x_%8lx.fit%n", &l, &ts, &idx, &own, &end) == 4 && end && !s[end] && own == i->serial) i->suffixed = 1;
    else return false;
    i->letter = l; i->ts = ts; i->idx = idx;
    return true;
}
static void name_of(const item_t *i, char out[32])
{
    int n = snprintf(out, 32, "%c_%08lx_%04x", i->letter, (unsigned long)i->ts, i->idx);
    if (i->suffixed) n += snprintf(out + n, 32 - n, "_%08lx", (unsigned long)i->serial);
    snprintf(out + n, 32 - n, ".fit");
}
static bool same(const item_t *a, const item_t *b)
{
    return a->what == b->what && a->serial == b->serial && a->ts == b->ts && a->idx == b->idx && a->letter == b->letter && a->suffixed == b->suffixed;
}
static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("hooks", NVS_READWRITE, &h) != ESP_OK) return;
    if (qn) nvs_set_blob(h, "queue", q, qn * sizeof *q); else nvs_erase_key(h, "queue");
    nvs_commit(h); nvs_close(h);
}
static void take_out(int i) { memmove(q + i, q + i + 1, (qn - i - 1) * sizeof *q); memmove(due + i, due + i + 1, (qn - i - 1) * sizeof *due); qn--; }
static void add(const item_t *n)
{
    LOCK();
    int at = -1;
    for (int i = 0; i < qn; i++) if (same(&q[i], n) || (n->what == Q_STATE && q[i].what == Q_STATE && q[i].serial == n->serial)) at = i;
    if (at >= 0) { if (!same(&q[at], n)) q[at] = *n; }
    else {
        if (qn == QMAX) { take_out(0); dropped++; lost = true; }
        if (!qn) wait_from = uptime();
        q[qn] = *n; due[qn] = 0; qn++;
    }
    if (n->what != Q_STATE) save();     /* there is a new one with every sync: not worth wearing out the flash for */
    UNLOCK();
}

void hook_init(void)
{
    mx = xSemaphoreCreateMutex();
    nvs_handle_t h; size_t n = sizeof q;
    if (nvs_open("hooks", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_blob(h, "queue", q, &n) == ESP_OK && n % sizeof *q == 0) qn = n / sizeof *q;
    nvs_close(h);
    hook_t *c = malloc(sizeof *c);
    for (int k = 0; c && k < HOOK_KINDS; k++) { hook_get(k, 0, c); lost |= c->mode == HOOK_OWN && c->gone; }
    free(c);
    if (qn) printf("HOOK %d waiting\n", qn);
}
void hook_file(uint32_t serial, const char *name)
{
    hook_t c; item_t i = { .what = Q_FILE, .serial = serial };
    if (hook_active(HOOK_FILES, serial, &c) && parse_name(name, &i)) add(&i);
}
void hook_history(uint32_t serial, const char *name)
{
    hook_t c; item_t i = { .what = Q_HISTORY, .serial = serial };
    if (hook_active(HOOK_HEALTH, serial, &c) && c.history && parse_name(name, &i)) add(&i);
}
static uint32_t as_of(const watch_t *w) { return w->steps_at > w->hr_at ? w->steps_at : w->hr_at; }
void hook_state(uint32_t serial)
{
    hook_t c; watch_t w;
    if (!hook_active(HOOK_HEALTH, serial, &c) || !c.state || !watches_get(serial, &w) || !as_of(&w)) return;
    item_t i = { .what = Q_STATE, .serial = serial, .ts = as_of(&w) };
    add(&i);
}
bool hook_test(hook_kind_t k, uint32_t serial)
{
    hook_t c; item_t i = { .what = k == HOOK_FILES ? Q_TEST_FILES : Q_TEST_HEALTH, .serial = serial, .ts = esp_random() };
    if (!hook_active(k, serial, &c)) return false;
    add(&i);
    return true;
}
bool hook_waiting(const char *name)
{
    bool yes = false; char n[32];
    LOCK();
    for (int i = 0; i < qn && !yes; i++) if (q[i].what <= Q_HISTORY) { name_of(&q[i], n); yes = !strcmp(n, name); }
    UNLOCK();
    return yes;
}
int hook_failing(void)
{
    LOCK();
    uint32_t from = ok_at > wait_from ? ok_at : wait_from, s = uptime() - from; bool bad = (qn || lost) && s >= FAILING_S;
    UNLOCK();
    return bad ? s / 3600 : 0;
}
int hook_queue(uint32_t *d) { *d = dropped; return qn; }
int hook_log(hook_log_t *out, int max)
{
    LOCK();
    int n = hlog_n < 8 ? hlog_n : 8; if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = hlog[(hlog_n - 1 - i) % 8];
    UNLOCK();
    return n;
}

/* ---------------------------------------------------------------- one delivery */
/* UUIDv5 in the URL namespace: the same event keeps its UUIDs when it is sent again */
static void uuid5(char out[37], const char *name)
{
    static const uint8_t ns[16] = { 0x6b, 0xa7, 0xb8, 0x11, 0x9d, 0xad, 0x11, 0xd1, 0x80, 0xb4, 0x00, 0xc0, 0x4f, 0xd4, 0x30, 0xc8 };
    uint8_t in[16 + 96], h[20]; size_t n = strnlen(name, 96);
    memcpy(in, ns, 16); memcpy(in + 16, name, n); mbedtls_sha1(in, 16 + n, h);
    h[6] = (h[6] & 0x0f) | 0x50; h[8] = (h[8] & 0x3f) | 0x80;
    char *o = out;
    for (int i = 0; i < 16; i++) { if (i == 4 || i == 6 || i == 8 || i == 10) *o++ = '-'; o += sprintf(o, "%02x", h[i]); }
}

typedef struct { mbedtls_md_context_t *md; esp_http_client_handle_t cl; size_t n, fill, limit; bool bad; char b[512]; } out_t;
static void flush(out_t *o)
{
    for (size_t i = 0; i < o->fill && !o->bad; ) {
        int w = esp_http_client_write(o->cl, o->b + i, o->fill - i);
        if (w <= 0) o->bad = true; else i += w;
    }
    o->fill = 0;
}
static void out_put(void *ctx, const void *d, size_t n)
{
    out_t *o = ctx; const uint8_t *p = d;
    o->n += n;
    if (!o->cl) { if (o->md) mbedtls_md_hmac_update(o->md, p, n); return; }
    if (o->n > o->limit) { o->bad = true; return; }        /* it changed since it was measured */
    while (n && !o->bad) {
        size_t c = sizeof o->b - o->fill; if (c > n) c = n;
        memcpy(o->b + o->fill, p, c); o->fill += c; p += c; n -= c;
        if (o->fill == sizeof o->b) flush(o);
    }
}

typedef struct { item_t i; char name[32], path[96], id[64]; event_t e; watch_t w; } job_t;
static void put_body(const job_t *j, out_t *o)
{
    sink_t s = { out_put, o };
    switch (j->i.what) {
    case Q_FILE: {
        uint8_t b[256]; ssize_t n; FILE *f = fopen(j->path, "rb");
        if (!f) { o->bad = true; return; }
        while ((n = fread(b, 1, sizeof b, f)) > 0) out_put(o, b, n);
        fclose(f); break; }
    case Q_HISTORY: health_put_history(&s, &j->e, &j->w, j->path, j->name); break;
    case Q_STATE: health_put_state(&s, &j->e, &j->w); break;
    default: health_put_test(&s, &j->e, j->i.serial); break;
    }
}

static esp_err_t on_http(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "Retry-After")) *(uint32_t *)e->user_data = strtoul(e->header_value, NULL, 10);
    return ESP_OK;
}

enum { NO_CONNECTION = 0, NOTHING_TO_SEND = -1 };
/* returns the HTTP status, or one of the above */
static int deliver(const item_t *it, const hook_t *c, uint32_t *retry_after)
{
    job_t *j = calloc(1, sizeof *j); out_t *o = calloc(1, sizeof *o); int status = NO_CONNECTION;
    esp_http_client_handle_t cl = NULL; mbedtls_md_context_t md; mbedtls_md_init(&md);
    if (!j || !o) goto end;
    app_status_t *st = calloc(1, sizeof *st); if (!st) goto end;
    app_get_status(st); uint32_t now = st->unix_now; free(st);

    j->i = *it; j->e = (event_t){ .id = j->id, .time = now, .uuid = uuid5 };
    j->w.serial = it->serial; watches_get(it->serial, &j->w);
    unsigned long serial = it->serial;
    if (it->what <= Q_HISTORY) {
        struct stat sb; name_of(it, j->name); snprintf(j->path, sizeof j->path, STORE "/%s", j->name);
        if (stat(j->path, &sb) != 0) { status = NOTHING_TO_SEND; goto end; }
        j->e.time = it->ts + FIT_EPOCH;
        /* the size tells apart a file that grew since */
        snprintf(j->id, sizeof j->id, "%s_%lu_%.*s_%lx", it->what == Q_FILE ? "fit" : "history", serial, (int)strlen(j->name) - 4, j->name, (unsigned long)sb.st_size);
    } else if (it->what == Q_STATE) {
        if (as_of(&j->w) != it->ts) { status = NOTHING_TO_SEND; goto end; }     /* a newer one is on its way */
        j->e.time = it->ts; snprintf(j->id, sizeof j->id, "state_%lu_%lu", serial, (unsigned long)it->ts);
    } else snprintf(j->id, sizeof j->id, "test_%08lx", (unsigned long)it->ts);

    char stamp[12], sig[64] = ""; snprintf(stamp, sizeof stamp, "%lu", (unsigned long)now);
    if (c->secret[0]) {
        uint8_t key[64], mac[32]; size_t kn = secret_key(c->secret, key), sn;
        if (mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1)) goto end;
        mbedtls_md_hmac_starts(&md, key, kn);
        const char *parts[] = { j->id, ".", stamp, "." };
        for (int i = 0; i < 4; i++) mbedtls_md_hmac_update(&md, (const uint8_t *)parts[i], strlen(parts[i]));
        o->md = &md; put_body(j, o);
        mbedtls_md_hmac_finish(&md, mac);
        strcpy(sig, "v1,"); mbedtls_base64_encode((uint8_t *)sig + 3, sizeof sig - 3, &sn, mac, 32); sig[3 + sn] = 0;
    } else put_body(j, o);
    if (o->bad) goto end;

    esp_http_client_config_t cfg = { .url = c->url, .method = HTTP_METHOD_POST, .timeout_ms = 15000, .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true, .buffer_size_tx = 1536, .event_handler = on_http, .user_data = retry_after };
    if (!(cl = esp_http_client_init(&cfg))) goto end;
    esp_http_client_set_header(cl, "User-Agent", "garmin-esp");
    esp_http_client_set_header(cl, "webhook-id", j->id);
    esp_http_client_set_header(cl, "webhook-timestamp", stamp);
    if (sig[0]) esp_http_client_set_header(cl, "webhook-signature", sig);
    if (it->what == Q_FILE) {       /* binary mode: the body is the file, the event is in the headers */
        char t[96]; const char *model = fit_model(j->w.product);
        esp_http_client_set_header(cl, "Content-Type", "application/vnd.ant.fit");
        snprintf(t, sizeof t, "attachment; filename=\"%s\"", j->name); esp_http_client_set_header(cl, "Content-Disposition", t);
        esp_http_client_set_header(cl, "ce-specversion", "1.0");
        esp_http_client_set_header(cl, "ce-type", "garmin_esp.file.synced");
        esp_http_client_set_header(cl, "ce-id", j->id);
        snprintf(t, sizeof t, "/garmin-esp/watches/%lu", serial); esp_http_client_set_header(cl, "ce-source", t);
        esp_http_client_set_header(cl, "ce-subject", j->name);
        health_time(t, j->e.time, 0); esp_http_client_set_header(cl, "ce-time", t);
        snprintf(t, sizeof t, "%lu", serial); esp_http_client_set_header(cl, "ce-watchserial", t);
        if (model) {
            size_t n = 0;
            for (const char *p = model; *p && n < sizeof t - 4; p++) { if (*p == ' ') { strcpy(t + n, "%20"); n += 3; } else t[n++] = *p; }
            t[n] = 0; esp_http_client_set_header(cl, "ce-watchmodel", t);
        }
        esp_http_client_set_header(cl, "ce-filetype", it->letter == 'a' ? "activity" : it->letter == 'm' ? "monitoring" : it->letter == 's' ? "sleep" : "other");
    } else esp_http_client_set_header(cl, "Content-Type", "application/cloudevents+json; charset=utf-8");

    size_t len = o->n;
    if (esp_http_client_open(cl, len) == ESP_OK) {
        memset(o, 0, sizeof *o); o->cl = cl; o->limit = len;
        put_body(j, o); if (!o->bad) flush(o);
        if (!o->bad && o->n == len && esp_http_client_fetch_headers(cl) >= 0) status = esp_http_client_get_status_code(cl);
        if (status < 0) status = NO_CONNECTION;
    }
end:
    if (cl) esp_http_client_cleanup(cl);
    mbedtls_md_free(&md); free(j); free(o);
    return status;
}

/* ---------------------------------------------------------------- deliveries */
static const uint32_t WAIT[] = { 5, 300, 1800, 7200, 18000, 36000, 50400, 72000, 86400 };     /* as Standard Webhooks recommends */
#define TRIES (1 + sizeof WAIT / sizeof *WAIT)

static void log_add(const item_t *i, int http, int ms)
{
    static const char *const what[] = { "file", "history", "state", "test", "test" };
    char name[32] = ""; if (i->what <= Q_HISTORY) name_of(i, name);
    hook_log_t *l = &hlog[hlog_n++ % 8];
    l->uptime_s = uptime(); l->serial = i->serial; l->http = http; l->ms = ms;
    snprintf(l->what, sizeof l->what, "%s %s", what[i->what], name);
    printf("HOOK %s http=%d %d ms\n", l->what, http, ms);
}
static int find(const item_t *i) { for (int k = 0; k < qn; k++) if (same(&q[k], i)) return k; return -1; }

/* The endpoint is away or busy, so what else goes there need not try before then either. Called with the lock held. */
static void hold(hook_kind_t k, uint32_t which, uint32_t until)
{
    hook_t *c = malloc(sizeof *c); uint32_t w;
    for (int i = 0; i < qn && c; i++) if (kind_of(&q[i]) == k && due[i] < until && active(k, q[i].serial, c, &w) && w == which) due[i] = until;
    free(c);
}

static void deliver_due(void)
{
    hook_t *c = malloc(sizeof *c);
    while (c) {
        item_t it; int i;
        LOCK();
        for (i = 0; i < qn && due[i] > uptime(); i++) { }
        bool any = i < qn; if (any) it = q[i];
        UNLOCK();
        if (!any) break;
        uint32_t which = 0, retry_after = 0;
        int http = NOTHING_TO_SEND, ms = 0;
        if (active(kind_of(&it), it.serial, c, &which)) {
            if (!pbhttp_net_lock(30000)) break;
            int64_t t0 = esp_timer_get_time();
            http = deliver(&it, c, &retry_after);
            ms = (esp_timer_get_time() - t0) / 1000;
            pbhttp_net_unlock();
        }
        bool ok = http >= 200 && http < 300;
        if (ok && it.what == Q_FILE) {          /* deliver() has seen to it that all of it was sent */
            char name[32], path[96]; struct stat sb; name_of(&it, name); snprintf(path, sizeof path, STORE "/%s", name);
            if (!stat(path, &sb)) sent_add(it.serial, name, sb.st_size);
        }
        if (http == 410) { c->gone = true; hook_set(kind_of(&it), which, c); }
        LOCK();
        if (http != NOTHING_TO_SEND) log_add(&it, http, ms);
        if (ok) { ok_at = uptime(); lost = false; }
        if (http == 410) lost = true;
        if ((i = find(&it)) >= 0) {
            if ((http >= 200 && http < 300) || http == 410 || http == NOTHING_TO_SEND || it.what >= Q_TEST_FILES) take_out(i);
            else {
                uint32_t wait = WAIT[q[i].tries < TRIES - 1 ? q[i].tries : TRIES - 2]; wait += esp_random() % (wait / 5 + 1);
                if (retry_after > wait) wait = retry_after < 86400 ? retry_after : 86400;
                due[i] = uptime() + wait;
                if (++q[i].tries >= TRIES) { take_out(i); dropped++; lost = true; }
                if (http == NO_CONNECTION || http == 408 || http == 429 || http >= 500) hold(kind_of(&it), which, uptime() + wait);
            }
            if (it.what != Q_STATE) save();
        }
        UNLOCK();
    }
    free(c);
}
static void hook_task(void *arg) { deliver_due(); running = false; vTaskDelete(NULL); }

void hook_tick(void)
{
    if (!qn || running) return;
    bool any = false;
    LOCK(); for (int i = 0; i < qn; i++) any |= due[i] <= uptime(); UNLOCK();
    if (!any) return;
    app_status_t s; app_get_status(&s); wifi_info_t w; wifi_mgr_info(&w);
    if (!s.time_set || w.sta != WIFI_ST_CONNECTED) return;
    running = true;
    if (xTaskCreate(hook_task, "hook", 9216, NULL, 4, NULL) != pdPASS) running = false;
}
