/* Connect IQ web requests: the watch sends them to its "phone" as HttpService protobufs; we run them over Wi-Fi. */
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <strings.h>
#include "pbhttp.h"
#include "garmin_json.h"
#include "wifi_mgr.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#define MAX_BODY 12288
static SemaphoreHandle_t busy;
static pbh_log_t plog[8]; static int plog_n;      /* ring, plog_n = total added */
static void log_add(const char *url, int status, int http, uint32_t bytes, int ms)
{
    pbh_log_t *e = &plog[plog_n % 8];
    e->uptime_s = esp_timer_get_time() / 1000000; strlcpy(e->url, url, sizeof e->url); e->status = status; e->http = http; e->bytes = bytes; e->ms = ms;
    plog_n++;
}
int pbhttp_get_log(pbh_log_t *out, int max)
{
    int n = plog_n < 8 ? plog_n : 8; if (n > max) n = max;
    for (int i = 0; i < n; i++) out[i] = plog[(plog_n - 1 - i) % 8];
    return n;
}

/* ---------------------------------------------------------------- tiny protobuf codec */
typedef struct { const uint8_t *p, *end; } pbr_t;
static bool varint(pbr_t *r, uint64_t *v)
{
    *v = 0;
    for (int s = 0; s < 64 && r->p < r->end; s += 7) { uint8_t b = *r->p++; *v |= (uint64_t)(b & 0x7f) << s; if (!(b & 0x80)) return true; }
    return false;
}
/* returns false at end/error. For wt==2 sets d/dl, otherwise v. */
static bool pb_next(pbr_t *r, uint32_t *field, int *wt, uint64_t *v, const uint8_t **d, size_t *dl)
{
    if (r->p >= r->end) return false;
    uint64_t tag; if (!varint(r, &tag)) return false;
    *field = tag >> 3; *wt = tag & 7; *d = NULL; *dl = 0; *v = 0;
    switch (*wt) {
    case 0: return varint(r, v);
    case 1: if (r->p + 8 > r->end) return false; r->p += 8; return true;
    case 5: if (r->p + 4 > r->end) return false; r->p += 4; return true;
    case 2: { uint64_t l; if (!varint(r, &l) || l > (size_t)(r->end - r->p)) return false; *d = r->p; *dl = l; r->p += l; return true; }
    default: return false;
    }
}
typedef struct { uint8_t *d; size_t n, cap; } wbuf_t;
static void wput(wbuf_t *b, const void *p, size_t n)
{
    if (b->n + n > b->cap) { size_t nc = b->cap ? b->cap * 2 : 128; while (nc < b->n + n) nc *= 2; b->d = realloc(b->d, nc); b->cap = nc; }
    memcpy(b->d + b->n, p, n); b->n += n;
}
static void wvar(wbuf_t *b, uint64_t v) { uint8_t t[10]; int i = 0; do { t[i] = v & 0x7f; v >>= 7; if (v) t[i] |= 0x80; i++; } while (v); wput(b, t, i); }
static void wtag(wbuf_t *b, int field, int wt) { wvar(b, (field << 3) | wt); }
static void wfield_var(wbuf_t *b, int field, uint64_t v) { wtag(b, field, 0); wvar(b, v); }
static void wfield_bytes(wbuf_t *b, int field, const void *p, size_t n) { wtag(b, field, 2); wvar(b, n); wput(b, p, n); }

/* ---------------------------------------------------------------- request model */
typedef struct {
    bool raw;
    uint32_t watch; uint16_t req;
    char *url;
    int method;                   /* proto enum: 1 GET .. 6 HEAD */
    cJSON *headers;               /* object */
    uint8_t *body; size_t body_len;
    uint32_t max_len;
    bool headers_in_resp;
    int resp_type;                /* web: 0 JSON,1 URL_ENCODED,2 PLAIN_TEXT,3 XML */
    bool use_xfer;
} hreq_t;

