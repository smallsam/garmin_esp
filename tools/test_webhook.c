/* Runs main/webhook.c against a scripted endpoint. Needs a directory with synced FIT files, among them a_*.fit and m_*.fit.
 *   M=$IDF_PATH/components/mbedtls/mbedtls
 *   cc -Wall -fsanitize=address,undefined -DSTORE='"/tmp/fits"' -DMBEDTLS_CONFIG_FILE='"mbedtls_host.h"' -Itools/host -Imain -I$M/include -o /tmp/test_webhook tools/test_webhook.c \
 *     main/webhook.c main/sent.c main/watches.c main/health.c main/fit.c $M/library/{sha1,sha256,md,base64,platform_util,constant_time}.c
 *   /tmp/test_webhook [OUTDIR]        with OUTDIR, every request is written there as N.headers and N.body */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "shim.h"
#include "app.h"
#include "fit.h"
#include "pbhttp.h"
#include "watches.h"
#include "webhook.h"
#include "sent.h"
#include "wifi_mgr.h"

static int fails;
static void check(const char *what, bool ok) { printf("%s %s\n", ok ? "ok  " : "FAIL", what); fails += !ok; }

/* ---- ESP-IDF */
static struct { char k[40]; uint8_t d[4096]; size_t n; } kv[32];
static const char *ns_of[2] = { "hooks", "watches" };
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h) { (void)mode; *h = !strcmp(ns, ns_of[1]); return ESP_OK; }
static int slot(nvs_handle_t h, const char *k, bool add)
{
    char f[40]; snprintf(f, sizeof f, "%d/%s", h, k); int e = -1;
    if (strlen(k) > 15) abort();
    for (int i = 0; i < 32; i++) { if (!strcmp(kv[i].k, f)) return i; if (e < 0 && !kv[i].k[0]) e = i; }
    if (add) strcpy(kv[e].k, f);
    return add ? e : -1;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *d, size_t *n)
{
    int i = slot(h, k, false); if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    if (kv[i].n > *n) return ESP_FAIL;
    memcpy(d, kv[i].d, kv[i].n); *n = kv[i].n; return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *d, size_t n) { int i = slot(h, k, true); if (n > 4096) abort(); memcpy(kv[i].d, d, n); kv[i].n = n; return ESP_OK; }
esp_err_t nvs_erase_key(nvs_handle_t h, const char *k) { int i = slot(h, k, false); if (i < 0) return ESP_ERR_NVS_NOT_FOUND; kv[i].k[0] = 0; return ESP_OK; }
SemaphoreHandle_t xSemaphoreCreateMutex(void) { static int m[8], n; m[n] = 0; return &m[n++]; }
int xSemaphoreTake(SemaphoreHandle_t s, int w) { (void)w; if (*s) { printf("FAIL deadlock\n"); abort(); } *s = 1; return pdTRUE; }
void xSemaphoreGive(SemaphoreHandle_t s) { *s = 0; }
static int64_t clock_s = 1000;
int64_t esp_timer_get_time(void) { return clock_s * 1000000; }
uint32_t esp_random(void) { static uint32_t r = 7; return r = r * 1103515245 + 12345; }
static bool online = true, timed = true;
void app_get_status(app_status_t *s) { memset(s, 0, sizeof *s); s->time_set = timed; s->unix_now = 1798700000 + clock_s; }
void wifi_mgr_info(wifi_info_t *w) { memset(w, 0, sizeof *w); w->sta = online ? WIFI_ST_CONNECTED : WIFI_ST_IDLE; }
bool pbhttp_net_lock(uint32_t ms) { (void)ms; return true; }
void pbhttp_net_unlock(void) { }

