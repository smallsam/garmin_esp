/* ESP32 <-> Garmin Forerunner (935, 55) bridge: BLE central, Multi-Link GFDI, activity file sync.
 * Protocol knowledge derived from Gadgetbridge (AGPL-3.0). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <dirent.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "driver/uart.h"
#include "mbedtls/base64.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "gfdi.h"
#include "fit.h"
#include "app.h"
#include "wifi_mgr.h"
#include "webui.h"
#include "pbhttp.h"
#include "notify.h"
#include "ota.h"
#include "netlog.h"
#include "esp_heap_caps.h"
#include "watches.h"
#include "webhook.h"
#include "sent.h"

#define TAG "gc"
void ble_store_config_init(void);

/* ---------------------------------------------------------------- config */
static ble_addr_t target;            /* watch to bond with; set from the web UI / NVS */
static bool have_target;
static char target_str[18] = "";
static bool need_pin;
static uint32_t last_sync_unix;
typedef struct { ble_addr_t a; char name[24]; int8_t rssi; int64_t seen_ms; bool garmin; } near_t;
static near_t near_[8];
static volatile uint32_t disc_count;
static uint32_t unix_now(void);
static uint32_t tz_offset;
static void rescan(void);
static void pbtx_on_status(const uint8_t *q, size_t qn);
static int64_t last_rescan_ms;
static const uint8_t CAPS[15] = {0xff,0xff,0x3f,0xef,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff,0x00,0x03};
#define ML_CLIENT_ID 2ULL
#define SVC_GFDI 1
#define SVC_LIVE_HR 6
#define SVC_LIVE_STEPS 7
#define LIVE_MS 20000                 /* how long to wait for them after a sync */
#define FSZ_MAX 2048
static bool cfg_archive = false;     /* mark files archived on the watch after a verified download */
static bool cfg_auto_dump = true;    /* dump new files over serial as base64 */
static bool cfg_legacy = false;      /* accept/decline on the watch, if it does not show named buttons */
static bool cfg_auto_update = true;  /* install compatible firmware releases unattended */
static bool cfg_net_debug = false;   /* log and console over Wi-Fi: there is no login */
static bool cfg_health = true;       /* pull monitoring files for steps and heart rate */
static bool cfg_all_types = false;   /* also pull sleep and the like; monitoring files go by cfg_health alone */
#define AUTO_SYNC_PERIOD_MS (10 * 60 * 1000)
#define RETRY_SYNC_MS (60 * 1000)     /* after a sync that failed */
static int64_t auto_sync_at;         /* ms timestamp; 0 = none scheduled */
static bool resync_pending;