static void hreq_free(hreq_t *h) { free(h->url); cJSON_Delete(h->headers); free(h->body); free(h); }

static hreq_t *parse_web(uint16_t req, const uint8_t *d, size_t n)
{
    hreq_t *h = calloc(1, sizeof *h); if (!h) return NULL;
    h->req = req; h->headers_in_resp = true; h->headers = cJSON_CreateObject();
    pbr_t r = { d, d + n }; uint32_t f; int wt; uint64_t v; const uint8_t *p; size_t pl;
    uint8_t *hdr_raw = NULL; size_t hdr_len = 0; uint8_t *body_raw = NULL; size_t body_len = 0;
    while (pb_next(&r, &f, &wt, &v, &p, &pl)) {
        switch (f) {
        case 1: free(h->url); h->url = strndup((const char *)p, pl); break;
        case 2: h->method = v; break;
        case 3: free(hdr_raw); hdr_raw = malloc(pl); if (hdr_raw) { memcpy(hdr_raw, p, pl); hdr_len = pl; } break;
        case 4: free(body_raw); body_raw = malloc(pl ? pl : 1); if (body_raw) { memcpy(body_raw, p, pl); body_len = pl; } break;
        case 5: h->max_len = v; break;
        case 6: h->headers_in_resp = v != 0; break;
        case 8: h->resp_type = v; break;
        }
    }
    if (hdr_raw) { cJSON *j = garmin_json_decode(hdr_raw, hdr_len); if (cJSON_IsObject(j)) { cJSON_Delete(h->headers); h->headers = j; } else cJSON_Delete(j); free(hdr_raw); }
    if (body_raw && body_len) {
        cJSON *j = garmin_json_decode(body_raw, body_len);
        if (j) { char *s = cJSON_PrintUnformatted(j); cJSON_Delete(j); h->body = (uint8_t *)s; h->body_len = s ? strlen(s) : 0; free(body_raw); }
        else { h->body = body_raw; h->body_len = body_len; }       /* not Garmin JSON: send as is */
    } else free(body_raw);
    if (!h->url) { hreq_free(h); return NULL; }
    return h;
}

static hreq_t *parse_raw(uint16_t req, const uint8_t *d, size_t n)
{
    hreq_t *h = calloc(1, sizeof *h); if (!h) return NULL;
    h->req = req; h->raw = true; h->headers = cJSON_CreateObject();
    pbr_t r = { d, d + n }; uint32_t f; int wt; uint64_t v; const uint8_t *p; size_t pl;
    while (pb_next(&r, &f, &wt, &v, &p, &pl)) {
        switch (f) {
        case 1: free(h->url); h->url = strndup((const char *)p, pl); break;
        case 2: h->max_len = v; break;
        case 3: h->method = v; break;
        case 4: case 7: free(h->body); h->body = malloc(pl ? pl : 1); if (h->body) { memcpy(h->body, p, pl); h->body_len = pl; } break;
        case 5: {
            pbr_t hr = { p, p + pl }; uint32_t hf; int hw; uint64_t hv; const uint8_t *hp; size_t hl; char *k = NULL, *val = NULL;
            while (pb_next(&hr, &hf, &hw, &hv, &hp, &hl)) { if (hf == 1) { free(k); k = strndup((const char *)hp, hl); } else if (hf == 2) { free(val); val = strndup((const char *)hp, hl); } }
            if (k && val) cJSON_AddStringToObject(h->headers, k, val);
            free(k); free(val); break;
        }
        case 6: h->use_xfer = v != 0; break;
        }
    }
    if (!h->url) { hreq_free(h); return NULL; }
    return h;
}

/* ---------------------------------------------------------------- HTTP execution */
typedef struct { uint8_t *d; size_t n; bool overflow; cJSON *hdrs; } resp_t;

