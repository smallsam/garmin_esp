/* Web UI + JSON API. Also serves the captive portal: any unknown URL on the AP redirects to the UI. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include "webui.h"
#include "app.h"
#include "wifi_mgr.h"
#include "pbhttp.h"
#include "ota.h"
#include "netlog.h"
#include "fit.h"
#include "watches.h"
#include "webhook.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "cJSON.h"

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[]   asm("_binary_index_html_end");

/* ------------------------------------------------------------ helpers */
static esp_err_t send_json(httpd_req_t *r, cJSON *j)
{
    char *s = cJSON_PrintUnformatted(j);
    cJSON_Delete(j);
    if (!s) return httpd_resp_send_500(r);
    httpd_resp_set_type(r, "application/json");
    httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    esp_err_t e = httpd_resp_send(r, s, HTTPD_RESP_USE_STRLEN);
    free(s);
    return e;
}
static esp_err_t send_ok(httpd_req_t *r, bool ok, const char *msg)
{
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "ok", ok);
    if (msg) cJSON_AddStringToObject(j, "msg", msg);
    return send_json(r, j);
}
static cJSON *read_json(httpd_req_t *r)
{
    if (r->content_len == 0 || r->content_len > 1024) return NULL;
    char buf[1025]; int got = 0;
    while (got < (int)r->content_len) {
        int n = httpd_req_recv(r, buf + got, r->content_len - got);
        if (n <= 0) return NULL;
        got += n;
    }
    buf[got] = 0;
    return cJSON_Parse(buf);
}
static const char *jstr(cJSON *j, const char *k) { cJSON *v = cJSON_GetObjectItem(j, k); return cJSON_IsString(v) ? v->valuestring : ""; }
static double jnum(cJSON *j, const char *k, double d) { cJSON *v = cJSON_GetObjectItem(j, k); return cJSON_IsNumber(v) ? v->valuedouble : d; }
static bool jbool(cJSON *j, const char *k) { cJSON *v = cJSON_GetObjectItem(j, k); return cJSON_IsTrue(v) || (cJSON_IsNumber(v) && v->valuedouble != 0); }

static bool good_name(const char *n)
{
    if (!n[0] || strlen(n) > 31) return false;
    for (; *n; n++) if (!((*n >= 'a' && *n <= 'z') || (*n >= '0' && *n <= '9') || *n == '_' || *n == '.' || *n == '-')) return false;
    return true;
}

/* ------------------------------------------------------------ pages / captive portal */
static esp_err_t h_index(httpd_req_t *r)
{
    httpd_resp_set_type(r, "text/html");
    httpd_resp_set_hdr(r, "Cache-Control", "no-cache");
    return httpd_resp_send(r, index_html_start, index_html_end - index_html_start);
}

static esp_err_t h_fallback(httpd_req_t *r, httpd_err_code_t err)
{
    wifi_info_t w; wifi_mgr_info(&w);
    if (w.ap_active) {                      /* captive portal: send everything unknown to the UI */
        httpd_resp_set_status(r, "302 Found");
        httpd_resp_set_hdr(r, "Location", "http://192.168.4.1/");
        httpd_resp_set_hdr(r, "Cache-Control", "no-store");
        return httpd_resp_send(r, "Redirecting to setup", HTTPD_RESP_USE_STRLEN);
    }
    return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "not found");
}