static void cfg_load(void)
{
    nvs_handle_t h; uint8_t v;
    if (nvs_open("cfg", NVS_READONLY, &h) != ESP_OK) return;
    if (nvs_get_u8(h, "archive", &v) == ESP_OK) cfg_archive = v;
    if (nvs_get_u8(h, "alltypes", &v) == ESP_OK) cfg_all_types = v;
    if (nvs_get_u8(h, "autodump", &v) == ESP_OK) cfg_auto_dump = v;
    if (nvs_get_u8(h, "legacy", &v) == ESP_OK) cfg_legacy = v;
    if (nvs_get_u8(h, "autoupdate", &v) == ESP_OK) cfg_auto_update = v;
    if (nvs_get_u8(h, "health", &v) == ESP_OK) cfg_health = v;
    if (nvs_get_u8(h, "netdebug", &v) == ESP_OK) cfg_net_debug = v;
    size_t l = sizeof target_str;
    if (nvs_get_str(h, "target", target_str, &l) != ESP_OK) target_str[0] = 0;
    uint32_t tz; if (nvs_get_u32(h, "tz", &tz) == ESP_OK) tz_offset = tz;
    nvs_close(h);
}
static bool parse_addr(const char *s, ble_addr_t *a)
{
    unsigned b[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return false;
    for (int i = 0; i < 6; i++) a->val[5 - i] = b[i];
    a->type = BLE_ADDR_RANDOM;
    return true;
}
static void cfg_save_str(const char *key, const char *v)
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, key, v); nvs_commit(h); nvs_close(h);
}
static void cfg_save_u32(const char *key, uint32_t v)
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, key, v); nvs_commit(h); nvs_close(h);
}
static void cfg_save(const char *key, bool val)
{
    nvs_handle_t h;
    if (nvs_open("cfg", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, key, val); nvs_commit(h); nvs_close(h);
}

/* ---------------------------------------------------------------- state */
static uint8_t own_addr_type;
static uint16_t conn_h = BLE_HS_CONN_HANDLE_NONE;
static uint16_t mtu = 23;
static uint16_t h_rx, h_tx;           /* ML notify / write value handles */
static int gfdi_handle = -1;
static bool init_done;

typedef enum { EV_NOTIFY, EV_LINK_UP, EV_DISC, EV_CMD, EV_PBTX, EV_TELL, EV_UNTELL } ev_kind_t;
typedef struct { uint8_t kind; uint16_t len; uint8_t d[512]; } ev_t;
static QueueHandle_t evq;

static int64_t time_base_us;
static uint32_t time_base_unix;
static bool time_set;

/* ---------------------------------------------------------------- BLE write */
static void ml_write(const uint8_t *data, size_t n)
{
    for (int tries = 0; tries < 200; tries++) {
        int rc = ble_gattc_write_no_rsp_flat(conn_h, h_tx, data, n);
        if (rc == 0) return;
        if (rc == BLE_HS_ENOMEM || rc == BLE_HS_EBUSY) { vTaskDelay(pdMS_TO_TICKS(5)); continue; }
        printf("ml_write rc=%d\n", rc);
        return;
    }
    printf("ml_write gave up\n");
}

static void send_ml_ctl(uint8_t type, uint16_t svc, int arg, bool has_arg)
{
    uint8_t b[13] = {0, type};
    for (int i = 0; i < 8; i++) b[2 + i] = (ML_CLIENT_ID >> (8 * i)) & 0xff;
    if (type == 0 || type == 2) { b[10] = svc & 0xff; b[11] = svc >> 8; b[12] = has_arg ? arg : 0; }
    ml_write(b, 13);
}

static void send_gfdi(const uint8_t *frame, size_t n)
{
    static uint8_t enc[1400];
    if (gfdi_handle < 0 || n > 600) return;
    size_t en = gfdi_cobs_encode(frame, n, enc);
    size_t chunk = mtu - 3 - 1;
    for (size_t off = 0; off < en; off += chunk) {
        uint8_t pkt[520];
        size_t c = en - off < chunk ? en - off : chunk;
        pkt[0] = gfdi_handle;
        memcpy(pkt + 1, enc + off, c);
        ml_write(pkt, c + 1);
    }
}

static void send_ack(uint16_t orig, uint8_t status)
{
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, orig); gfdi_put8(&m, status);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void send_sysevent(uint8_t ev)
{
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SYSTEM_EVENT);
    gfdi_put8(&m, ev); gfdi_put8(&m, 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

/* ---------------------------------------------------------------- storage */
static void storage_init(void)
{
    esp_vfs_spiffs_conf_t c = { .base_path = "/spiffs", .partition_label = "storage", .max_files = 6, .format_if_mount_failed = true };
    esp_err_t r = esp_vfs_spiffs_register(&c);
    size_t total = 0, used = 0;
    if (r == ESP_OK) esp_spiffs_info("storage", &total, &used);
    unlink("/spiffs/PART");                     /* left by a power cut */
    printf("STORAGE mount=%s total=%u used=%u\n", esp_err_to_name(r), (unsigned)total, (unsigned)used);
}

static void dump_file(const char *name)
{
    char path[64]; snprintf(path, sizeof path, "/spiffs/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("dump: cannot open %s\n", name); return; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    printf("FILEBEGIN %s %ld\n", name, sz);
    netlog_mute(true);
    uint8_t in[96]; unsigned char out[140]; uint16_t crc = 0; size_t n;
    while ((n = fread(in, 1, sizeof in, f)) > 0) {
        size_t ol; mbedtls_base64_encode(out, sizeof out - 1, &ol, in, n); out[ol] = 0;
        crc = gfdi_crc(crc, in, n);
        printf("FB64 %s\n", out);
    }
    fclose(f);
    netlog_mute(false);
    printf("FILEEND %s crc=%04x\n", name, crc);
}

/* pull-based chunk read so the host can verify and retry: FDATA <name> <off> <len> <crc16> <b64> */
static void get_chunk(const char *args)
{
    char name[40]; unsigned off = 0, len = 0;
    if (sscanf(args, "%39s %u %u", name, &off, &len) != 3 || len == 0 || len > 192) { printf("FDATA_ERR bad args\n"); return; }
    char path[64]; snprintf(path, sizeof path, "/spiffs/%s", name);
    FILE *f = fopen(path, "rb");
    if (!f) { printf("FDATA_ERR %s nofile\n", name); return; }
    uint8_t in[192]; unsigned char out[280]; size_t ol = 0;
    fseek(f, off, SEEK_SET); size_t n = fread(in, 1, len, f); fclose(f);
    mbedtls_base64_encode(out, sizeof out - 1, &ol, in, n); out[ol] = 0;
    printf("FDATA %s %u %u %04x %s\n", name, off, (unsigned)n, gfdi_crc(0, in, n), out);
}

static void list_files(void)
{
    DIR *d = opendir("/spiffs");
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char p[300]; struct stat st; snprintf(p, sizeof p, "/spiffs/%s", e->d_name);
        if (stat(p, &st) == 0) printf("FILE %s %ld\n", e->d_name, (long)st.st_size);
    }
    if (d) closedir(d);
    printf("LS_DONE\n");
}

static void remove_files(const char *which)
{
    char names[32][40]; int n, total = 0;
    do {
        DIR *d = opendir("/spiffs"); struct dirent *e; int gone = 0; n = 0;
        while (d && n < 32 && (e = readdir(d))) if ((!strcmp(which, "all") && strcmp(e->d_name, SENT_FILE)) || !strcmp(which, e->d_name)) strlcpy(names[n++], e->d_name, 40);
        if (d) closedir(d);
        for (int i = 0; i < n; i++) { char p[64]; snprintf(p, sizeof p, "/spiffs/%s", names[i]); gone += unlink(p) == 0; }
        total += gone;
        if (!gone) break;
    } while (n == 32);
    printf("RM %d files\n", total);
}

/* ---------------------------------------------------------------- file sync */
typedef struct { uint16_t idx; uint8_t dtype, sub; uint32_t size, ts; } entry_t;
static entry_t queue_[128];
static int q_head, q_tail;
static struct {
    bool active, got_resp, is_dir;
    entry_t e;
    uint32_t size, off; uint16_t crc;
    FILE *f; uint8_t *dir; char name[40];
    int64_t last_ms;
} cur;
static bool sync_running;
static int stat_ok, stat_fail, stat_skip;
static uint16_t watch_product;
static uint32_t state_at, state_of;     /* how recent the state was that the webhook got last, and of which watch */
static uint32_t watch_serial;   /* unit id of the connected watch, 0 until it has introduced itself */

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static bool wanted(uint8_t dtype, uint8_t sub)
{
    if (dtype != 128) return false;
    if (sub == 4) return true;                     /* activity */
    if (sub == 32) return cfg_health;              /* monitoring */
    return cfg_all_types && (sub == 49 || sub == 44 || sub == 41 || sub == 28 || sub == 15 || sub == 38);
}

static void entry_name(const entry_t *e, char *out, size_t n)
{
    char t = e->sub == 4 ? 'a' : e->sub == 32 ? 'm' : e->sub == 49 ? 's' : 'f';
    snprintf(out, n, "%c_%08lx_%04x.fit", t, (unsigned long)e->ts, e->idx);
    /* two watches can use the same time and index: leave the other one's file alone */
    char path[64]; snprintf(path, sizeof path, "/spiffs/%s", out);
    fit_id_t id;
    if (watch_serial && fit_read_id(path, &id) && id.serial != watch_serial)
        snprintf(out, n, "%c_%08lx_%04x_%08lx.fit", t, (unsigned long)e->ts, e->idx, (unsigned long)watch_serial);
}

static long stored_size(const entry_t *e)       /* -1: not here */
{
    char name[40], path[64]; struct stat st;
    entry_name(e, name, sizeof name); snprintf(path, sizeof path, "/spiffs/%s", name);
    return stat(path, &st) == 0 ? (long)st.st_size : -1;
}
static bool have_file(const entry_t *e) { return stored_size(e) == (long)e->size; }
/* A file is downloaded under this name, and only takes its place, and that of a damaged one, when it is complete. */
#define PART_FILE "/spiffs/PART"
/* What is in the flash has to be what came from the watch: the CRC of the transfer says nothing about the writing. */
static bool stored_well(const char *path, uint32_t size, uint16_t crc)
{
    FILE *f = fopen(path, "rb"); uint8_t b[256]; size_t n; uint32_t total = 0; uint16_t c = 0;
    if (!f) return false;
    while ((n = fread(b, 1, sizeof b, f)) > 0) { c = gfdi_crc(c, b, n); total += n; }
    fclose(f);
    return total == size && c == crc;
}

static void download_next(void);

/* A new file is stored: take in what it measures, and tell the webhooks. */
static void on_new_file(const char *name, const entry_t *e)
{
    char path[64]; snprintf(path, sizeof path, "/spiffs/%s", name);
    fit_id_t id; if (!fit_read_id(path, &id)) { printf("FIT %s has no serial number\n", name); return; }
    watch_t w = { 0 }; health_found_t found;
    if (!watches_get(id.serial, &w)) { w.serial = id.serial; w.tz_min = (int32_t)tz_offset / 60; }
    if (id.product) w.product = id.product;
    uint32_t walk = w.walk, run = w.run; int32_t day = w.day;
    bool ok = (e->sub == 4 || e->sub == 32) && health_ingest(path, &w, &found);
    watches_put(&w);
    hook_file(id.serial, name);
    /* each sync cuts a new monitoring file, which begins with the count so far: that alone is no news */
    if (ok && e->sub == 32 && (found.hr || (found.steps && (w.walk != walk || w.run != run || w.day != day)))) hook_history(id.serial, name);
}

/* When the storage gets full, the oldest files of any kind go, but only what a webhook has received. What was never sent, or before this was recorded, is sent first and can go the next time. */
/* SPIFFS needs a lot of free space to work in. In a simulation with the contents of a real device it refused nearly all new
 * files from 73% on, whereas with these limits it took 5000 in a row, also when it was jammed before. */
#define ROOM_FROM 55                    /* percent used */
#define ROOM_TO   45
#define ROOM_MAX  65                    /* no more downloads from here on */
static unsigned used_percent(uint32_t more) { size_t total = 0, used = 0; return esp_spiffs_info("storage", &total, &used) == ESP_OK && total ? (used + more) / (total / 100) : 100; }
static void make_room(uint32_t need)
{
    size_t total = 0, used = 0; if (esp_spiffs_info("storage", &total, &used) != ESP_OK || used_percent(need) < ROOM_FROM) return;
    char last[16] = ""; int gone = 0, queued = 0;
    for (int i = 0; i < 300 && used > total / 100 * ROOM_TO; i++) {
        DIR *d = opendir("/spiffs"); struct dirent *e; char name[40] = "";
        while (d && (e = readdir(d)))           /* the next one by time; the letter is left out of that */
            if (e->d_name[0] && e->d_name[1] == '_' && strlen(e->d_name) < sizeof name && strncmp(e->d_name + 2, last, 13) > 0 && (!name[0] || strncmp(e->d_name + 2, name + 2, 13) < 0)) strlcpy(name, e->d_name, sizeof name);
        if (d) closedir(d);
        if (!name[0]) break;
        strlcpy(last, name + 2, 14);            /* "45974fd2_008f": the index tells the two kinds of one time apart */
        char p[64]; snprintf(p, sizeof p, "/spiffs/%s", name);
        fit_id_t id; struct stat st;
        if (stat(p, &st) || !fit_read_id(p, &id) || hook_waiting(name)) continue;
        if (!sent_has(id.serial, name, st.st_size)) { if (queued < 10) { hook_file(id.serial, name); queued++; } continue; }
        if (unlink(p) == 0) { gone++; printf("ROOM %s deleted, the webhook has it\n", name); }
        esp_spiffs_info("storage", &total, &used);
        vTaskDelay(1);
    }
    printf("ROOM %d deleted, %d sent first, %u%% used\n", gone, queued, (unsigned)(used * 100 / total));
}

/* First start with this firmware: learn from the files that are already here. */
static void learn_stored(void)
{
    watch_t have[WATCHES_MAX];
    if (watches_list(have)) return;
    DIR *d = opendir("/spiffs"); struct dirent *e;
    while (d && (e = readdir(d))) {
        char p[300]; snprintf(p, sizeof p, "/spiffs/%s", e->d_name);
        fit_id_t id; watch_t w = { 0 }; health_found_t found;
        if (!fit_read_id(p, &id)) continue;
        if (!watches_get(id.serial, &w)) { w.serial = id.serial; w.product = id.product; w.tz_min = (int32_t)tz_offset / 60; }
        if (e->d_name[0] == 'm' || e->d_name[0] == 'a') health_ingest(p, &w, &found);
        watches_put(&w);
    }
    if (d) closedir(d);
}

/* After each sync the watch is asked for today's steps and the heart rate of this moment: monitoring files lag behind, and
 * some days there are none. The two services are closed again at once, as the watch would go on measuring. */
static struct { bool active; int64_t until; int h_hr, h_steps; int64_t steps; uint8_t hr; } live;

static void send_state(const watch_t *w)
{
    uint32_t at = w->steps_at > w->hr_at ? w->steps_at : w->hr_at;
    if (at != state_at || w->serial != state_of) hook_state(w->serial);
    state_at = at; state_of = w->serial;
}
static void live_start(void)
{
    if (live.active) return;
    memset(&live, 0, sizeof live); live.active = true; live.steps = -1; live.until = now_ms() + LIVE_MS;
    send_ml_ctl(0, SVC_LIVE_STEPS, 0, true); send_ml_ctl(0, SVC_LIVE_HR, 0, true);
}
static void live_finish(void)
{
    if (!live.active) return;
    live.active = false;
    printf("LIVE steps=%ld hr=%u\n", (long)live.steps, live.hr);
    if (conn_h != BLE_HS_CONN_HANDLE_NONE) {
        if (live.h_steps) send_ml_ctl(2, SVC_LIVE_STEPS, live.h_steps, true);
        if (live.h_hr) send_ml_ctl(2, SVC_LIVE_HR, live.h_hr, true);
    }
    watch_t w;
    if (!watches_get(watch_serial, &w)) return;
    if (time_set && (live.steps >= 0 || live.hr)) { w.tz_min = (int32_t)tz_offset / 60; health_live(&w, unix_now(), live.steps, live.hr); watches_put(&w); }
    send_state(&w);
}
static void live_registered(uint16_t svc, uint8_t status, uint8_t h)
{
    if (status) return;
    if (!live.active) { send_ml_ctl(2, svc, h, true); return; }     /* too late */
    if (svc == SVC_LIVE_STEPS) live.h_steps = h; else live.h_hr = h;
}
static bool live_data(const uint8_t *d, size_t n)
{
    if (!live.active || !d[0]) return false;
    if (d[0] == live.h_steps) { if (n >= 5) live.steps = rd32(d + 1); }
    else if (d[0] == live.h_hr) { if (n >= 3 && d[2] && d[2] != 0xff) live.hr = d[2]; }
    else return false;
    if (live.steps >= 0 && live.hr) live_finish();
    return true;
}

static void sync_finish(const char *why)
{
    if (cur.f) { fclose(cur.f); cur.f = NULL; }
    free(cur.dir); cur.dir = NULL; cur.active = false;
    if (sync_running) {
        sync_running = false;
        bool done = !strcmp(why, "done");
        printf("SYNC_END %s ok=%d fail=%d skip=%d\n", why, stat_ok, stat_fail, stat_skip);
        send_sysevent(SYSEV_SYNC_COMPLETE);
        if (done) last_sync_unix = time_set ? unix_now() : 0;
        if (watch_serial && done) {
            watch_t w = { 0 };
            if (!watches_get(watch_serial, &w)) { w.serial = watch_serial; w.tz_min = (int32_t)tz_offset / 60; }
            if (watch_product) w.product = watch_product;
            if (time_set) w.last_sync = last_sync_unix;
            watches_put(&w);
            if (cfg_health) live_start(); else send_state(&w);     /* live_finish sends the state too */
            make_room(0);
        }
        auto_sync_at = now_ms() + (resync_pending ? 1000 : done ? AUTO_SYNC_PERIOD_MS : RETRY_SYNC_MS);
        resync_pending = false;
    }
}

enum { TR_OK, TR_RESEND, TR_ABORT, TR_CRC, TR_OFFSET };     /* our answer to a chunk */
static uint32_t finished;               /* size of the transfer that was completed last: its last chunk may come again */
static void transfer_ack(uint8_t status, uint32_t off)
{
    uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_FILE_TRANSFER_DATA); gfdi_put8(&m, ST_ACK); gfdi_put8(&m, status); gfdi_put32(&m, off);
    send_gfdi(b, gfdi_msg_finish(&m));
}
static void request_download(uint16_t idx)
{
    uint8_t b[32]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_DOWNLOAD_REQUEST);
    gfdi_put16(&m, idx); gfdi_put32(&m, 0); gfdi_put8(&m, 1 /* NEW */); gfdi_put16(&m, 0); gfdi_put32(&m, 0); gfdi_put8(&m, 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void file_done(bool ok)
{
    if (cur.f) { fclose(cur.f); cur.f = NULL; }
    if (cur.is_dir && !ok) { stat_fail++; sync_finish("no directory"); return; }
    if (!cur.is_dir) {
        char path[64]; snprintf(path, sizeof path, "/spiffs/%s", cur.name);
        if (ok && !stored_well(PART_FILE, cur.size, cur.crc)) { ok = false; printf("FILE_BAD %s is not in flash as it was sent\n", cur.name); }
        if (ok) { unlink(path); if (rename(PART_FILE, path)) { ok = false; printf("rename failed %s\n", path); } }
        if (!ok) { unlink(PART_FILE); stat_fail++; printf("FILE_FAIL %s\n", cur.name); }
        else {
            stat_ok++; printf("FILE_OK %s size=%lu crc=%04x\n", cur.name, (unsigned long)cur.size, cur.crc);
            if (cfg_auto_dump) dump_file(cur.name);
            on_new_file(cur.name, &cur.e);
            if (cfg_archive) {
                uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SET_FILE_FLAG);
                gfdi_put16(&m, cur.e.idx); gfdi_put8(&m, 0x10);
                send_gfdi(b, gfdi_msg_finish(&m));
            }
        }
    }
    cur.active = false;
    download_next();
}

static void download_next(void)
{
    while (q_head != q_tail) {
        entry_t e = queue_[q_head++ % 128];
        make_room(e.size);
        if (used_percent(e.size) >= ROOM_MAX) { stat_fail++; sync_finish("no room"); return; }       /* uploads go on between syncs, and make some */
        char name[40]; entry_name(&e, name, sizeof name);
        memset(&cur, 0, sizeof cur);
        cur.active = true; cur.e = e; cur.is_dir = false; strlcpy(cur.name, name, sizeof cur.name); cur.last_ms = now_ms();
        printf("DOWNLOAD idx=%u %s size=%lu\n", e.idx, name, (unsigned long)e.size);
        request_download(e.idx);
        return;
    }
    sync_finish("done");
}

static void start_sync(void)
{
    if (sync_running || !init_done) { printf("sync: %s\n", sync_running ? "already running" : "not initialised"); return; }
    sync_running = true; q_head = q_tail = 0; stat_ok = stat_fail = stat_skip = 0;
    memset(&cur, 0, sizeof cur);
    cur.active = true; cur.is_dir = true; cur.last_ms = now_ms(); strcpy(cur.name, "DIRECTORY");
    printf("SYNC_START\n");
    request_download(0);
}

/* activities first, then by age, so that monitoring files are taken in as they were written */
static int by_age(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if ((x->sub == 4) != (y->sub == 4)) return x->sub == 4 ? -1 : 1;
    return x->ts < y->ts ? -1 : x->ts > y->ts;
}
static void parse_directory(const uint8_t *d, size_t n)
{
    printf("DIRECTORY %u bytes, %u entries\n", (unsigned)n, (unsigned)(n / 16));
    for (size_t i = 0; i + 16 <= n; i += 16) {
        entry_t e = { .idx = rd16(d + i), .dtype = d[i + 2], .sub = d[i + 3], .size = rd32(d + i + 8), .ts = rd32(d + i + 12) };
        uint16_t number = rd16(d + i + 4); uint8_t sflags = d[i + 6], fflags = d[i + 7];
        bool w = wanted(e.dtype, e.sub);
        bool have = w && have_file(&e);
        if (w && !have && stored_size(&e) < 0) { char name[40]; entry_name(&e, name, sizeof name); have = sent_has(watch_serial, name, e.size); }     /* deleted to make room */
        if (!w || have) netlog_mute(true);          /* the whole list would push everything else out of the log */
        printf("DIRENT idx=%u type=%u/%u num=%u sflags=0x%02x fflags=0x%02x size=%lu ts=%lu%s\n", e.idx, e.dtype, e.sub, number, sflags, fflags,
               (unsigned long)e.size, (unsigned long)e.ts, w ? " *" : "");
        netlog_mute(false);
        if (have) { stat_skip++; w = false; }
        if (w && q_tail - q_head < 128) queue_[q_tail++ % 128] = e;
        else if (w) resync_pending = true;       /* the rest in another run */
    }
    qsort(queue_, q_tail, sizeof *queue_, by_age);              /* q_head is 0 here */
}

static void on_download_response(const uint8_t *p, size_t n)
{
    /* p: status, dlstatus, size(4) */
    if (!cur.active) return;
    if (n < 2 || p[0] != ST_ACK || p[1] != 0 || n < 6) {
        printf("DOWNLOAD_REFUSED %s status=%d dl=%d\n", cur.name, n ? p[0] : -1, n > 1 ? p[1] : -1);
        /* 1 and 2 are about this file. Anything else would be the same for the next: the watch is still busy with an earlier one */
        if (n > 1 && (p[1] == 1 || p[1] == 2)) file_done(false); else { stat_fail++; sync_finish("watch busy"); }
        return;
    }
    cur.size = rd32(p + 2); cur.off = 0; cur.crc = 0; cur.got_resp = true; cur.last_ms = now_ms();
    if (cur.is_dir) { cur.dir = malloc(cur.size ? cur.size : 1); if (!cur.dir) { sync_finish("oom"); return; } }
    else {
        cur.f = fopen(PART_FILE, "wb");
        if (!cur.f) { printf("fopen failed for %s\n", cur.name); transfer_ack(TR_ABORT, 0); file_done(false); return; }
    }
    if (cur.size == 0) {
        if (cur.is_dir) { parse_directory(cur.dir, 0); cur.active = false; free(cur.dir); cur.dir = NULL; download_next(); }
        else file_done(true);
    }
}

static void chunk_ack(uint8_t status) { transfer_ack(status, cur.off); }
static void on_chunk(const uint8_t *p, size_t n)
{
    if (n < 7) return;
    uint16_t crc = rd16(p + 1); uint32_t off = rd32(p + 3); const uint8_t *d = p + 7; size_t dl = n - 7;
    if (!cur.active || !cur.got_resp) {
        /* From a transfer that is over for us. The watch repeats it until it gets an answer, and refuses others until then. */
        bool got_it = finished && off + dl == finished;
        printf("CHUNK stray off=%lu, %s\n", (unsigned long)off, got_it ? "had it" : "abort");
        transfer_ack(got_it ? TR_OK : TR_ABORT, off + (got_it ? dl : 0));
        return;
    }
    uint8_t status = 0; /* transfer status: OK */
    if (off < cur.off && off + dl <= cur.off) {      /* sent again because our answer was late or lost: say where we are */
        printf("CHUNK again off=%lu, have %lu\n", (unsigned long)off, (unsigned long)cur.off);
        cur.last_ms = now_ms(); chunk_ack(0);
        return;
    }
    uint16_t calc = gfdi_crc(cur.crc, d, dl);
    if (off != cur.off) { printf("CHUNK offset mismatch got=%lu want=%lu\n", (unsigned long)off, (unsigned long)cur.off); status = TR_OFFSET; }
    else if (calc != crc) { printf("CHUNK crc mismatch off=%lu got=%04x calc=%04x\n", (unsigned long)off, crc, calc); status = TR_CRC; }
    else if (cur.off + dl > cur.size) { printf("CHUNK overflows file\n"); status = TR_ABORT; }
    if (status) { chunk_ack(status); file_done(false); return; }
    cur.crc = calc;
    if (cur.is_dir) memcpy(cur.dir + cur.off, d, dl);
    else if (fwrite(d, 1, dl, cur.f) != dl) { printf("fwrite failed (storage full?)\n"); status = TR_ABORT; }
    cur.off += dl; cur.last_ms = now_ms();
    chunk_ack(status);
    if (status) { file_done(false); return; }
    if (cur.off >= cur.size) {
        finished = cur.size;
        if (cur.is_dir) { parse_directory(cur.dir, cur.size); free(cur.dir); cur.dir = NULL; cur.active = false; download_next(); }
        else file_done(true);
    }
}

/* ---------------------------------------------------------------- GFDI dispatch */
static uint32_t unix_now(void)
{
    return time_base_unix + (uint32_t)((esp_timer_get_time() - time_base_us) / 1000000);
}

static void send_device_info_reply(uint16_t incoming_proto)
{
    uint8_t b[160]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_DEVICE_INFORMATION); gfdi_put8(&m, ST_ACK);
    gfdi_put16(&m, 150); gfdi_put16(&m, 0xffff); gfdi_put32(&m, 0xffffffff);
    gfdi_put16(&m, 7791); gfdi_put16(&m, 0xffff);
    gfdi_putstr(&m, "esp-garmin"); gfdi_putstr(&m, "Espressif"); gfdi_putstr(&m, "esp32");
    gfdi_put8(&m, incoming_proto / 100 == 1 ? 1 : 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void after_init(void)
{
    if (init_done) return;
    init_done = true;
    printf("INIT_DONE\n");
    auto_sync_at = now_ms() + 3000;
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SUPPORTED_FILE_TYPES);
    send_gfdi(b, gfdi_msg_finish(&m));
    send_sysevent(SYSEV_SYNC_READY);
}

static void on_response(const uint8_t *p, size_t n)
{
    if (n < 3) return;
    uint16_t orig = rd16(p); const uint8_t *q = p + 2; size_t qn = n - 2;
    switch (orig) {
    case GFDI_DOWNLOAD_REQUEST: on_download_response(q, qn); break;
    case GFDI_SUPPORTED_FILE_TYPES:
        printf("SUPPORTED_TYPES status=%d count=%d\n", q[0], qn > 1 ? q[1] : -1);
        break;
    case GFDI_PROTOBUF_RESPONSE: pbtx_on_status(q, qn); break;
    case GFDI_NOTIFICATION_DATA: notify_on_data_status(q, qn); break;
    case GFDI_SET_FILE_FLAG: printf("SET_FILE_FLAG resp status=%d applied=%d\n", q[0], qn > 1 ? q[1] : -1); break;
    default: printf("RESPONSE to %u status=%d\n", orig, q[0]); break;
    }
}

/* ---------------------------------------------------------------- protobuf transport (GFDI 5043/5044) */
#define PB_MAX 6144
static struct { bool active; uint16_t req; uint32_t total, got; uint8_t *buf; } pbrx;

static void send_pb_status(uint16_t req, uint32_t off)
{
    uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_PROTOBUF_REQUEST); gfdi_put8(&m, ST_ACK); gfdi_put16(&m, req); gfdi_put32(&m, off); gfdi_put8(&m, 0); gfdi_put8(&m, 0);
    send_gfdi(b, gfdi_msg_finish(&m));
}