static esp_err_t http_ev(esp_http_client_event_t *e)
{
    resp_t *r = e->user_data;
    if (e->event_id == HTTP_EVENT_ON_HEADER) {
        char k[64]; strlcpy(k, e->header_key, sizeof k); for (char *c = k; *c; c++) if (*c >= 'A' && *c <= 'Z') *c += 32;
        cJSON_DeleteItemFromObject(r->hdrs, k);
        cJSON_AddStringToObject(r->hdrs, k, e->header_value);
    } else if (e->event_id == HTTP_EVENT_ON_DATA && !r->overflow) {
        if (r->n + e->data_len > MAX_BODY) { r->overflow = true; return ESP_OK; }
        uint8_t *x = realloc(r->d, r->n + e->data_len + 1);
        if (!x) { r->overflow = true; return ESP_OK; }
        r->d = x; memcpy(r->d + r->n, e->data, e->data_len); r->n += e->data_len; r->d[r->n] = 0;
    }
    return ESP_OK;
}

/* returns proto Status (100 OK, 200 timeout, 300 too large, 400 data failure, 0 unknown) */
static int run_http(hreq_t *h, int *http_status, resp_t *out)
{
    *http_status = 0;
    wifi_info_t w; wifi_mgr_info(&w);
    if (w.sta != WIFI_ST_CONNECTED) { printf("PBHTTP no network\n"); return 200; }
    char *url = strdup(h->url);
    if (!url) return 0;
    esp_http_client_config_t c = { .url = url, .event_handler = http_ev, .user_data = out, .timeout_ms = 15000,
                                   .buffer_size = 1536, .buffer_size_tx = 1024, .crt_bundle_attach = esp_crt_bundle_attach, .keep_alive_enable = false };
    esp_http_client_handle_t cl = esp_http_client_init(&c);
    if (!cl) { free(url); return 0; }
    static const esp_http_client_method_t M[] = { HTTP_METHOD_GET, HTTP_METHOD_GET, HTTP_METHOD_PUT, HTTP_METHOD_POST, HTTP_METHOD_DELETE, HTTP_METHOD_PATCH, HTTP_METHOD_HEAD };
    esp_http_client_set_method(cl, M[h->method >= 0 && h->method <= 6 ? h->method : 1]);
    for (const cJSON *it = h->headers->child; it; it = it->next) if (cJSON_IsString(it)) esp_http_client_set_header(cl, it->string, it->valuestring);
    if (h->body_len) esp_http_client_set_post_field(cl, (const char *)h->body, h->body_len);
    int64_t t0 = esp_timer_get_time();
    esp_err_t e = esp_http_client_perform(cl);
    *http_status = esp_http_client_get_status_code(cl);
    printf("PBHTTP %s %s -> err=%s http=%d bytes=%u %lldms heap=%lu\n", h->method == 3 ? "POST" : h->method == 1 ? "GET" : "REQ", url, esp_err_to_name(e), *http_status,
           (unsigned)out->n, (long long)((esp_timer_get_time() - t0) / 1000), (unsigned long)esp_get_free_heap_size());
    esp_http_client_cleanup(cl); free(url);
    if (e != ESP_OK) { *http_status = 0; return e == ESP_ERR_HTTP_EAGAIN || e == ESP_ERR_TIMEOUT ? 200 : 0; }
    if (out->overflow) return 300;
    return 100;
}

/* ---------------------------------------------------------------- response building */
static uint8_t *wrap_smart(wbuf_t *http_service, size_t *len)   /* Smart{ http_service(2) } */
{
    wbuf_t s = { 0 }; wfield_bytes(&s, 2, http_service->d, http_service->n);
    free(http_service->d); *len = s.n; return s.d;
}