/* ------------------------------------------------------------ status */
static esp_err_t h_status(httpd_req_t *r)
{
    app_status_t s; app_get_status(&s);
    wifi_info_t w; wifi_mgr_info(&w);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "fw", ota_running_version());
    cJSON_AddNumberToObject(j, "uptime", esp_timer_get_time() / 1000000);
    cJSON_AddNumberToObject(j, "heap", esp_get_free_heap_size()); cJSON_AddNumberToObject(j, "heap_min", esp_get_minimum_free_heap_size()); cJSON_AddNumberToObject(j, "heap_block", heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    cJSON *wa = cJSON_AddObjectToObject(j, "watches");      /* more about each in /api/watches */
    cJSON_AddNumberToObject(wa, "paired", s.watches); cJSON_AddNumberToObject(wa, "connected", s.connected); cJSON_AddNumberToObject(wa, "ready", s.ready);
    cJSON_AddBoolToObject(wa, "need_pin", s.need_pin);
    cJSON *sy = cJSON_AddObjectToObject(j, "sync");
    cJSON_AddBoolToObject(sy, "running", s.sync_running);
    cJSON_AddNumberToObject(sy, "ok", s.stat_ok); cJSON_AddNumberToObject(sy, "fail", s.stat_fail); cJSON_AddNumberToObject(sy, "skip", s.stat_skip);
    cJSON_AddStringToObject(sy, "file", s.cur_file);
    cJSON_AddNumberToObject(sy, "off", s.cur_off); cJSON_AddNumberToObject(sy, "size", s.cur_size);
    cJSON_AddNumberToObject(sy, "last", s.last_sync_unix);
    cJSON_AddNumberToObject(j, "uploads_failing_h", hook_failing());
    cJSON *cf = cJSON_AddObjectToObject(j, "cfg");
    cJSON_AddBoolToObject(cf, "legacy", s.cfg_legacy); cJSON_AddBoolToObject(cf, "health", s.cfg_health); cJSON_AddBoolToObject(cf, "netdebug", s.cfg_net_debug);
    cJSON_AddBoolToObject(cf, "archive", s.cfg_archive); cJSON_AddBoolToObject(cf, "alltypes", s.cfg_all_types); cJSON_AddBoolToObject(cf, "autodump", s.cfg_auto_dump); cJSON_AddBoolToObject(cf, "autoupdate", s.cfg_auto_update);
    cJSON *tm = cJSON_AddObjectToObject(j, "time");
    cJSON_AddBoolToObject(tm, "set", s.time_set); cJSON_AddNumberToObject(tm, "unix", s.unix_now); cJSON_AddNumberToObject(tm, "tz", (int32_t)s.tz_offset);
    cJSON *wf = cJSON_AddObjectToObject(j, "wifi");
    static const char *st[] = { "idle", "connecting", "connected", "failed" };
    cJSON_AddStringToObject(wf, "state", st[w.sta]); cJSON_AddStringToObject(wf, "ssid", w.ssid); cJSON_AddStringToObject(wf, "ip", w.ip);
    cJSON_AddNumberToObject(wf, "rssi", w.rssi); cJSON_AddNumberToObject(wf, "reason", w.fail_reason); cJSON_AddBoolToObject(wf, "saved", w.saved);
    cJSON_AddBoolToObject(wf, "ap", w.ap_active); cJSON_AddStringToObject(wf, "ap_ssid", w.ap_ssid); cJSON_AddNumberToObject(wf, "ap_clients", w.ap_clients);
    size_t total = 0, used = 0; esp_spiffs_info("storage", &total, &used);
    cJSON *sg = cJSON_AddObjectToObject(j, "storage");
    cJSON_AddNumberToObject(sg, "total", total); cJSON_AddNumberToObject(sg, "used", used);
    return send_json(r, j);
}

/* ------------------------------------------------------------ files */
static esp_err_t h_files(httpd_req_t *r)
{
    /* written as it goes: there can be too many files to hold the list in memory */
    httpd_resp_set_type(r, "application/json"); httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    DIR *d = opendir("/spiffs"); struct dirent *e; const char *sep = "[";
    while (d && (e = readdir(d))) {
        char p[300]; struct stat st; snprintf(p, sizeof p, "/spiffs/%s", e->d_name);
        if (stat(p, &st) != 0 || !good_name(e->d_name)) continue;
        fit_id_t id; char o[200];
        int n = snprintf(o, sizeof o, "%s{\"name\":\"%.31s\",\"size\":%ld", sep, e->d_name, (long)st.st_size);
        if (fit_read_id(p, &id)) n += snprintf(o + n, sizeof o - n, ",\"product\":%u,\"serial\":%lu", id.product, (unsigned long)id.serial);
        snprintf(o + n, sizeof o - n, "}"); sep = ",";
        if (httpd_resp_sendstr_chunk(r, o) != ESP_OK) { closedir(d); return ESP_FAIL; }
    }
    if (d) closedir(d);
    httpd_resp_sendstr_chunk(r, *sep == '[' ? "[]" : "]");
    return httpd_resp_sendstr_chunk(r, NULL);
}

static esp_err_t h_file_get(httpd_req_t *r)
{
    const char *name = r->uri + strlen("/files/");
    char clean[40]; strlcpy(clean, name, sizeof clean);
    char *q = strchr(clean, '?'); if (q) *q = 0;
    if (!good_name(clean)) return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "bad name");
    char path[64]; snprintf(path, sizeof path, "/spiffs/%s", clean);
    FILE *f = fopen(path, "rb");
    if (!f) return httpd_resp_send_err(r, HTTPD_404_NOT_FOUND, "no such file");
    char hdr[80]; snprintf(hdr, sizeof hdr, "attachment; filename=\"%s\"", clean);
    httpd_resp_set_type(r, "application/octet-stream");
    httpd_resp_set_hdr(r, "Content-Disposition", hdr);
    char *buf = malloc(1024); size_t n;
    if (!buf) { fclose(f); return httpd_resp_send_500(r); }
    esp_err_t e = ESP_OK;
    while ((n = fread(buf, 1, 1024, f)) > 0) { e = httpd_resp_send_chunk(r, buf, n); if (e != ESP_OK) break; }
    free(buf); fclose(f);
    if (e == ESP_OK) httpd_resp_send_chunk(r, NULL, 0);
    return e;
}