static void pb_complete(uint16_t req, const uint8_t *d, size_t n)
{
    printf("PB req=%u len=%u\n", req, (unsigned)n);
    netlog_mute(true);                          /* apps put their access tokens in here */
    printf("PB hex=");
    for (size_t i = 0; i < n && i < 480; i++) printf("%02x", d[i]);
    printf("%s\n", n > 480 ? "..." : "");
    netlog_mute(false);
    pbhttp_handle(req, d, n);
}

static void on_protobuf(const uint8_t *p, size_t n)
{
    if (n < 14) { send_ack(GFDI_PROTOBUF_REQUEST, ST_ACK); return; }
    uint16_t req = rd16(p); uint32_t off = rd32(p + 2), total = rd32(p + 6), clen = rd32(p + 10);
    const uint8_t *d = p + 14; if (clen > n - 14) clen = n - 14;
    if (off == 0 && clen == total) { send_ack(GFDI_PROTOBUF_REQUEST, ST_ACK); pb_complete(req, d, clen); return; }
    /* chunked */
    if (off == 0) { free(pbrx.buf); pbrx.buf = total <= PB_MAX ? malloc(total) : NULL; pbrx.active = pbrx.buf != NULL; pbrx.req = req; pbrx.total = total; pbrx.got = 0; }
    if (!pbrx.active || pbrx.req != req || off != pbrx.got || off + clen > pbrx.total) {
        uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
        gfdi_put16(&m, GFDI_PROTOBUF_REQUEST); gfdi_put8(&m, ST_ACK); gfdi_put16(&m, req); gfdi_put32(&m, off); gfdi_put8(&m, 1); gfdi_put8(&m, 102);
        send_gfdi(b, gfdi_msg_finish(&m));
        return;
    }
    memcpy(pbrx.buf + off, d, clen); pbrx.got += clen;
    send_pb_status(req, off);
    if (pbrx.got == pbrx.total) { pb_complete(req, pbrx.buf, pbrx.total); free(pbrx.buf); pbrx.buf = NULL; pbrx.active = false; }
}