static uint8_t *build_web_response(hreq_t *h, int status, int http_status, resp_t *r, size_t *len)
{
    uint8_t *body = NULL, *hdrs = NULL; size_t body_len = 0, hdrs_len = 0;
    if (status == 100 && h->max_len && r->n > h->max_len) status = 300;
    if (status == 100) {
        cJSON *content = NULL; const cJSON *ct = cJSON_GetObjectItem(r->hdrs, "content-type");
        bool is_json = cJSON_IsString(ct) && strcasestr(ct->valuestring, "application/json");
        if (is_json) { content = r->n ? cJSON_Parse((char *)r->d) : cJSON_CreateNull(); if (!content) { status = 400; } }
        else if (h->resp_type == 0 && r->n) { status = 400; }          /* JSON was requested but we got something else */
        else content = cJSON_CreateString(r->n ? (char *)r->d : "");
        if (content) { body = garmin_json_encode(content, &body_len); cJSON_Delete(content); if (!body) status = 0; }
        if (status == 100 && h->headers_in_resp) hdrs = garmin_json_encode(r->hdrs, &hdrs_len);
    }
    wbuf_t wr = { 0 };
    wfield_var(&wr, 1, status); wfield_var(&wr, 2, status == 100 || status == 400 ? http_status : 0);
    if (status == 100 && body) wfield_bytes(&wr, 3, body, body_len);
    if (hdrs) wfield_bytes(&wr, 4, hdrs, hdrs_len);
    if (status == 100) wfield_var(&wr, 5, 0);
    free(body); free(hdrs);
    wbuf_t hs = { 0 }; wfield_bytes(&hs, 2, wr.d, wr.n); free(wr.d);        /* HttpService.webResponse = 2 */
    return wrap_smart(&hs, len);
}

static uint8_t *build_raw_response(hreq_t *h, int status, int http_status, resp_t *r, size_t *len)
{
    if (status == 100 && h->max_len && r->n > h->max_len) status = 300;
    wbuf_t wr = { 0 };
    wfield_var(&wr, 1, status); wfield_var(&wr, 2, status == 100 ? http_status : 0);
    if (status == 100) {
        if (r->n) wfield_bytes(&wr, 3, r->d, r->n);
        for (const cJSON *it = r->hdrs->child; it; it = it->next) if (cJSON_IsString(it)) {
            wbuf_t hb = { 0 }; wfield_bytes(&hb, 1, it->string, strlen(it->string)); wfield_bytes(&hb, 2, it->valuestring, strlen(it->valuestring));
            wfield_bytes(&wr, 5, hb.d, hb.n); free(hb.d);
        }
    }
    wbuf_t hs = { 0 }; wfield_bytes(&hs, 6, wr.d, wr.n); free(wr.d);        /* HttpService.rawResponse = 6 */
    return wrap_smart(&hs, len);
}

static void http_task(void *arg)
{
    hreq_t *h = arg;
    resp_t r = { .hdrs = cJSON_CreateObject() };
    int http_status = 0, status;
    int64_t t0 = esp_timer_get_time();
    if (!pbhttp_net_lock(30000)) status = 200;
    else { status = run_http(h, &http_status, &r); pbhttp_net_unlock(); }
    log_add(h->url, status, http_status, r.n, (esp_timer_get_time() - t0) / 1000);
    size_t len = 0;
    uint8_t *out = h->raw ? build_raw_response(h, status, http_status, &r, &len) : build_web_response(h, status, http_status, &r, &len);
    printf("PBHTTP response req=%u status=%d http=%d %u bytes\n", h->req, status, http_status, (unsigned)len);
    if (out) gfdi_send_pb_response(h->watch, h->req, out, len);
    free(r.d); cJSON_Delete(r.hdrs); hreq_free(h);
    vTaskDelete(NULL);
}

/* ---------------------------------------------------------------- OAuth */
static struct { bool pending; uint32_t watch; uint16_t req; char app[48]; char url[900]; char keys[4][24]; int nkeys; uint8_t uuid[32]; size_t uuid_len; int64_t ms; } oa;

static void urlenc(wbuf_t *b, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = *s;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') wput(b, &c, 1);
        else { char e[3] = { '%', hex[c >> 4], hex[c & 15] }; wput(b, e, 3); }
    }
}
static void urldec(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '%' && s[1] && s[2]) { char h[3] = { s[1], s[2], 0 }; *o++ = (char)strtol(h, NULL, 16); s += 2; }
        else if (*s == '+') *o++ = ' ';
        else *o++ = *s;
    }
    *o = 0;
}