static esp_err_t h_file_delete(httpd_req_t *r)
{
    char q[80] = "", name[40] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK) httpd_query_key_value(q, "name", name, sizeof name);
    if (!strcmp(name, "all")) { app_command("rm all"); return send_ok(r, true, NULL); }
    if (!good_name(name)) return send_ok(r, false, "bad name");
    char path[64]; snprintf(path, sizeof path, "/spiffs/%s", name);
    return send_ok(r, unlink(path) == 0, NULL);
}

/* ------------------------------------------------------------ steps and heart rate, webhooks */
static void add_watch(cJSON *o, const watch_t *w)
{
    const char *model = fit_model(w->product);
    cJSON_AddNumberToObject(o, "serial", w->serial); cJSON_AddNumberToObject(o, "product", w->product);
    if (model) cJSON_AddStringToObject(o, "model", model);
}
static void add_link(cJSON *o, const app_link_t *l)
{
    cJSON_AddBoolToObject(o, "paired", l != NULL);
    cJSON_AddBoolToObject(o, "connected", l && l->connected); cJSON_AddBoolToObject(o, "ready", l && l->ready);
    cJSON_AddBoolToObject(o, "need_pin", l && l->need_pin); cJSON_AddBoolToObject(o, "syncing", l && l->syncing);
    cJSON_AddBoolToObject(o, "notifications", l && l->notifications); cJSON_AddBoolToObject(o, "can_alert", l && l->can_alert);
    cJSON_AddStringToObject(o, "buttons", l ? l->buttons : "unknown");
}
/* All that are paired, and all that were synced: one that was just added has no serial number yet, one from before this was
 * recorded no address. */
static esp_err_t h_watches(httpd_req_t *r)
{
    watch_t w[WATCHES_MAX]; int n = watches_list(w);
    app_link_t l[APP_LINKS]; int nl = app_links(l, APP_LINKS); bool listed[APP_LINKS] = { false };
    /* A record from before addresses were kept belongs to the one pairing that fits no other, if there is just one of each */
    static const uint8_t none[6]; int rec = -1, peer = -1, recs = 0, peers = 0;
    for (int i = 0; i < n; i++) if (!memcmp(w[i].addr, none, 6)) { rec = i; recs++; }
    for (int k = 0; k < nl; k++) { bool fits = l[k].serial; for (int i = 0; i < n; i++) fits |= !memcmp(l[k].raw, w[i].addr, 6); if (!fits) { peer = k; peers++; } }
    if (recs == 1 && peers == 1) memcpy(w[rec].addr, l[peer].raw, 6);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < n; i++) {
        int k = 0; while (k < nl && memcmp(l[k].raw, w[i].addr, 6) && (!l[k].serial || l[k].serial != w[i].serial)) k++;
        if (k < nl) listed[k] = true;
        cJSON *o = cJSON_CreateObject(); add_watch(o, &w[i]); cJSON_AddItemToArray(arr, o);
        if (k < nl) cJSON_AddStringToObject(o, "address", l[k].addr);
        add_link(o, k < nl ? &l[k] : NULL);
        cJSON_AddNumberToObject(o, "tz", w[i].tz_min * 60); cJSON_AddNumberToObject(o, "last_sync", w[i].last_sync);
        if (w[i].steps_at) {
            cJSON *s = cJSON_AddObjectToObject(o, "steps");
            cJSON_AddNumberToObject(s, "value", health_steps(&w[i])); cJSON_AddNumberToObject(s, "at", w[i].steps_at); cJSON_AddNumberToObject(s, "day", w[i].day);
        }
        if (w[i].hr_at) {
            cJSON *h = cJSON_AddObjectToObject(o, "heart_rate");
            cJSON_AddNumberToObject(h, "value", w[i].hr); cJSON_AddNumberToObject(h, "at", w[i].hr_at);
        }
    }
    for (int k = 0; k < nl; k++) if (!listed[k]) {
        cJSON *o = cJSON_CreateObject(); cJSON_AddItemToArray(arr, o);
        cJSON_AddNullToObject(o, "serial"); cJSON_AddStringToObject(o, "address", l[k].addr); add_link(o, &l[k]);
    }
    return send_json(r, arr);
}