/* ---- protobuf responses to the watch: sent in 375-byte chunks, next chunk after the watch's status */
#define PB_CHUNK 375
typedef struct { uint16_t req; uint8_t *buf; uint32_t total; } pbtx_item_t;
static struct { bool active; pbtx_item_t it; uint32_t off; int64_t last_ms; } pbtx;
static pbtx_item_t pbq[4]; static int pbq_n;

static void pbtx_chunk(void)
{
    uint32_t len = pbtx.it.total - pbtx.off; if (len > PB_CHUNK) len = PB_CHUNK;
    uint8_t b[PB_CHUNK + 24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_PROTOBUF_RESPONSE);
    gfdi_put16(&m, pbtx.it.req); gfdi_put32(&m, pbtx.off); gfdi_put32(&m, pbtx.it.total); gfdi_put32(&m, len);
    gfdi_putbytes(&m, pbtx.it.buf + pbtx.off, len);
    pbtx.last_ms = now_ms();
    send_gfdi(b, gfdi_msg_finish(&m));
}
static void pbtx_start_next(void)
{
    if (pbtx.active || pbq_n == 0) return;
    pbtx.it = pbq[0]; memmove(pbq, pbq + 1, (--pbq_n) * sizeof pbq[0]);
    pbtx.active = true; pbtx.off = 0;
    printf("PBTX start req=%u total=%lu\n", pbtx.it.req, (unsigned long)pbtx.it.total);
    pbtx_chunk();
}
static void pbtx_done(const char *why)
{
    printf("PBTX end req=%u %s\n", pbtx.it.req, why);
    free(pbtx.it.buf); pbtx.active = false;
    pbtx_start_next();
}
static void pbtx_on_status(const uint8_t *q, size_t qn)   /* RESPONSE to 5044: status, reqId, offset, chunkStatus, code */
{
    if (qn < 9 || !pbtx.active) return;
    uint16_t req = rd16(q + 1); uint32_t off = rd32(q + 3);
    if (q[0] != ST_ACK || q[7] != 0 || q[8] != 0 || req != pbtx.it.req) { printf("PBTX status problem st=%u chunk=%u code=%u\n", q[0], q[7], q[8]); if (req == pbtx.it.req) pbtx_done("aborted"); return; }
    if (pbtx.it.total <= off + PB_CHUNK) { pbtx_done("complete"); return; }
    pbtx.off = off + PB_CHUNK; pbtx_chunk();
}
/* "Find my watch": it vibrates and sounds until it is told to stop. A notification itself is only as loud as the watch's
 * own settings make it, and has no field to change that. */
#define RING_MS 3000
#define CAP_FIND_MY_WATCH 9
static int64_t ring_until;                 /* ms; 0 = not ringing */
static bool can_ring;
static void send_ring(bool on)
{
    static uint16_t req;
    static const uint8_t start[] = { 0x62, 4, 0x0a, 2, 0x08, RING_MS / 1000 + 2 };     /* stops by itself after that, should the link break */
    static const uint8_t stop[] = { 0x62, 2, 0x1a, 0 };
    size_t n = on ? sizeof start : sizeof stop;
    uint8_t b[40]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_PROTOBUF_REQUEST);
    gfdi_put16(&m, req = (req + 1) & 0x7fff); gfdi_put32(&m, 0); gfdi_put32(&m, n); gfdi_put32(&m, n); gfdi_putbytes(&m, on ? start : stop, n);
    send_gfdi(b, gfdi_msg_finish(&m));
    ring_until = on ? now_ms() + RING_MS : 0;
    printf("RING %s\n", on ? "start" : "stop");
}