static void oauth_request(uint32_t watch, uint16_t req, const uint8_t *d, size_t n)
{
    pbr_t r = { d, d + n }; uint32_t f; int wt; uint64_t v; const uint8_t *p; size_t pl;
    char url[300] = ""; cJSON *params = NULL, *keys = NULL;
    memset(&oa, 0, sizeof oa);
    while (pb_next(&r, &f, &wt, &v, &p, &pl)) {
        switch (f) {
        case 1: { size_t l = pl > 299 ? 299 : pl; memcpy(url, p, l); url[l] = 0; break; }                       /* initial_url */
        case 2: cJSON_Delete(params); params = garmin_json_decode(p, pl); break;                              /* initial_url_parameters */
        case 7: cJSON_Delete(keys); keys = garmin_json_decode(p, pl); break;                                  /* result keys */
        case 8: { size_t l = pl > 47 ? 47 : pl; memcpy(oa.app, p, l); oa.app[l] = 0; break; }                    /* app name */
        case 9: oa.uuid_len = pl > sizeof oa.uuid ? sizeof oa.uuid : pl; memcpy(oa.uuid, p, oa.uuid_len); break; /* app uuid */
        }
    }
    wbuf_t u = { 0 }; wput(&u, url, strlen(url));
    if (cJSON_IsObject(params) && params->child) {
        wput(&u, strchr(url, '?') ? "&" : "?", 1);
        for (const cJSON *c = params->child; c; c = c->next) {
            if (c != params->child) wput(&u, "&", 1);
            urlenc(&u, c->string); wput(&u, "=", 1);
            char num[32]; const char *val = num;
            if (cJSON_IsString(c)) val = c->valuestring; else if (cJSON_IsNumber(c)) snprintf(num, sizeof num, "%g", c->valuedouble); else num[0] = 0;
            urlenc(&u, val);
        }
    }
    wput(&u, "", 1);
    strlcpy(oa.url, (char *)u.d, sizeof oa.url); free(u.d);
    if (cJSON_IsArray(keys)) { for (const cJSON *c = keys->child; c && oa.nkeys < 4; c = c->next) if (cJSON_IsString(c)) strlcpy(oa.keys[oa.nkeys++], c->valuestring, 24); }
    else if (cJSON_IsObject(keys)) { for (const cJSON *c = keys->child; c && oa.nkeys < 4; c = c->next) strlcpy(oa.keys[oa.nkeys++], c->string, 24); }
    if (!oa.nkeys) strcpy(oa.keys[oa.nkeys++], "code");
    cJSON_Delete(params); cJSON_Delete(keys);
    oa.watch = watch; oa.req = req; oa.ms = esp_timer_get_time() / 1000; oa.pending = true;
    printf("OAUTH_REQUEST req=%u app=%s keys=%d first=%s url=%s\n", req, oa.app, oa.nkeys, oa.keys[0], oa.url);
}

bool pbhttp_oauth_get(pbh_oauth_t *out)
{
    memset(out, 0, sizeof *out);
    if (!oa.pending) return false;
    out->pending = true; strlcpy(out->app, oa.app, sizeof out->app);
    strlcpy(out->url, oa.url, sizeof out->url);
    for (int i = 0; i < oa.nkeys; i++) { if (i) strlcat(out->keys, ", ", sizeof out->keys); strlcat(out->keys, oa.keys[i], sizeof out->keys); }
    out->age_s = (esp_timer_get_time() / 1000 - oa.ms) / 1000;
    return true;
}