static const char *const KIND[] = { "files", "health" }, *const MODE[] = { "global", "own", "off" };
static void add_hook(cJSON *arr, hook_kind_t k, uint32_t serial)
{
    hook_t h; hook_get(k, serial, &h);
    cJSON *o = cJSON_CreateObject(); cJSON_AddItemToArray(arr, o);
    cJSON_AddStringToObject(o, "kind", KIND[k]); cJSON_AddNumberToObject(o, "serial", serial); cJSON_AddStringToObject(o, "mode", MODE[h.mode]);
    cJSON_AddStringToObject(o, "url", h.url); cJSON_AddBoolToObject(o, "signed", h.secret[0]); cJSON_AddBoolToObject(o, "gone", h.gone);
    if (k == HOOK_HEALTH) { cJSON_AddBoolToObject(o, "history", h.history); cJSON_AddBoolToObject(o, "state", h.state); }
}
static esp_err_t h_hooks(httpd_req_t *r)
{
    watch_t w[WATCHES_MAX]; int n = watches_list(w);
    cJSON *j = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(j, "watches"), *hk = cJSON_AddArrayToObject(j, "hooks");
    for (int i = 0; i < n; i++) { cJSON *o = cJSON_CreateObject(); add_watch(o, &w[i]); cJSON_AddItemToArray(arr, o); }
    for (int k = 0; k < HOOK_KINDS; k++) { add_hook(hk, k, 0); for (int i = 0; i < n; i++) add_hook(hk, k, w[i].serial); }
    uint32_t dropped; cJSON_AddNumberToObject(j, "waiting", hook_queue(&dropped)); cJSON_AddNumberToObject(j, "dropped", dropped);
    cJSON_AddNumberToObject(j, "now", esp_timer_get_time() / 1000000);
    hook_log_t l[8]; n = hook_log(l, 8); arr = cJSON_AddArrayToObject(j, "log");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject(); cJSON_AddItemToArray(arr, o);
        cJSON_AddNumberToObject(o, "t", l[i].uptime_s); cJSON_AddNumberToObject(o, "serial", l[i].serial); cJSON_AddStringToObject(o, "what", l[i].what);
        cJSON_AddNumberToObject(o, "http", l[i].http); cJSON_AddNumberToObject(o, "ms", l[i].ms);
    }
    return send_json(r, j);
}
/* "kind" and "serial" of a request: 0 for all watches */
static bool hook_target(cJSON *j, hook_kind_t *k, uint32_t *serial)
{
    double s = jnum(j, "serial", 0); watch_t w;
    if (!strcmp(jstr(j, "kind"), "files")) *k = HOOK_FILES; else if (!strcmp(jstr(j, "kind"), "health")) *k = HOOK_HEALTH; else return false;
    if (s < 0 || s > 4294967295.0) return false;
    *serial = (uint32_t)s;
    return !*serial || watches_get(*serial, &w);
}
/* {"kind":"files|health","serial":0,"mode":"global|own|off","url":"…","secret":"whsec_…","history":true,"state":true}
 * Without "secret" the one that is stored stays; an empty one removes it. */