void gfdi_send_pb_response(uint16_t req, uint8_t *buf, size_t len)
{
    if (req >= 0xFF00) {                       /* self-test: dump instead of transmitting */
        printf("PBTEST_RESPONSE %u ", (unsigned)len);
        for (size_t i = 0; i < len; i++) printf("%02x", buf[i]);
        printf("\n"); free(buf); return;
    }
    pbtx_item_t it = { req, buf, len };
    ev_t e; e.kind = EV_PBTX; e.len = sizeof it; memcpy(e.d, &it, sizeof it);
    if (xQueueSend(evq, &e, pdMS_TO_TICKS(2000)) != pdTRUE) free(buf);
}

static void on_frame(const uint8_t *frame, size_t len, void *ctx)
{
    const uint8_t *p; size_t n;
    int type = gfdi_parse(frame, len, &p, &n);
    if (type < 0) { printf("GFDI bad frame len=%u\n", (unsigned)len); return; }
    switch (type) {
    case GFDI_RESPONSE: on_response(p, n); break;
    case GFDI_FILE_TRANSFER_DATA: on_chunk(p, n); break;
    case GFDI_DEVICE_INFORMATION: {
        uint16_t proto = n >= 2 ? rd16(p) : 0;
        printf("DEVINFO proto=%u product=%u sw=%u maxpkt=%u\n", proto, n >= 4 ? rd16(p + 2) : 0, n >= 10 ? rd16(p + 8) : 0, n >= 12 ? rd16(p + 10) : 0);
        watch_serial = n >= 8 ? rd32(p + 4) : 0; watch_product = n >= 4 ? rd16(p + 2) : 0;
        printf("DEVINFO unit=%lu\n", (unsigned long)watch_serial);
        notify_set_watch(watch_serial);
        notify_set_max_packet(n >= 12 ? rd16(p + 10) : 0);
        /* then three length-prefixed strings: Bluetooth name, device name, model */
        static const char *const what[] = {"btname", "name", "model"};
        for (size_t i = 0, o = 12; i < 3 && o < n && o + 1 + p[o] <= n; o += 1 + p[o], i++) printf("DEVINFO %s='%.*s'\n", what[i], p[o], (const char *)p + o + 1);
        send_ack(type, ST_ACK);
        send_device_info_reply(proto);
        break;
    }
    case GFDI_CONFIGURATION: {
        printf("CONFIG from watch, %d cap bytes ", n ? p[0] : 0);
        for (size_t i = 1; i < n && i <= p[0]; i++) printf("%02x", p[i]);
        printf("\n");
        can_ring = n > 1 + CAP_FIND_MY_WATCH / 8 && p[0] > CAP_FIND_MY_WATCH / 8 && (p[1 + CAP_FIND_MY_WATCH / 8] >> (CAP_FIND_MY_WATCH % 8) & 1);
        send_ack(type, ST_ACK);
        uint8_t b[40]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_CONFIGURATION);
        gfdi_put8(&m, sizeof CAPS); gfdi_putbytes(&m, CAPS, sizeof CAPS);
        send_gfdi(b, gfdi_msg_finish(&m));
        after_init();
        break;
    }
    case GFDI_CURRENT_TIME_REQUEST: {
        uint32_t ref = n >= 4 ? rd32(p) : 0;
        printf("TIME_REQUEST ref=%lu time_set=%d\n", (unsigned long)ref, time_set);
        if (!time_set) { send_ack(type, ST_UNSUPPORTED); break; }
        uint8_t b[48]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
        gfdi_put16(&m, type); gfdi_put8(&m, ST_ACK); gfdi_put32(&m, ref);
        gfdi_put32(&m, unix_now() - GARMIN_EPOCH); gfdi_put32(&m, tz_offset); gfdi_put32(&m, 0); gfdi_put32(&m, 0);
        send_gfdi(b, gfdi_msg_finish(&m));
        break;
    }
    case GFDI_SYNCHRONIZATION:
        printf("SYNCHRONIZATION from watch\n");
        send_ack(type, ST_ACK);
        start_sync();
        break;
    case GFDI_FILE_AVAILABLE: {
        send_ack(type, ST_ACK);
        if (n >= 16) {
            entry_t e = { .idx = rd16(p), .dtype = p[2], .sub = p[3], .size = rd32(p + 8), .ts = rd32(p + 12) };
            printf("FILE_AVAILABLE idx=%u type=%u/%u size=%lu\n", e.idx, e.dtype, e.sub, (unsigned long)e.size);
            if (wanted(e.dtype, e.sub)) { if (sync_running) resync_pending = true; else auto_sync_at = now_ms() + 1000; }
        }
        break;
    }
    case GFDI_PROTOBUF_REQUEST: on_protobuf(p, n); break;
    case GFDI_PROTOBUF_RESPONSE:            /* to send_ring, the only thing we ask for */
        send_ack(type, ST_ACK);
        printf("PB response "); for (size_t i = 14; i < n && i < 64; i++) printf("%02x", p[i]);
        printf("\n");
        break;
    case GFDI_NOTIFICATION_SUBSCRIPTION: notify_on_subscription(p, n); break;
    case GFDI_NOTIFICATION_CONTROL: notify_on_control(p, n); break;
    case GFDI_BATTERY_STATUS:
        send_ack(type, ST_ACK);
        break;
    default:
        printf("GFDI unhandled type %d (%u bytes) -> UNSUPPORTED\n", type, (unsigned)n);
        send_ack(type, ST_UNSUPPORTED);
        break;
    }
}

static uint8_t dec_buf[2048], dec_tmp[2048];
static gfdi_decoder_t decoder;

static void on_ml_packet(const uint8_t *d, size_t n)
{
    if (n < 1) return;
    if (d[0] == 0) { /* handle management */
        if (n < 10) return;
        uint8_t type = d[1];
        switch (type) {
        case 1: { /* REGISTER_ML_RESP: service u16, status u8, handle u8, reliable u8 */
            uint16_t svc = rd16(d + 10); uint8_t st = d[12], h = d[13], rel = n > 14 ? d[14] : 0;
            printf("ML register resp svc=%u status=%u handle=%u reliable=%u\n", svc, st, h, rel);
            if (svc == SVC_GFDI && st == 0) { gfdi_handle = h; gfdi_decoder_reset(&decoder); printf("GFDI_READY\n"); }
            if (svc == SVC_LIVE_HR || svc == SVC_LIVE_STEPS) live_registered(svc, st, h);
            break;
        }
        case 6: /* CLOSE_ALL_RESP */
            printf("ML close-all resp, registering GFDI\n");
            send_ml_ctl(0, SVC_GFDI, 0, true);
            break;
        case 3: printf("ML close handle resp svc=%u\n", rd16(d + 10)); break;
        default: printf("ML ctl type=%u\n", type); break;
        }
        return;
    }
    if (d[0] == gfdi_handle) gfdi_decoder_feed(&decoder, d + 1, n - 1);
    else if (!live_data(d, n)) printf("ML data for unknown handle 0x%02x (%u bytes)\n", d[0], (unsigned)n);
}

static void reset_link_state(void)
{
    notify_link_down();
    live_finish();
    ring_until = 0; can_ring = false;
    watch_serial = 0;
    gfdi_handle = -1; init_done = false; auto_sync_at = 0; resync_pending = false;
    if (pbtx.active) { free(pbtx.it.buf); pbtx.active = false; }
    while (pbq_n > 0) free(pbq[--pbq_n].buf);
    if (cur.f) { fclose(cur.f); cur.f = NULL; }
    if (cur.active && !cur.is_dir) unlink(PART_FILE);
    free(cur.dir); memset(&cur, 0, sizeof cur);
    sync_running = false; q_head = q_tail = 0;
    gfdi_decoder_reset(&decoder);
}

static void stamp(notify_t *n)
{
    time_t t = (time_t)unix_now() + (int32_t)tz_offset; struct tm tm; gmtime_r(&t, &tm);
    strftime(n->when, sizeof n->when, "%Y%m%dT%H%M%S", &tm);
}
static struct { uint32_t watch, id; char answer[12]; } last_answer;    /* for the web UI */
static portMUX_TYPE answer_mux = portMUX_INITIALIZER_UNLOCKED;
bool app_notify_answer(uint32_t *watch, uint32_t *id, char answer[12])
{
    portENTER_CRITICAL(&answer_mux);
    *watch = last_answer.watch; *id = last_answer.id; memcpy(answer, last_answer.answer, 12);
    portEXIT_CRITICAL(&answer_mux);
    return answer[0];
}
static void on_answer(const notify_t *n, const char *answer)
{
    portENTER_CRITICAL(&answer_mux);
    last_answer.watch = n->watch; last_answer.id = n->id; strlcpy(last_answer.answer, answer, sizeof last_answer.answer);
    portEXIT_CRITICAL(&answer_mux);
    printf("NOTIFY watch=%lu id=%lu answer=%s\n", (unsigned long)n->watch, (unsigned long)n->id, answer);
    if (ring_until) send_ring(false);
    if (n->reply[0]) pbhttp_answer(n->reply, n->watch, n->id, answer);
}