/* ---- the endpoint: answers with the status in its path, and Retry-After if there is a query */
struct client { esp_http_client_config_t c; char h[2000]; int want, got; FILE *f; };
static int requests, status_now = 200, open_clients; static char last_id[80], last_url[256], last_type[80]; static const char *retry; static const char *outdir;
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c) { struct client *n = calloc(1, sizeof *n); n->c = *c; open_clients++; return n; }
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v)
{
    size_t n = strlen(c->h); snprintf(c->h + n, sizeof c->h - n, "%s: %s\n", k, v);
    if (!strcmp(k, "webhook-id")) strcpy(last_id, v);
    if (!strcmp(k, "Content-Type")) strcpy(last_type, v);
    return ESP_OK;
}
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int len)
{
    requests++; c->want = len; strcpy(last_url, c->c.url);
    if (!status_now) return ESP_FAIL;
    if (outdir && status_now == 200) {
        char p[200]; snprintf(p, sizeof p, "%s/%d.headers", outdir, requests); FILE *h = fopen(p, "w"); fputs(c->h, h); fclose(h);
        snprintf(p, sizeof p, "%s/%d.body", outdir, requests); c->f = fopen(p, "wb");
    }
    return ESP_OK;
}
int esp_http_client_write(esp_http_client_handle_t c, const char *d, int n) { if (n > 300) n = 300; c->got += n; if (c->f) fwrite(d, 1, n, c->f); return n; }
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c)
{
    if (c->got != c->want) { printf("FAIL body has %d bytes, Content-Length says %d\n", c->got, c->want); fails++; }
    if (retry) { esp_http_client_event_t e = { HTTP_EVENT_ON_HEADER, "retry-after", (char *)retry, c->c.user_data }; c->c.event_handler(&e); }
    return 0;
}
int esp_http_client_get_status_code(esp_http_client_handle_t c) { (void)c; return status_now; }
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c) { if (c->f) fclose(c->f); free(c); open_clients--; return ESP_OK; }

static int waiting(void) { uint32_t d; return hook_queue(&d); }
static uint32_t given_up(void) { uint32_t d; hook_queue(&d); return d; }
static int tick(void) { int n = requests; hook_tick(); return requests - n; }