static esp_err_t h_hook_set(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    hook_kind_t k; uint32_t serial; hook_t h; const char *err = NULL, *mode = jstr(j, "mode");
    if (!hook_target(j, &k, &serial)) { cJSON_Delete(j); return send_ok(r, false, "unknown kind or watch"); }
    hook_get(k, serial, &h); h.gone = false;
    if (!strcmp(mode, "own")) h.mode = HOOK_OWN; else if (!strcmp(mode, "off")) h.mode = HOOK_OFF;
    else if (!strcmp(mode, "global") && serial) h.mode = HOOK_GLOBAL; else err = "unknown mode";
    if (cJSON_HasObjectItem(j, "url")) { if (strlcpy(h.url, jstr(j, "url"), sizeof h.url) >= sizeof h.url) err = "The address is too long"; }
    if (cJSON_HasObjectItem(j, "secret")) { if (strlcpy(h.secret, jstr(j, "secret"), sizeof h.secret) >= sizeof h.secret) err = "The secret is too long"; }
    if (cJSON_HasObjectItem(j, "history")) h.history = jbool(j, "history");
    if (cJSON_HasObjectItem(j, "state")) h.state = jbool(j, "state");
    cJSON_Delete(j);
    if (!err) err = hook_set(k, serial, &h);
    return send_ok(r, !err, err);
}
/* {"kind":…,"serial":…,"what":"test|stored"}: a test event, or everything that is stored on the device */
static esp_err_t h_hook_send(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    hook_kind_t k; uint32_t serial; bool known = hook_target(j, &k, &serial), stored = !strcmp(jstr(j, "what"), "stored"); cJSON_Delete(j);
    if (!known) return send_ok(r, false, "unknown kind or watch");
    if (!stored) { bool ok = hook_test(k, serial); return send_ok(r, ok, ok ? NULL : "No endpoint is active here"); }
    hook_t h; int n = 0; DIR *d = opendir("/spiffs"); struct dirent *e;
    while (d && (e = readdir(d))) {
        char p[300]; fit_id_t id; snprintf(p, sizeof p, "/spiffs/%s", e->d_name);
        if ((k == HOOK_HEALTH && e->d_name[0] != 'm') || !fit_read_id(p, &id) || (serial && id.serial != serial) || !hook_active(k, id.serial, &h)) continue;
        if (k == HOOK_FILES) hook_file(id.serial, e->d_name);
        else {
            watch_t w = { .serial = id.serial }; health_found_t f;
            if (!h.history || !health_ingest(p, &w, &f) || !(f.hr || f.steps)) continue;
            hook_history(id.serial, e->d_name);
        }
        n++;
    }
    if (d) closedir(d);
    watch_t w[WATCHES_MAX]; int c = k == HOOK_HEALTH ? watches_list(w) : 0;
    for (int i = 0; i < c; i++) if ((!serial || w[i].serial == serial) && hook_active(k, w[i].serial, &h) && h.state) { hook_state(w[i].serial); n++; }
    char msg[60]; snprintf(msg, sizeof msg, n ? "%d queued" : "Nothing to send", n);
    return send_ok(r, n > 0, msg);
}

/* ------------------------------------------------------------ watch control */
/* These take {"watch": serial} or {"addr": "…"} for one watch; without, they are for all */
static esp_err_t h_sync(httpd_req_t *r)
{
    cJSON *j = read_json(r); uint32_t one = j ? (uint32_t)jnum(j, "watch", 0) : 0; cJSON_Delete(j);
    char c[24] = "sync"; if (one) snprintf(c, sizeof c, "sync %lu", (unsigned long)one);
    app_command(c); return send_ok(r, true, NULL);
}
static esp_err_t h_disc(httpd_req_t *r)
{
    cJSON *j = read_json(r); app_disconnect(j ? jstr(j, "addr") : ""); cJSON_Delete(j);
    return send_ok(r, true, NULL);
}
static esp_err_t h_forget(httpd_req_t *r)
{
    cJSON *j = read_json(r); bool ok = j && app_forget(jstr(j, "addr")); cJSON_Delete(j);
    return send_ok(r, ok, ok ? NULL : "this watch is not paired");
}
static esp_err_t h_unbond(httpd_req_t *r) { app_unbond(); return send_ok(r, true, NULL); }
static esp_err_t h_pin(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    double pin = jnum(j, "pin", -1); cJSON_Delete(j);
    if (pin < 0 || pin > 999999) return send_ok(r, false, "PIN must be 0-999999");
    app_enter_pin((uint32_t)pin);
    return send_ok(r, true, NULL);
}
static esp_err_t h_nearby(httpd_req_t *r)
{
    app_near_t n[8]; int c = app_nearby(n, 8);
    cJSON *arr = cJSON_CreateArray();
    for (int i = 0; i < c; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "addr", n[i].addr); cJSON_AddStringToObject(o, "name", n[i].name);
        cJSON_AddNumberToObject(o, "rssi", n[i].rssi); cJSON_AddNumberToObject(o, "age", n[i].age_s);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(r, arr);
}
static esp_err_t h_target(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    const char *why = app_set_target(jstr(j, "addr")); cJSON_Delete(j);
    return send_ok(r, !why, why);
}
static esp_err_t h_config(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    const char *k = jstr(j, "key");
    if (strcmp(k, "archive") && strcmp(k, "alltypes") && strcmp(k, "autodump") && strcmp(k, "autoupdate") && strcmp(k, "legacy") && strcmp(k, "health") && strcmp(k, "netdebug")) { cJSON_Delete(j); return send_ok(r, false, "unknown key"); }
    app_set_config(k, jbool(j, "value")); cJSON_Delete(j);
    return send_ok(r, true, NULL);
}
static esp_err_t h_time(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    double u = jnum(j, "unix", 0), tz = jnum(j, "tz", 0); cJSON_Delete(j);
    if (u < 1.6e9) return send_ok(r, false, "bad time");
    app_set_time((uint32_t)u, (int32_t)tz, true);
    return send_ok(r, true, NULL);
}
/* {"id":1,"title":"…","body":"…","yes":"Done","no":"Not yet","reply":"https://…"}: shows it on the watch, and posts the
 * answer to "reply". ok is false when the watch is not there, so that the sender can try another way. */