bool pbhttp_oauth_submit(const char *pasted, char *err, size_t el)
{
    if (!oa.pending) { snprintf(err, el, "No sign-in is waiting"); return false; }
    cJSON *res = cJSON_CreateObject();
    char *copy = strdup(pasted); if (!copy) { snprintf(err, el, "out of memory"); cJSON_Delete(res); return false; }
    char *q = strchr(copy, '?'); char *h = strchr(copy, '#');
    char *query = q ? q + 1 : (h ? h + 1 : (strchr(copy, '=') ? copy : NULL));
    if (query) {
        for (char *tok = strtok(query, "&#"); tok; tok = strtok(NULL, "&#")) {
            char *eq = strchr(tok, '='); if (!eq) continue; *eq = 0; urldec(tok); urldec(eq + 1);
            for (int i = 0; i < oa.nkeys; i++) if (!strcmp(tok, oa.keys[i])) { cJSON_DeleteItemFromObject(res, tok); cJSON_AddStringToObject(res, tok, eq + 1); }
        }
    } else { urldec(copy); cJSON_AddStringToObject(res, oa.keys[0], copy); }   /* bare value: first key */
    free(copy);
    if (!res->child) { snprintf(err, el, "Could not find %s in what you pasted", oa.keys[0]); cJSON_Delete(res); return false; }
    size_t dl; uint8_t *data = garmin_json_encode(res, &dl); cJSON_Delete(res);
    if (!data) { snprintf(err, el, "encode failed"); return false; }
    wbuf_t resp = { 0 };
    wfield_var(&resp, 1, 1);                               /* status OK */
    wfield_var(&resp, 2, 200);
    wfield_bytes(&resp, 3, oa.uuid, oa.uuid_len);
    wfield_bytes(&resp, 4, data, dl); free(data);
    wbuf_t hs = { 0 }; wfield_bytes(&hs, 8, resp.d, resp.n); free(resp.d);          /* HttpService.connect_iq_oauth_response */
    size_t len; uint8_t *out = wrap_smart(&hs, &len);
    printf("OAUTH_RESPONSE req=%u %u bytes\n", oa.req, (unsigned)len);
    gfdi_send_pb_response(oa.watch, oa.req, out, len);
    oa.pending = false;
    return true;
}

void pbhttp_handle(uint32_t watch, uint16_t req, const uint8_t *smart, size_t len)
{
    pbr_t r = { smart, smart + len }; uint32_t f; int wt; uint64_t v; const uint8_t *p; size_t pl;
    while (pb_next(&r, &f, &wt, &v, &p, &pl)) {
        if (f != 2 || wt != 2) continue;                       /* Smart.http_service */
        pbr_t hr = { p, p + pl }; uint32_t hf; int hw; uint64_t hv; const uint8_t *hp; size_t hl;
        while (pb_next(&hr, &hf, &hw, &hv, &hp, &hl)) {
            hreq_t *h = NULL;
            if (hf == 1) h = parse_web(req, hp, hl);
            else if (hf == 5) h = parse_raw(req, hp, hl);
            else if (hf == 7) { oauth_request(watch, req, hp, hl); return; }
            else if (hf == 9) { printf("OAUTH_COMPLETE_REQUEST req=%u %u bytes\n", req, (unsigned)hl); continue; }
            else if (hf == 11) { printf("PBHTTP showURL ignored\n"); continue; }
            else continue;
            if (!h) { printf("PBHTTP bad request\n"); return; }
            h->watch = watch;
            printf("PBHTTP req=%u %s method=%d url=%s hdrs=%d body=%u max=%u\n", req, h->raw ? "raw" : "web", h->method, h->url, cJSON_GetArraySize(h->headers), (unsigned)h->body_len, (unsigned)h->max_len);
            if (xTaskCreate(http_task, "http", 10240, h, 4, NULL) != pdPASS) { printf("PBHTTP no memory for task\n"); hreq_free(h); }
            return;
        }
    }
}