static void handle_cmd(char *line)
{
    if (!strcmp(line, "sync")) start_sync();
    else if (!strcmp(line, "ls")) list_files();
    else if (!strncmp(line, "dump ", 5)) dump_file(line + 5);
    else if (!strncmp(line, "get ", 4)) get_chunk(line + 4);
    else if (!strncmp(line, "rm ", 3)) remove_files(line + 3);
    else if (!strncmp(line, "archive ", 8)) { cfg_archive = atoi(line + 8); cfg_save("archive", cfg_archive); printf("archive=%d\n", cfg_archive); }
    else if (!strncmp(line, "alltypes ", 9)) { cfg_all_types = atoi(line + 9); cfg_save("alltypes", cfg_all_types); printf("alltypes=%d\n", cfg_all_types); }
    else if (!strncmp(line, "autodump ", 9)) { cfg_auto_dump = atoi(line + 9); cfg_save("autodump", cfg_auto_dump); printf("autodump=%d\n", cfg_auto_dump); }
    else if (!strncmp(line, "netdebug ", 9)) { cfg_net_debug = atoi(line + 9); cfg_save("netdebug", cfg_net_debug); printf("netdebug=%d\n", cfg_net_debug); }
    else if (!strncmp(line, "health ", 7)) { cfg_health = atoi(line + 7); cfg_save("health", cfg_health); printf("health=%d\n", cfg_health); }
    else if (!strncmp(line, "legacy ", 7)) { cfg_legacy = atoi(line + 7); notify_set_legacy(cfg_legacy); cfg_save("legacy", cfg_legacy); printf("legacy=%d\n", cfg_legacy); }
    else if (!strncmp(line, "notify ", 7)) {        /* a try from the console; the answer is printed */
        notify_t n = { .watch = watch_serial, .id = 1, .body = "Have you done this?", .yes = "Done", .no = "Not yet" };
        strlcpy(n.title, line + 7, sizeof n.title); stamp(&n); notify_add(&n);
        printf("notify %s\n", notify_enabled() ? "sent" : watch_serial ? "waits: the watch did not ask for notifications" : "not sent: no watch is connected");
    }
    else if (!strncmp(line, "autoupdate ", 11)) { cfg_auto_update = atoi(line + 11); cfg_save("autoupdate", cfg_auto_update); printf("autoupdate=%d\n", cfg_auto_update); }
    else if (!strcmp(line, "status")) printf("STATUS conn=%d mtu=%u gfdi=%d init=%d sync=%d heap=%lu\n", conn_h != BLE_HS_CONN_HANDLE_NONE, mtu, gfdi_handle, init_done, sync_running, (unsigned long)esp_get_free_heap_size());
}

/* ---------------------------------------------------------------- staying up
 * Nobody is there to press a button. What is known to recover by itself is left alone; this is for what does not. */
#define GUARD_TICK_S 60
#define STUCK_S      (15 * 60)          /* the GFDI task has not come round */
#define LOW_HEAP     (14 * 1024)        /* not enough to do anything with; normally there is four times that */
#define LOW_HEAP_S   (15 * 60)
#define OFFLINE_S    (24 * 3600)        /* the Wi-Fi manager retries every 30 s, so by then it is not that */
static volatile int64_t gfdi_alive_ms;
static void guard_cb(void *arg)
{
    static int low_s, offline_s;
    wifi_info_t w; wifi_mgr_info(&w);
    low_s = esp_get_free_heap_size() < LOW_HEAP ? low_s + GUARD_TICK_S : 0;
    offline_s = w.saved && w.sta != WIFI_ST_CONNECTED && !w.ap_clients ? offline_s + GUARD_TICK_S : 0;
    const char *why = now_ms() - gfdi_alive_ms > STUCK_S * 1000LL ? "sync task stuck" : low_s >= LOW_HEAP_S ? "out of memory" : offline_s >= OFFLINE_S ? "no Wi-Fi" : NULL;
    if (!why) return;
    printf("GUARD restart: %s, heap=%lu\n", why, (unsigned long)esp_get_free_heap_size());
    esp_restart();
}
static void guard_start(void)
{
    gfdi_alive_ms = now_ms();
    esp_timer_handle_t t; esp_timer_create_args_t a = { .callback = guard_cb, .name = "guard" };
    ESP_ERROR_CHECK(esp_timer_create(&a, &t)); ESP_ERROR_CHECK(esp_timer_start_periodic(t, GUARD_TICK_S * 1000000LL));
}
static void print_mem(void)
{
    printf("MEM free=%lu lowest=%lu block=%u\n", (unsigned long)esp_get_free_heap_size(), (unsigned long)esp_get_minimum_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    static const char *const names[] = { "gfdi", "cmd", "httpd", "nimble_host", "hook", "http", "answer", "ota", "wifi", "tiT", "sys_evt", "esp_timer" };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        TaskHandle_t t = xTaskGetHandle(names[i]);      /* hook, http, answer and ota only exist while they work */
        if (t) printf("TASK %s stack never used: %u\n", names[i], (unsigned)uxTaskGetStackHighWaterMark(t));
    }
}

/* ---------------------------------------------------------------- a warning when uploads stop
 * Once a day and by day, to every watch that is paired. Only one is connected at a time, so the others are visited: the
 * target changes for a few minutes, without being saved, and back. That watch is synced too while it is there. */
#define WARN_ID      4000000001u
#define WARN_EVERY_S (24 * 3600)
#define VISIT_MS     (5 * 60 * 1000)
#define VISIT_AGAIN_MS (6 * 3600 * 1000LL)      /* for a watch that did not show up */
static struct { uint8_t a[6]; uint32_t at, up; int64_t tried_ms; } warned[4];      /* at: unix, or 0 and up: uptime */
static int64_t visit_until;             /* ms; 0 = the usual watch */
static int64_t warn_look_ms;

static uint32_t up_now(void) { return now_ms() / 1000; }
static int warn_slot(const uint8_t *a)
{
    static const uint8_t none[6]; int i;
    for (i = 0; i < 4; i++) if (!memcmp(warned[i].a, a, 6)) return i;
    for (i = 0; i < 3 && memcmp(warned[i].a, none, 6); i++) { }
    memset(&warned[i], 0, sizeof warned[i]); memcpy(warned[i].a, a, 6);
    nvs_handle_t h; char k[16]; snprintf(k, sizeof k, "w%02x%02x%02x%02x%02x%02x", a[5], a[4], a[3], a[2], a[1], a[0]);
    if (nvs_open("warn", NVS_READONLY, &h) == ESP_OK) { nvs_get_u32(h, k, &warned[i].at); nvs_close(h); }
    return i;
}
static bool warn_due(int i)
{
    if (warned[i].up && up_now() - warned[i].up < WARN_EVERY_S) return false;
    return !warned[i].at || !time_set || unix_now() - warned[i].at >= WARN_EVERY_S;
}
static void warn_done(int i)
{
    const uint8_t *a = warned[i].a; warned[i].up = up_now(); warned[i].at = time_set ? unix_now() : 0;
    nvs_handle_t h; char k[16]; snprintf(k, sizeof k, "w%02x%02x%02x%02x%02x%02x", a[5], a[4], a[3], a[2], a[1], a[0]);
    if (warned[i].at && nvs_open("warn", NVS_READWRITE, &h) == ESP_OK) { nvs_set_u32(h, k, warned[i].at); nvs_commit(h); nvs_close(h); }
}
static void go_to(const ble_addr_t *a) { target = *a; app_disconnect(); rescan(); }
static void visit_end(void)
{
    visit_until = 0; ble_addr_t home;
    printf("VISIT over\n");
    if (target_str[0] && parse_addr(target_str, &home)) go_to(&home);
}
static void warn_tick(void)
{
    if (now_ms() < warn_look_ms || sync_running || live.active) return;
    warn_look_ms = now_ms() + 5000;
    if (visit_until && now_ms() > visit_until) { visit_end(); return; }
    int h = hook_failing(), hour = (unix_now() + (int32_t)tz_offset) / 3600 % 24;
    if (!h) { if (watch_serial) notify_remove(watch_serial, WARN_ID); if (visit_until) visit_end(); return; }
    if (!have_target || (time_set && (hour < 8 || hour >= 21))) return;
    int i = warn_slot(target.val);
    if (watch_serial && notify_enabled() && warn_due(i)) {
        uint32_t d; notify_t n = { .watch = watch_serial, .id = WARN_ID, .title = "Uploads have stopped" };
        snprintf(n.body, sizeof n.body, "The Garmin bridge has not uploaded anything for %d hours. %d waiting. Check its Wi-Fi and the webhook.", h, hook_queue(&d));
        stamp(&n); notify_add(&n); warn_done(i);
        printf("WARN sent to watch %lu\n", (unsigned long)watch_serial);
        if (visit_until) visit_until = now_ms() + 60 * 1000;            /* time to fetch the words */
        else warn_look_ms = now_ms() + 60 * 1000;
        return;
    }
    if (visit_until) return;
    ble_addr_t peer[MYNEWT_VAL(BLE_STORE_MAX_BONDS)]; int np = 0;
    if (ble_store_util_bonded_peers(peer, &np, MYNEWT_VAL(BLE_STORE_MAX_BONDS))) return;
    for (int k = 0; k < np; k++) {
        if (!memcmp(peer[k].val, target.val, 6)) continue;
        int s = warn_slot(peer[k].val);
        if (!warn_due(s) || (warned[s].tried_ms && now_ms() - warned[s].tried_ms < VISIT_AGAIN_MS)) continue;
        warned[s].tried_ms = now_ms(); visit_until = now_ms() + VISIT_MS;
        printf("VISIT another watch\n"); go_to(&peer[k]);
        return;
    }
}