/* GET /api/notify[?watch=serial]: for each watch that is connected, or that one, whether it takes notifications, and its last answer */
static esp_err_t h_notify_get(httpd_req_t *r)
{
    char q[40] = "", v[16] = ""; uint32_t one = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "watch", v, sizeof v) == ESP_OK) one = strtoul(v, NULL, 10);
    app_link_t l[APP_LINKS]; int n = app_links(l, APP_LINKS);
    cJSON *j = cJSON_CreateObject(), *arr = cJSON_AddArrayToObject(j, "watches");
    for (int i = 0; i < n; i++) {
        if (!l[i].serial || (one && l[i].serial != one)) continue;
        cJSON *o = cJSON_CreateObject(); uint32_t id; char answer[12]; cJSON_AddItemToArray(arr, o);
        cJSON_AddNumberToObject(o, "watch", l[i].serial); cJSON_AddBoolToObject(o, "connected", l[i].ready); cJSON_AddBoolToObject(o, "ready", l[i].notifications);
        cJSON_AddStringToObject(o, "buttons", l[i].buttons); cJSON_AddBoolToObject(o, "can_alert", l[i].can_alert);
        if (app_notify_answer(l[i].serial, &id, answer)) {
            cJSON *a = cJSON_AddObjectToObject(o, "answer"); cJSON_AddNumberToObject(a, "id", id); cJSON_AddStringToObject(a, "answer", answer);
        }
    }
    return send_json(r, j);
}
static esp_err_t h_notify(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    double w = jnum(j, "watch", 0);
    if (!w) w = strtoul(jstr(j, "watch"), NULL, 10);
    notify_t n = { .watch = w > 0 && w <= UINT32_MAX ? (uint32_t)w : 0, .id = (uint32_t)jnum(j, "id", 0) };
    strlcpy(n.title, jstr(j, "title"), sizeof n.title); strlcpy(n.body, jstr(j, "body"), sizeof n.body);
    strlcpy(n.yes, jstr(j, "yes"), sizeof n.yes); strlcpy(n.no, jstr(j, "no"), sizeof n.no);
    n.alert = jbool(j, "alert");
    bool fits = strlen(jstr(j, "reply")) < sizeof n.reply;
    strlcpy(n.reply, jstr(j, "reply"), sizeof n.reply); cJSON_Delete(j);
    if (!n.watch) return send_ok(r, false, "watch required: the serial number of the watch it is for, see /api/watches");
    if (!n.title[0]) return send_ok(r, false, "title required");
    if (!fits) return send_ok(r, false, "reply is too long");
    const char *why = app_notify(&n);
    return send_ok(r, !why, why);
}
static esp_err_t h_notify_delete(httpd_req_t *r)
{
    char q[64] = "", id[16] = "", w[16] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK) { httpd_query_key_value(q, "id", id, sizeof id); httpd_query_key_value(q, "watch", w, sizeof w); }
    if (!strtoul(w, NULL, 10)) return send_ok(r, false, "watch required");
    app_notify_remove(strtoul(w, NULL, 10), strtoul(id, NULL, 10));
    return send_ok(r, true, NULL);
}
/* ------------------------------------------------------------ debugging: only if switched on, as there is no login */
static bool debug_off(httpd_req_t *r)
{
    app_status_t s; app_get_status(&s);
    if (s.cfg_net_debug) return false;
    httpd_resp_set_status(r, "403 Forbidden"); httpd_resp_sendstr(r, "Turn on Settings > Debugging over Wi-Fi");
    return true;
}
/* GET /api/log?since=N: the log from there on, and a last line "#next=N" for the next call */
static esp_err_t h_log(httpd_req_t *r)
{
    if (debug_off(r)) return ESP_OK;
    char q[32] = "", v[12] = "", b[128]; size_t n;
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK) httpd_query_key_value(q, "since", v, sizeof v);
    uint32_t pos = strtoul(v, NULL, 10);
    httpd_resp_set_type(r, "text/plain; charset=utf-8");
    for (int i = 0; i < 80 && (n = netlog_read(&pos, b, sizeof b)); i++) if (httpd_resp_send_chunk(r, b, n) != ESP_OK) return ESP_FAIL;
    snprintf(b, sizeof b, "\n#next=%lu", (unsigned long)pos);
    httpd_resp_sendstr_chunk(r, b);
    return httpd_resp_sendstr_chunk(r, NULL);
}
/* POST /api/command: the body is a console command. Other web sites cannot set the header, so they cannot send any. */
static esp_err_t h_command(httpd_req_t *r)
{
    if (debug_off(r)) return ESP_OK;
    char line[256]; int n = 0, c;
    if (!httpd_req_get_hdr_value_len(r, "X-Garmin-ESP")) return send_ok(r, false, "header X-Garmin-ESP is missing");
    if (r->content_len >= sizeof line) return send_ok(r, false, "too long");
    while (n < (int)r->content_len && (c = httpd_req_recv(r, line + n, r->content_len - n)) > 0) n += c;
    if (n < (int)r->content_len) return ESP_FAIL;
    line[n] = 0; line[strcspn(line, "\r\n")] = 0;
    bool ok = app_console(line);
    return send_ok(r, ok, ok ? NULL : "out of memory");
}