/* ---------------------------------------------------------------- init */
typedef struct { char url[200], body[64]; } answer_t;
static void answer_task(void *arg)
{
    answer_t *a = arg;
    for (int wait = 2; wait <= 60; wait *= 3) {
        esp_http_client_config_t c = { .url = a->url, .method = HTTP_METHOD_POST, .timeout_ms = 8000, .crt_bundle_attach = esp_crt_bundle_attach };
        esp_http_client_handle_t cl = esp_http_client_init(&c);
        int status = 0;
        if (cl) {
            esp_http_client_set_header(cl, "Content-Type", "application/json");
            esp_http_client_set_post_field(cl, a->body, strlen(a->body));
            if (esp_http_client_perform(cl) == ESP_OK) status = esp_http_client_get_status_code(cl);
            esp_http_client_cleanup(cl);
        }
        printf("NOTIFY answer %s http=%d\n", a->body, status);
        if (status >= 200 && status < 500) break;       /* it arrived, or it never will */
        vTaskDelay(pdMS_TO_TICKS(wait * 1000));
    }
    free(a);
    vTaskDelete(NULL);
}
void pbhttp_answer(const char *url, uint32_t watch, uint32_t id, const char *answer)
{
    answer_t *a = calloc(1, sizeof *a);
    if (!a) return;
    strlcpy(a->url, url, sizeof a->url);
    snprintf(a->body, sizeof a->body, "{\"id\":%lu,\"watch\":%lu,\"answer\":\"%s\"}", (unsigned long)id, (unsigned long)watch, answer);
    if (xTaskCreate(answer_task, "answer", 8192, a, 4, NULL) != pdPASS) free(a);
}

void pbhttp_load(void)
{
    if (!busy) busy = xSemaphoreCreateMutex();
}
/* A handshake that runs out of memory fails in odd ways, such as a certificate that does not verify, and starves Wi-Fi and
 * Bluetooth meanwhile. So it does not begin without: */
#define TLS_FREE  (48 * 1024)
#define TLS_BLOCK (17 * 1024)           /* the largest record there can be, in one piece */
bool pbhttp_net_lock(uint32_t timeout_ms)
{
    int64_t until = esp_timer_get_time() + timeout_ms * 1000LL;
    if (xSemaphoreTake(busy, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) return false;
    while (heap_caps_get_free_size(MALLOC_CAP_8BIT) < TLS_FREE || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < TLS_BLOCK) {
        if (esp_timer_get_time() >= until) {
            printf("NET postponed: heap=%u block=%u\n", (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
            xSemaphoreGive(busy);
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    return true;
}
void pbhttp_net_unlock(void) { xSemaphoreGive(busy); }

/* Self test: build the protobuf a watch would send for a JSON GET and run it through the real pipeline.
 * Requests with id >= 0xFF00 are not sent to the watch; the encoded response is printed instead (see main.c). */
void pbhttp_selftest(const char *url, bool post)
{
    cJSON *h = cJSON_CreateObject(); cJSON_AddStringToObject(h, "Accept", "application/json");
    if (post) cJSON_AddStringToObject(h, "Content-Type", "application/json");
    size_t hl; uint8_t *hb = garmin_json_encode(h, &hl); cJSON_Delete(h);
    wbuf_t wr = { 0 };
    wfield_bytes(&wr, 1, url, strlen(url)); wfield_var(&wr, 2, post ? 3 : 1); wfield_bytes(&wr, 3, hb, hl); free(hb);
    if (post) { cJSON *b = cJSON_Parse("{\"hello\":\"world\",\"n\":5}"); size_t bl; uint8_t *bb = garmin_json_encode(b, &bl); cJSON_Delete(b); wfield_bytes(&wr, 4, bb, bl); free(bb); }
    wfield_var(&wr, 5, 8192); wfield_var(&wr, 8, 0);
    wbuf_t hs = { 0 }; wfield_bytes(&hs, 1, wr.d, wr.n); free(wr.d);
    wbuf_t sm = { 0 }; wfield_bytes(&sm, 2, hs.d, hs.n); free(hs.d);
    pbhttp_handle(0, 0xFF01, sm.d, sm.n); free(sm.d);
}