int main(int argc, char **argv)
{
    if (argc > 1) outdir = argv[1];
    char act[2][32] = { "" }, mon[32] = ""; long big = 0; uint32_t A = 0, B = 12345; int na = 0;
    unlink(STORE "/SENT"); sent_init(); watches_load(); hook_init();
    DIR *d = opendir(STORE); struct dirent *e; watch_t w = { 0 }; health_found_t f;
    while (d && (e = readdir(d))) {
        char p[400]; snprintf(p, sizeof p, STORE "/%s", e->d_name); fit_id_t id;
        if (strlen(e->d_name) > 31 || !fit_read_id(p, &id)) continue;
        A = w.serial = id.serial; w.product = id.product;
        if (e->d_name[0] == 'a' && na < 2) strcpy(act[na++], e->d_name);
        if (e->d_name[0] == 'm') { health_ingest(p, &w, &f); if (f.hr * 10 + f.steps > big) { big = f.hr * 10 + f.steps; strcpy(mon, e->d_name); } }
    }
    if (d) closedir(d);
    if (na < 2 || !mon[0]) { printf("needs two a_*.fit and an m_*.fit in %s\n", STORE); return 2; }
    w.last_sync = 1798700000; watches_put(&w);
    watch_t other = { .serial = B, .product = 3869, .steps_at = 1798700000, .day = 20818, .walk = 9, .last_sync = 1 }; watches_put(&other);

    hook_t c, own = { .mode = HOOK_OWN, .url = "https://global.example/x", .secret = "whsec_MfKQ9r8GKYqrTwjUPD8ILPZIo2LaLaSw", .history = true, .state = true };
    hook_file(A, act[0]); check("nothing is queued without an endpoint", waiting() == 0);
    hook_t bad = own; strcpy(bad.url, "ftp://x"); check("other schemes are refused", hook_set(HOOK_FILES, 0, &bad));
    bad = own; strcpy(bad.url, "https://a/b c"); check("spaces are refused", hook_set(HOOK_FILES, 0, &bad));
    bad = own; strcpy(bad.secret, "whsec_c2hvcnQ="); check("a short secret is refused", hook_set(HOOK_FILES, 0, &bad));
    check("saved", !hook_set(HOOK_FILES, 0, &own) && hook_active(HOOK_FILES, A, &c) && !hook_active(HOOK_HEALTH, A, &c));

    /* delivered, and only once */
    hook_file(A, act[0]); hook_file(A, act[0]); check("the same file is queued once", waiting() == 1 && hook_waiting(act[0]));
    online = false; check("waits for the network", tick() == 0); online = true;
    timed = false; check("waits for the time", tick() == 0); timed = true;
    check("file delivered", tick() == 1 && waiting() == 0 && !strcmp(last_type, "application/vnd.ant.fit"));
    char id1[80]; strcpy(id1, last_id);
    struct stat sb; char ap[200]; snprintf(ap, sizeof ap, STORE "/%s", act[0]); stat(ap, &sb);
    check("it is on record as received", sent_has(A, act[0], sb.st_size) && !sent_has(A, act[0], sb.st_size + 1) && !sent_has(B, act[0], sb.st_size) && !sent_has(A, act[1], sb.st_size));

    /* endpoints per watch */
    hook_t mine = own; strcpy(mine.url, "http://b.example/"); mine.secret[0] = 0;
    hook_set(HOOK_FILES, B, &mine); hook_test(HOOK_FILES, B); tick(); check("a watch with its own endpoint", !strcmp(last_url, mine.url));
    hook_test(HOOK_FILES, A); tick(); check("others use the one for all", !strcmp(last_url, own.url));
    mine.mode = HOOK_OFF; hook_set(HOOK_FILES, B, &mine); check("a watch can be left out", !hook_test(HOOK_FILES, B));
    mine.mode = HOOK_GLOBAL; hook_set(HOOK_FILES, B, &mine); hook_test(HOOK_FILES, B); tick(); check("and go back to the one for all", !strcmp(last_url, own.url));

    /* health */
    hook_set(HOOK_HEALTH, 0, &own); hook_history(A, mon); hook_state(A); hook_state(B);
    check("history and states delivered", tick() == 3 && waiting() == 0 && !strncmp(last_type, "application/cloudevents+json", 28));
    own.history = false; hook_set(HOOK_HEALTH, 0, &own); hook_history(A, mon); check("history can be off", waiting() == 0);
    own.history = true; hook_set(HOOK_HEALTH, 0, &own);

    /* the endpoint is away: what waits holds back, and comes later under the same id */
    status_now = 503; hook_file(A, act[0]); hook_file(A, act[1]);
    check("one try when the endpoint is busy", tick() == 1 && waiting() == 2);
    hook_state(A); check("the other endpoint is not held back", tick() == 1 && waiting() == 3);
    other.walk = 1; hook_state(B); w.steps_at += 60; watches_put(&w); hook_state(A);
    check("a newer state replaces the one that waits", waiting() == 4);
    check("only what is new is tried before its time", tick() == 1 && tick() == 0 && waiting() == 4);
    hook_init(); check("files are there after a restart, states come again with the next sync", waiting() == 2);
    hook_state(A); hook_state(B);
    status_now = 200; clock_s += 10; hook_set(HOOK_FILES, 0, &own); int n = tick();
    check("all delivered in the end", n == 4 && waiting() == 0 && given_up() == 0);
    hook_file(A, act[0]); tick(); check("a file keeps its id", !strcmp(last_id, id1));

    /* no answer at all; Retry-After */
    status_now = 0; hook_file(A, act[0]); check("no connection", tick() == 1 && waiting() == 1);
    status_now = 429; retry = "1000"; clock_s += 7; check("too many requests", tick() == 1);
    clock_s += 900; check("Retry-After is respected", tick() == 0);
    retry = NULL; status_now = 200; clock_s += 101; check("then it goes", tick() == 1 && waiting() == 0);

    /* one event the endpoint does not like */
    status_now = 400; hook_file(A, act[0]); hook_file(A, act[1]); check("a refused event does not hold back others", tick() == 2 && waiting() == 2);
    n = 0; for (int i = 0; i < 40; i++) { clock_s += 90000 * 2; n += tick(); }
    check("given up after 10 tries", n == 18 && waiting() == 0 && given_up() == 2);

    /* gone */
    status_now = 410; hook_file(A, act[0]); hook_file(A, act[1]); check("410 stops the endpoint", tick() == 1 && waiting() == 0 && !hook_active(HOOK_FILES, A, &c) && c.gone);
    status_now = 200; hook_set(HOOK_FILES, 0, &own); check("until it is saved again", hook_active(HOOK_FILES, A, &c));

    status_now = 302; hook_test(HOOK_FILES, A); check("a redirect is a failure, a test is tried once", tick() == 1 && waiting() == 0);
    status_now = 200; hook_file(A, "a_00000001_0001.fit"); check("a deleted file is dropped", tick() == 0 && waiting() == 0);
    hook_file(A, "notes.txt"); hook_file(A, "a_00000001_0001.fit.bak"); check("other names are ignored", waiting() == 0);
    online = false; for (int i = 0; i < 130; i++) { char p[32]; snprintf(p, sizeof p, "a_%08x_0001.fit", i + 1); hook_file(A, p); }
    check("a full queue drops the oldest", waiting() == 128 && given_up() == 4 && !hook_waiting("a_00000001_0001.fit") && hook_waiting("a_00000082_0001.fit"));
    check("no connection left open", open_clients == 0);

    /* uploads that fail for long */
    online = true; status_now = 200; clock_s += 400000; hook_file(A, act[0]); for (int i = 0; i < 5; i++) tick();
    check("nothing is wrong when all is delivered", waiting() == 0 && !hook_failing());
    clock_s += 400000; check("nor when there was nothing to do for days", !hook_failing());
    status_now = 503; hook_file(A, act[1]); tick(); clock_s += 3600; tick(); check("an hour is not long", !hook_failing());
    clock_s += 3 * 3600; tick(); check("four hours are", hook_failing() == 4);
    snprintf(ap, sizeof ap, STORE "/%s", mon); stat(ap, &sb);
    status_now = 400; hook_file(A, mon); tick(); check("a refused file is not on record", !sent_has(A, mon, sb.st_size));
    for (int i = 0; i < 40; i++) { clock_s += 180000; tick(); } check("also after giving up", waiting() == 0 && hook_failing() > 4);
    status_now = 200; hook_file(A, act[1]); tick(); check("until something arrives", !hook_failing());
    online = false; hook_file(A, act[1]); clock_s += 4 * 3600; check("no network counts as well", tick() == 0 && hook_failing() == 4);

    /* the record: long, and after a power cut */
    for (unsigned i = 1; i <= 600; i++) { char p[32]; snprintf(p, sizeof p, "s_%08x_%04x.fit", i, i); sent_add(B, p, i); }
    stat(STORE "/SENT", &sb); check("the record stays short and keeps the newest", sb.st_size <= 512 * 16 && sent_has(B, "s_00000258_0258.fit", 600) && sent_has(B, "s_00000258_0258_00003039.fit", 600) && !sent_has(B, "s_00000001_0001.fit", 1));
    FILE *cut = fopen(STORE "/SENT", "ab"); fwrite("xyz", 1, 3, cut); fclose(cut); sent_init(); sent_add(B, "m_00000001_0001.fit", 7);
    check("half an entry does no harm", sent_has(B, "m_00000001_0001.fit", 7) && sent_has(B, "s_00000258_0258.fit", 600));
    rename(STORE "/SENT", STORE "/SENT.NEW"); sent_init(); check("nor does a cut while it is shortened", sent_has(B, "m_00000001_0001.fit", 7));
    unlink(STORE "/SENT");
    return fails != 0;
}