static void reboot_cb(void *a) { esp_restart(); }
static esp_err_t h_reboot(httpd_req_t *r)
{
    esp_timer_handle_t t; esp_timer_create_args_t a = { .callback = reboot_cb, .name = "reboot" };
    esp_timer_create(&a, &t); esp_timer_start_once(t, 500000);
    return send_ok(r, true, NULL);
}

/* ------------------------------------------------------------ firmware update */
static esp_err_t h_update_get(httpd_req_t *r)
{
    static const char *states[] = { "idle", "checking", "downloading", "restarting" }, *kinds[] = { "none", "auto", "manual" };
    ota_info_t o; ota_info(&o);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "running", ota_running_version());
    cJSON_AddStringToObject(j, "state", states[o.state]); cJSON_AddNumberToObject(j, "percent", o.percent);
    cJSON_AddStringToObject(j, "latest", o.latest); cJSON_AddStringToObject(j, "kind", kinds[o.kind]);
    cJSON_AddBoolToObject(j, "rolled_back", o.rolled_back);
    cJSON_AddStringToObject(j, "error", o.error); cJSON_AddNumberToObject(j, "age", o.checked_age_s);
    return send_json(r, j);
}
static esp_err_t update_request(httpd_req_t *r, bool install)
{
    wifi_info_t w; wifi_mgr_info(&w);
    if (w.sta != WIFI_ST_CONNECTED) return send_ok(r, false, "Not connected to Wi-Fi");
    bool ok = ota_request(install);
    return send_ok(r, ok, ok ? NULL : "An update is already in progress");
}
static esp_err_t h_update_check(httpd_req_t *r) { return update_request(r, false); }
static esp_err_t h_update_install(httpd_req_t *r) { return update_request(r, true); }

/* ------------------------------------------------------------ wifi */
static esp_err_t h_wifi_scan(httpd_req_t *r)
{
    char q[32] = "";
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && strstr(q, "refresh=1")) wifi_mgr_scan_start();
    wifi_net_t n[24]; bool scanning; uint32_t age;
    int c = wifi_mgr_scan_results(n, 24, &scanning, &age);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "scanning", scanning);
    cJSON_AddNumberToObject(j, "age", age == 0xffffffff ? -1 : (double)age);
    cJSON *arr = cJSON_AddArrayToObject(j, "networks");
    for (int i = 0; i < c; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", n[i].ssid); cJSON_AddNumberToObject(o, "rssi", n[i].rssi); cJSON_AddBoolToObject(o, "secure", n[i].secure);
        cJSON_AddItemToArray(arr, o);
    }
    return send_json(r, j);
}
static esp_err_t h_wifi_connect(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    char ssid[33], pass[65];
    strlcpy(ssid, jstr(j, "ssid"), sizeof ssid); strlcpy(pass, jstr(j, "pass"), sizeof pass); cJSON_Delete(j);
    if (!ssid[0]) return send_ok(r, false, "SSID required");
    if (pass[0] && strlen(pass) < 8) return send_ok(r, false, "Password must be at least 8 characters");
    wifi_mgr_connect(ssid, pass);
    return send_ok(r, true, NULL);
}
static esp_err_t h_wifi_forget(httpd_req_t *r) { wifi_mgr_forget(); return send_ok(r, true, NULL); }