static void gfdi_task(void *arg)
{
    static ev_t ev;
    learn_stored();
    gfdi_decoder_init(&decoder, dec_buf, dec_tmp, sizeof dec_buf, on_frame, NULL);
    for (;;) {
        gfdi_alive_ms = now_ms();
        if (ring_until && now_ms() >= ring_until) send_ring(false);
        if (xQueueReceive(evq, &ev, pdMS_TO_TICKS(500)) != pdTRUE) {
            if (conn_h == BLE_HS_CONN_HANDLE_NONE && now_ms() - last_rescan_ms > 15000) rescan();
            if (pbtx.active && now_ms() - pbtx.last_ms > 10000) pbtx_done("timeout");
            if (auto_sync_at && init_done && !sync_running && now_ms() >= auto_sync_at) { auto_sync_at = 0; printf("AUTO_SYNC\n"); start_sync(); }
            if (cur.active && now_ms() - cur.last_ms > 30000) { printf("SYNC_TIMEOUT %s off=%lu\n", cur.name, (unsigned long)cur.off); if (cur.got_resp) transfer_ack(TR_ABORT, cur.off); file_done(false); }
            if (live.active && now_ms() > live.until) live_finish();
            if (!sync_running && !live.active) hook_tick();
            warn_tick();
            continue;
        }
        switch (ev.kind) {
        case EV_NOTIFY: on_ml_packet(ev.d, ev.len); break;
        case EV_LINK_UP: printf("LINK_UP sending close-all\n"); send_ml_ctl(5, 0, 0, false); break;
        case EV_DISC: reset_link_state(); break;
        case EV_PBTX: { pbtx_item_t it; memcpy(&it, ev.d, sizeof it);
            if (gfdi_handle < 0) { free(it.buf); break; }
            if (pbq_n < 4) { pbq[pbq_n++] = it; pbtx_start_next(); } else free(it.buf);
            break; }
        case EV_TELL: { notify_t *n; memcpy(&n, ev.d, sizeof n); stamp(n); notify_add(n); if (n->alert && can_ring && n->watch == watch_serial) send_ring(true); free(n); break; }
        case EV_UNTELL: { uint32_t x[2]; memcpy(x, ev.d, sizeof x); notify_remove(x[0], x[1]); break; }
        case EV_CMD: ev.d[ev.len] = 0; handle_cmd((char *)ev.d); break;
        }
    }
}

static void post(ev_kind_t k, const void *d, size_t n)
{
    ev_t t; t.kind = k; t.len = n > 511 ? 511 : n;
    if (n) memcpy(t.d, d, t.len);
    xQueueSend(evq, &t, pdMS_TO_TICKS(1000));
}

/* ---------------------------------------------------------------- BLE link */
#define MAX_SVC 24
#define ML_PAIRS 5                    /* Multi-Link characteristics: notify 0x2810..0x2814, write = notify + 0x10 */
static struct { uint16_t s, e; } svcs[MAX_SVC];
static int nsvc, cur_svc;
static uint16_t ml_rx[ML_PAIRS], ml_tx[ML_PAIRS];   /* value handles by pair; 0 = not present */
static int gap_event(struct ble_gap_event *ev, void *arg);

static int cccd_cb(uint16_t ch, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg)
{
    printf("CCCD write status=%d\n", e->status);
    if (e->status == 0) post(EV_LINK_UP, NULL, 0);
    return 0;
}

static void disc_next_chrs(uint16_t ch);
static int chr_cb(uint16_t ch, const struct ble_gatt_error *e, const struct ble_gatt_chr *c, void *arg)
{
    if (e->status == 0) {
        char s[BLE_UUID_STR_LEN]; ble_uuid_to_str(&c->uuid.u, s);
        unsigned id;
        if (sscanf(s, "6a4e%4x-", &id) == 1 && !strcmp(s + 8, "-667b-11e3-949a-0800200c9a66")) {
            if (id >= 0x2810 && id < 0x2810 + ML_PAIRS) ml_rx[id - 0x2810] = c->val_handle;
            if (id >= 0x2820 && id < 0x2820 + ML_PAIRS) ml_tx[id - 0x2820] = c->val_handle;
        }
    } else if (e->status == BLE_HS_EDONE) { cur_svc++; disc_next_chrs(ch); }
    return 0;
}
static void disc_next_chrs(uint16_t ch)
{
    if (cur_svc >= nsvc) {
        int i = 0;
        while (i < ML_PAIRS && !(ml_rx[i] && ml_tx[i])) i++;   /* first complete pair, as Gadgetbridge does */
        if (i == ML_PAIRS) { printf("GATT_DONE no Multi-Link characteristics in %d services: watch not supported\n", nsvc); return; }
        h_rx = ml_rx[i]; h_tx = ml_tx[i];
        printf("GATT_DONE pair=%04x/%04x rx=%u tx=%u\n", 0x2810 + i, 0x2820 + i, h_rx, h_tx);
        uint8_t on[2] = {1, 0}; ble_gattc_write_flat(ch, h_rx + 1, on, 2, cccd_cb, NULL);
        return;
    }
    ble_gattc_disc_all_chrs(ch, svcs[cur_svc].s, svcs[cur_svc].e, chr_cb, NULL);
}
static int svc_cb(uint16_t ch, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg)
{
    if (e->status == 0) { if (nsvc < MAX_SVC) { svcs[nsvc].s = s->start_handle; svcs[nsvc].e = s->end_handle; nsvc++; } }
    else if (e->status == BLE_HS_EDONE) { cur_svc = 0; disc_next_chrs(ch); }
    return 0;
}

static void start_scan(void)
{
    struct ble_gap_disc_params p = { .passive = 0, .filter_duplicates = 1 };
    ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
}

static void rescan(void)
{
    /* controller-side duplicate filtering hides devices already seen: restart the scan to see them again */
    if (conn_h != BLE_HS_CONN_HANDLE_NONE || !ble_hs_synced()) return;
    last_rescan_ms = now_ms();
    if (ble_gap_disc_active()) ble_gap_disc_cancel();
    start_scan();
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC: {
        disc_count++;
        struct ble_hs_adv_fields f;
        if (ble_hs_adv_parse_fields(&f, ev->disc.data, ev->disc.length_data) == 0) {
            char name[24] = "";
            if (f.name && f.name_len) { int n = f.name_len < 23 ? f.name_len : 23; memcpy(name, f.name, n); name[n] = 0; }
            bool garmin = (f.mfg_data_len >= 2 && f.mfg_data[0] == 0x87 && f.mfg_data[1] == 0x00) || strcasestr(name, "garmin") || strcasestr(name, "forerunner");
            int slot = -1, oldest = 0;
            for (int i = 0; i < 8; i++) {
                if (memcmp(near_[i].a.val, ev->disc.addr.val, 6) == 0 && near_[i].seen_ms) { slot = i; break; }
                if (near_[i].seen_ms < near_[oldest].seen_ms) oldest = i;
            }
            if (slot < 0 && garmin) slot = oldest;
            if (slot >= 0) {
                near_[slot].a = ev->disc.addr; near_[slot].rssi = ev->disc.rssi; near_[slot].seen_ms = now_ms(); near_[slot].garmin = garmin;
                if (name[0]) strlcpy(near_[slot].name, name, sizeof near_[slot].name);
            }
        }
        if (have_target && memcmp(ev->disc.addr.val, target.val, 6) == 0) {
            printf("FOUND target rssi=%d\n", ev->disc.rssi);
            ble_gap_disc_cancel();
            int rc = ble_gap_connect(own_addr_type, &ev->disc.addr, 10000, NULL, gap_event, NULL);
            if (rc) { printf("connect rc=%d\n", rc); start_scan(); }
        }
        break;
    }
    case BLE_GAP_EVENT_CONNECT:
        printf("CONNECT status=%d\n", ev->connect.status);
        if (ev->connect.status == 0) {
            conn_h = ev->connect.conn_handle; mtu = 23; h_rx = h_tx = 0;
            memset(ml_rx, 0, sizeof ml_rx); memset(ml_tx, 0, sizeof ml_tx);
            printf("security_initiate rc=%d\n", ble_gap_security_initiate(conn_h));
        } else start_scan();
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        printf("DISCONNECT reason=%d (0x%x)\n", ev->disconnect.reason, ev->disconnect.reason);
        conn_h = BLE_HS_CONN_HANDLE_NONE; need_pin = false;
        post(EV_DISC, NULL, 0);
        vTaskDelay(pdMS_TO_TICKS(1000));
        start_scan();
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        printf("PASSKEY_ACTION action=%d\n", ev->passkey.params.action);
        if (ev->passkey.params.action == BLE_SM_IOACT_INPUT) { need_pin = true; printf("NEED_PIN\n"); }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        printf("ENC_CHANGE status=%d\n", ev->enc_change.status); need_pin = false;
        if (ev->enc_change.status == 0) {
            struct ble_gap_conn_desc d; ble_gap_conn_find(ev->enc_change.conn_handle, &d);
            printf("encrypted=%d authenticated=%d bonded=%d\n", d.sec_state.encrypted, d.sec_state.authenticated, d.sec_state.bonded);
            ble_gattc_exchange_mtu(ev->enc_change.conn_handle, NULL, NULL);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        mtu = ev->mtu.value; printf("MTU %d\n", mtu);
        nsvc = 0; ble_gattc_disc_all_svcs(ev->mtu.conn_handle, svc_cb, NULL);
        break;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        if (ev->notify_rx.attr_handle != h_rx) break;
        uint8_t buf[512]; uint16_t n = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (n > sizeof buf) n = sizeof buf;
        os_mbuf_copydata(ev->notify_rx.om, 0, n, buf);
        post(EV_NOTIFY, buf, n);
        break;
    }
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc d; ble_gap_conn_find(ev->repeat_pairing.conn_handle, &d);
        ble_store_util_delete_peer(&d.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default: break;
    }
    return 0;
}

static void on_sync(void)
{
    ble_hs_id_infer_auto(0, &own_addr_type);
    printf("SYNCED scanning for target\n");
    start_scan();
}
static void host_task(void *p) { nimble_port_run(); nimble_port_freertos_deinit(); }