/* ------------------------------------------------------------ web-request proxy */
static esp_err_t h_proxy_get(httpd_req_t *r)
{
    cJSON *j = cJSON_CreateObject();
    pbh_log_t lg[8]; int n = pbhttp_get_log(lg, 8);
    cJSON *arr = cJSON_AddArrayToObject(j, "log");
    for (int i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "t", lg[i].uptime_s); cJSON_AddStringToObject(o, "url", lg[i].url);
        cJSON_AddNumberToObject(o, "status", lg[i].status); cJSON_AddNumberToObject(o, "http", lg[i].http);
        cJSON_AddNumberToObject(o, "ms", lg[i].ms); cJSON_AddNumberToObject(o, "bytes", lg[i].bytes);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddNumberToObject(j, "now", esp_timer_get_time() / 1000000);
    return send_json(r, j);
}

/* ------------------------------------------------------------ OAuth sign-in relay */
static esp_err_t h_oauth_get(httpd_req_t *r)
{
    static pbh_oauth_t o;
    pbhttp_oauth_get(&o);
    cJSON *j = cJSON_CreateObject();
    cJSON_AddBoolToObject(j, "pending", o.pending);
    cJSON_AddStringToObject(j, "app", o.app); cJSON_AddStringToObject(j, "url", o.url);
    cJSON_AddStringToObject(j, "keys", o.keys); cJSON_AddNumberToObject(j, "age", o.age_s);
    return send_json(r, j);
}
static esp_err_t h_oauth_post(httpd_req_t *r)
{
    cJSON *j = read_json(r);
    if (!j) return send_ok(r, false, "bad json");
    char err[80] = "";
    bool ok = pbhttp_oauth_submit(jstr(j, "result"), err, sizeof err); cJSON_Delete(j);
    return send_ok(r, ok, ok ? NULL : err);
}

/* ------------------------------------------------------------ start */
#define ROUTE(u, m, h) { httpd_uri_t x = { .uri = u, .method = m, .handler = h }; httpd_register_uri_handler(srv, &x); }

void webui_start(void)
{
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.max_uri_handlers = 36; c.stack_size = 9216; c.lru_purge_enable = true; c.max_open_sockets = 4;      /* each can hold 6 KB of what is being sent */
    c.uri_match_fn = httpd_uri_match_wildcard;
    httpd_handle_t srv;
    if (httpd_start(&srv, &c) != ESP_OK) { printf("WEB_FAIL\n"); return; }
    ROUTE("/", HTTP_GET, h_index);
    ROUTE("/api/status", HTTP_GET, h_status);
    ROUTE("/api/files", HTTP_GET, h_files);
    ROUTE("/api/watches", HTTP_GET, h_watches);
    ROUTE("/api/webhooks", HTTP_GET, h_hooks);
    ROUTE("/api/webhooks", HTTP_POST, h_hook_set);
    ROUTE("/api/webhooks/send", HTTP_POST, h_hook_send);
    ROUTE("/api/files", HTTP_DELETE, h_file_delete);
    ROUTE("/files/*", HTTP_GET, h_file_get);
    ROUTE("/api/sync", HTTP_POST, h_sync);
    ROUTE("/api/pin", HTTP_POST, h_pin);
    ROUTE("/api/watch/nearby", HTTP_GET, h_nearby);
    ROUTE("/api/watch/target", HTTP_POST, h_target);
    ROUTE("/api/watch/disconnect", HTTP_POST, h_disc);
    ROUTE("/api/watch/unbond", HTTP_POST, h_unbond);
    ROUTE("/api/watch/forget", HTTP_POST, h_forget);
    ROUTE("/api/config", HTTP_POST, h_config);
    ROUTE("/api/time", HTTP_POST, h_time);
    ROUTE("/api/notify", HTTP_GET, h_notify_get);
    ROUTE("/api/notify", HTTP_POST, h_notify);
    ROUTE("/api/notify", HTTP_DELETE, h_notify_delete);
    ROUTE("/api/reboot", HTTP_POST, h_reboot);
    ROUTE("/api/log", HTTP_GET, h_log);
    ROUTE("/api/command", HTTP_POST, h_command);
    ROUTE("/api/update", HTTP_GET, h_update_get);
    ROUTE("/api/update/check", HTTP_POST, h_update_check);
    ROUTE("/api/update/install", HTTP_POST, h_update_install);
    ROUTE("/api/oauth", HTTP_GET, h_oauth_get);
    ROUTE("/api/oauth", HTTP_POST, h_oauth_post);
    ROUTE("/api/proxy", HTTP_GET, h_proxy_get);
    ROUTE("/api/wifi/scan", HTTP_GET, h_wifi_scan);
    ROUTE("/api/wifi/connect", HTTP_POST, h_wifi_connect);
    ROUTE("/api/wifi/forget", HTTP_POST, h_wifi_forget);
    httpd_register_err_handler(srv, HTTPD_404_NOT_FOUND, h_fallback);
    printf("WEB_UP port=80\n");
}