/* ---------------------------------------------------------------- serial commands */
static void run_line(char *line)
{
    if (!strncmp(line, "pin ", 4) && conn_h != BLE_HS_CONN_HANDLE_NONE) {
        struct ble_sm_io io = { .action = BLE_SM_IOACT_INPUT, .passkey = strtoul(line + 4, NULL, 10) };
        printf("inject pin rc=%d\n", ble_sm_inject_io(conn_h, &io));
    } else if (!strcmp(line, "unbond")) { ble_store_clear(); printf("bonds cleared\n"); }
    else if (!strcmp(line, "disc") && conn_h != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM);
    else if (!strncmp(line, "pbtest ", 7)) { char u[200]; sscanf(line + 7, "%199s", u); pbhttp_selftest(u, strstr(line, " post") != NULL); }
    else if (!strncmp(line, "oauthtest ", 10)) { char e[80]; printf("oauthtest %s\n", pbhttp_oauth_submit(line + 10, e, sizeof e) ? "sent" : e); }
    else if (!strcmp(line, "mem")) print_mem();
    else if (!strcmp(line, "near")) { app_near_t n[8]; int c = app_nearby(n, 8); for (int i = 0; i < c; i++) printf("NEAR %s '%s' rssi=%d age=%us\n", n[i].addr, n[i].name, n[i].rssi, (unsigned)n[i].age_s); printf("NEAR_DONE %d disc_events=%lu\n", c, (unsigned long)disc_count); }
    else if (!strncmp(line, "target ", 7)) printf("target %s\n", app_set_target(line + 7) ? "ok" : "invalid");
    else if (!strncmp(line, "wifi ", 5)) wifi_mgr_serial(line + 5);
    else if (!strcmp(line, "ota check") || !strcmp(line, "ota install")) printf("ota %s\n", ota_request(line[4] == 'i') ? "started" : "already running");
    else if (!strncmp(line, "ota install ", 12)) printf("ota %s\n", ota_install_tag(line + 12) ? "started" : "already running, or not a version tag");
    else if (!strncmp(line, "time ", 5)) {
        unsigned long u = 0; long tz = 0; sscanf(line + 5, "%lu %ld", &u, &tz);
        app_set_time(u, tz, true);
    } else if (line[0]) post(EV_CMD, line, strlen(line));
}
static void cmd_task(void *p)
{
    static char line[256]; int n = 0;
    for (;;) {
        uint8_t c;
        if (uart_read_bytes(UART_NUM_0, &c, 1, portMAX_DELAY) != 1) continue;
        if (c != '\n' && c != '\r') { if (n < (int)sizeof line - 1) line[n++] = c; continue; }
        line[n] = 0; n = 0;
        run_line(line);
    }
}
static void console_task(void *line) { run_line(line); free(line); vTaskDelete(NULL); }
bool app_console(const char *line)
{
    char *copy = strdup(line);
    if (copy && xTaskCreate(console_task, "console", 4096, copy, 4, NULL) == pdPASS) return true;
    free(copy);
    return false;
}

/* ---------------------------------------------------------------- app.h API */
const char *app_notify(const notify_t *n)
{
    if (conn_h == BLE_HS_CONN_HANDLE_NONE || !watch_serial || n->watch != watch_serial) return "this watch is not connected";
    if (!notify_enabled()) return "this watch takes no notifications";
    notify_t *copy = malloc(sizeof *copy);
    if (!copy) return "out of memory";
    *copy = *n;
    ev_t e; e.kind = EV_TELL; e.len = sizeof copy; memcpy(e.d, &copy, sizeof copy);
    if (xQueueSend(evq, &e, pdMS_TO_TICKS(1000)) != pdTRUE) { free(copy); return "busy"; }
    return NULL;
}
void app_notify_remove(uint32_t watch, uint32_t id) { uint32_t x[2] = { watch, id }; post(EV_UNTELL, x, sizeof x); }
void app_get_status(app_status_t *s)
{
    memset(s, 0, sizeof *s);
    s->watch_serial = watch_serial; s->notify_ready = notify_enabled(); s->can_alert = can_ring; s->notify_style = notify_style(); s->cfg_legacy = cfg_legacy;
    s->ble_connected = conn_h != BLE_HS_CONN_HANDLE_NONE; s->gfdi_ready = gfdi_handle >= 0; s->init_done = init_done;
    s->sync_running = sync_running; s->need_pin = need_pin; s->have_target = have_target; s->mtu = mtu;
    s->stat_ok = stat_ok; s->stat_fail = stat_fail; s->stat_skip = stat_skip;
    if (cur.active) { strlcpy(s->cur_file, cur.name, sizeof s->cur_file); s->cur_off = cur.off; s->cur_size = cur.size; }
    s->last_sync_unix = last_sync_unix;
    s->cfg_archive = cfg_archive; s->cfg_all_types = cfg_all_types; s->cfg_auto_dump = cfg_auto_dump; s->cfg_auto_update = cfg_auto_update; s->cfg_health = cfg_health; s->cfg_net_debug = cfg_net_debug;
    strlcpy(s->target, target_str, sizeof s->target);
    s->time_set = time_set; s->unix_now = time_set ? unix_now() : 0; s->tz_offset = tz_offset;
}
void app_command(const char *cmd) { post(EV_CMD, cmd, strlen(cmd)); }
void app_enter_pin(uint32_t pin)
{
    if (conn_h == BLE_HS_CONN_HANDLE_NONE) return;
    struct ble_sm_io io = { .action = BLE_SM_IOACT_INPUT, .passkey = pin };
    printf("inject pin rc=%d\n", ble_sm_inject_io(conn_h, &io));
}
void app_disconnect(void) { if (conn_h != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(conn_h, BLE_ERR_REM_USER_CONN_TERM); }
void app_unbond(void) { ble_store_clear(); printf("bonds cleared\n"); }
void app_set_config(const char *key, bool v)
{
    if (!strcmp(key, "archive")) cfg_archive = v;
    else if (!strcmp(key, "alltypes")) cfg_all_types = v;
    else if (!strcmp(key, "autodump")) cfg_auto_dump = v;
    else if (!strcmp(key, "health")) cfg_health = v;
    else if (!strcmp(key, "netdebug")) cfg_net_debug = v;
    else if (!strcmp(key, "legacy")) { cfg_legacy = v; notify_set_legacy(v); }
    else if (!strcmp(key, "autoupdate")) cfg_auto_update = v;
    else return;
    cfg_save(key, v);
}
bool app_set_target(const char *addr)
{
    ble_addr_t a;
    if (addr[0] && !parse_addr(addr, &a)) return false;
    if (addr[0] && have_target && !strcasecmp(addr, target_str)) return true;
    app_disconnect();
    if (!addr[0]) have_target = false; else { target = a; have_target = true; }
    visit_until = 0;
    strlcpy(target_str, addr, sizeof target_str);
    cfg_save_str("target", target_str);
    printf("target=%s\n", target_str);
    rescan();
    return true;
}
int app_nearby(app_near_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < 8 && n < max; i++) {
        if (!near_[i].seen_ms || now_ms() - near_[i].seen_ms > 120000) continue;
        const uint8_t *v = near_[i].a.val;
        snprintf(out[n].addr, sizeof out[n].addr, "%02x:%02x:%02x:%02x:%02x:%02x", v[5], v[4], v[3], v[2], v[1], v[0]);
        strlcpy(out[n].name, near_[i].name, sizeof out[n].name);
        out[n].rssi = near_[i].rssi; out[n].age_s = (now_ms() - near_[i].seen_ms) / 1000; out[n].garmin = near_[i].garmin;
        n++;
    }
    return n;
}
void app_set_time(uint32_t unix_utc, int32_t tz, bool set_tz)
{
    time_base_unix = unix_utc; time_base_us = esp_timer_get_time(); time_set = true;
    if (set_tz && tz_offset != (uint32_t)tz) { tz_offset = (uint32_t)tz; cfg_save_u32("tz", tz_offset); }
    printf("time set unix=%lu tz=%ld\n", (unsigned long)unix_utc, (long)tz_offset);
}

void app_main(void)
{
    netlog_start();
    esp_log_level_set("NimBLE", ESP_LOG_WARN);   /* it reports every packet */
    printf("BOOT %s reset=%d\n", ota_running_version(), esp_reset_reason());
    esp_err_t r = nvs_flash_init();
    if (r == ESP_ERR_NVS_NO_FREE_PAGES || r == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }
    uart_driver_install(UART_NUM_0, 1024, 0, 0, NULL, 0);
    evq = xQueueCreate(10, sizeof(ev_t));
    cfg_load();
    notify_init(send_gfdi, on_answer);
    notify_set_legacy(cfg_legacy);
    pbhttp_load();
    storage_init();
    sent_init();
    watches_load();
    hook_init();
    ESP_ERROR_CHECK(nimble_port_init());
    ble_att_set_preferred_mtu(512);
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_KEYBOARD_ONLY;
    ble_hs_cfg.sm_bonding = 1; ble_hs_cfg.sm_mitm = 1; ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    ble_svc_gap_device_name_set("esp-garmin");
    if (target_str[0]) have_target = parse_addr(target_str, &target);
    nimble_port_freertos_init(host_task);
    wifi_mgr_start();
    ota_start();
    webui_start();
    guard_start();
    xTaskCreate(gfdi_task, "gfdi", 8192, NULL, 5, NULL);
    xTaskCreate(cmd_task, "cmd", 4096, NULL, 5, NULL);
}
