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
static ble_addr_t target;            /* a watch to pair with; once it is paired, its bond is what counts */
static bool have_target;
static char target_str[18] = "";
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
static bool cfg_archive = false;     /* mark files archived on the watch once the webhook has them */
static bool cfg_auto_dump = true;    /* dump new files over serial as base64 */
static bool cfg_legacy = false;      /* accept/decline on the watch, if it does not show named buttons */
static bool cfg_auto_update = true;  /* install compatible firmware releases unattended */
static bool cfg_net_debug = false;   /* log and console over Wi-Fi: there is no login */
static bool cfg_health = true;       /* pull monitoring files for steps and heart rate */
static bool cfg_all_types = false;   /* also pull sleep and the like; monitoring files go by cfg_health alone */
#define AUTO_SYNC_PERIOD_MS (10 * 60 * 1000)
#define RETRY_SYNC_MS (60 * 1000)     /* after a sync that failed */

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

/* Every watch that is paired has a link of its own while it is connected. The GFDI task does everything that is about the
 * protocol; while it does, L is the link it is about. Other tasks must not use L, only look at links[]. */
#define LINKS NOTIFY_LINKS              /* = CONFIG_BT_NIMBLE_MAX_CONNECTIONS and _MAX_BONDS */
#define MAX_SVC 24
#define ML_PAIRS 5                      /* Multi-Link characteristics: notify 0x2810..0x2814, write = notify + 0x10 */
#define DEC_SIZE 2048
typedef struct { uint16_t req; uint8_t *buf; uint32_t total; } pbtx_item_t;
typedef struct {
    volatile bool used;                 /* from the connection until the GFDI task has cleaned up after it */
    uint16_t conn, mtu;
    uint8_t addr[6];
    int64_t since_ms;
    uint16_t rx, tx;                    /* ML notify / write value handles */
    bool need_pin;
    /* finding those: NimBLE host task only */
    struct { uint16_t s, e; } svcs[MAX_SVC];
    int nsvc, cur_svc;
    uint16_t ml_rx[ML_PAIRS], ml_tx[ML_PAIRS];      /* value handles by pair; 0 = not present */
    /* the protocol: GFDI task only */
    int gfdi_handle;
    volatile bool init_done;
    gfdi_decoder_t decoder; uint8_t *dec_buf;
    uint32_t serial;                    /* unit id, 0 until the watch has introduced itself */
    uint16_t product;
    int64_t sync_at;                    /* ms; when it is synced next, 0 = not planned */
    bool sync_again;                    /* there was news during the sync */
    bool archive_once;                  /* console: archive in the next sync, whatever the setting */
    uint32_t finished;                  /* size of the transfer that was completed last: its last chunk may come again */
    struct { bool active; int64_t until; int h_hr, h_steps; int64_t steps; uint8_t hr; } live;
    struct { bool active; uint16_t req; uint32_t total, got; uint8_t *buf; } pbrx;
    struct { bool active; pbtx_item_t it; uint32_t off; int64_t last_ms; } pbtx;
    pbtx_item_t pbq[4]; int pbq_n;
    int64_t ring_until;                 /* ms; 0 = not ringing */
    bool can_ring;
} link_t;
static link_t links[LINKS], *L = links;
static link_t *syncing;                 /* the one a sync is running on; there is only one at a time */
static void select_link(link_t *l) { L = l; notify_select(l - links); }
/* for (each connected watch), selected; GFDI task only */
#define EACH_LINK for (link_t *l_ = links; l_ < links + LINKS; l_++) if (!l_->used) { } else if (select_link(l_), 0) { } else
/* the watches to connect to whenever they are near: all that are paired, and the one that is to be */
static ble_addr_t known[LINKS + 1];
static volatile int nknown;

typedef enum { EV_NOTIFY, EV_LINK_UP, EV_DISC, EV_CMD, EV_PBTX, EV_TELL, EV_UNTELL } ev_kind_t;
typedef struct { uint8_t kind, link; uint16_t len; uint8_t d[512]; } ev_t;
static QueueHandle_t evq;

static int64_t time_base_us;
static uint32_t time_base_unix;
static bool time_set;

/* ---------------------------------------------------------------- BLE write */
static void ml_write(const uint8_t *data, size_t n)
{
    if (L->conn == BLE_HS_CONN_HANDLE_NONE) return;
    for (int tries = 0; tries < 200; tries++) {
        int rc = ble_gattc_write_no_rsp_flat(L->conn, L->tx, data, n);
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
    if (L->gfdi_handle < 0 || n > 600) return;
    size_t en = gfdi_cobs_encode(frame, n, enc);
    size_t chunk = L->mtu - 3 - 1;
    for (size_t off = 0; off < en; off += chunk) {
        uint8_t pkt[520];
        size_t c = en - off < chunk ? en - off : chunk;
        pkt[0] = L->gfdi_handle;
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
    if (L->serial && fit_read_id(path, &id) && id.serial != L->serial)
        snprintf(out, n, "%c_%08lx_%04x_%08lx.fit", t, (unsigned long)e->ts, e->idx, (unsigned long)L->serial);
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
#define FILE_ARCHIVED 0x10              /* in the flags of a file */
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

/* A watch lists a fixed number of files that were not archived (75 of monitoring, 20 of sleep on two models). What it records
 * after that it keeps to itself, and lists the next ones when there is room. So they are archived, but only when they are safe: with a webhook, once it has received them;
 * without one, once they are stored here. That is looked up at each sync, so it also covers files from earlier ones. */
static uint16_t arch_[128];             /* index of the files to archive in this sync */
static int arch_n, arch_i, arch_ok, arch_bad;
static int64_t arch_ms;                 /* when the last one was sent, 0 = no answer expected */
static bool archive_next(void)          /* false when there is none left */
{
    if (arch_i >= arch_n || arch_bad >= 3) {
        if (arch_i) printf("ARCHIVED %d files, %d refused, watch=%lu\n", arch_ok, arch_bad, (unsigned long)L->serial);
        /* There can be more behind them. Not after a few: each sync makes the watch close a file, which would bring on the next sync for ever. */
        if (arch_ok >= 10) L->sync_again = true;
        arch_n = arch_i = 0; arch_ms = 0;
        return false;
    }
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_SET_FILE_FLAG);
    gfdi_put16(&m, arch_[arch_i++]); gfdi_put8(&m, FILE_ARCHIVED);
    arch_ms = now_ms(); send_gfdi(b, gfdi_msg_finish(&m));
    return true;
}
static void on_archived(bool ok)
{
    if (syncing != L || !arch_ms) return;
    arch_ms = 0; if (ok) arch_ok++; else arch_bad++;
    download_next();
}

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

static void send_state(const watch_t *w)
{
    static struct { uint32_t serial, at; } sent[WATCHES_MAX];       /* how recent the state was that the webhook got last */
    uint32_t at = w->steps_at > w->hr_at ? w->steps_at : w->hr_at;
    int i = 0; while (i < WATCHES_MAX - 1 && sent[i].serial && sent[i].serial != w->serial) i++;
    if (at != sent[i].at || w->serial != sent[i].serial) hook_state(w->serial);
    sent[i].serial = w->serial; sent[i].at = at;
}
static void live_start(void)
{
    if (L->live.active) return;
    memset(&L->live, 0, sizeof L->live); L->live.active = true; L->live.steps = -1; L->live.until = now_ms() + LIVE_MS;
    send_ml_ctl(0, SVC_LIVE_STEPS, 0, true); send_ml_ctl(0, SVC_LIVE_HR, 0, true);
}
static void live_finish(void)
{
    if (!L->live.active) return;
    L->live.active = false;
    printf("LIVE steps=%ld hr=%u\n", (long)L->live.steps, L->live.hr);
    if (L->conn != BLE_HS_CONN_HANDLE_NONE) {
        if (L->live.h_steps) send_ml_ctl(2, SVC_LIVE_STEPS, L->live.h_steps, true);
        if (L->live.h_hr) send_ml_ctl(2, SVC_LIVE_HR, L->live.h_hr, true);
    }
    watch_t w;
    if (!watches_get(L->serial, &w)) return;
    if (time_set && (L->live.steps >= 0 || L->live.hr)) { w.tz_min = (int32_t)tz_offset / 60; health_live(&w, unix_now(), L->live.steps, L->live.hr); watches_put(&w); }
    send_state(&w);
}
static void live_registered(uint16_t svc, uint8_t status, uint8_t h)
{
    if (status) return;
    if (!L->live.active) { send_ml_ctl(2, svc, h, true); return; }     /* too late */
    if (svc == SVC_LIVE_STEPS) L->live.h_steps = h; else L->live.h_hr = h;
}
static bool live_data(const uint8_t *d, size_t n)
{
    if (!L->live.active || !d[0]) return false;
    if (d[0] == L->live.h_steps) { if (n >= 5) L->live.steps = rd32(d + 1); }
    else if (d[0] == L->live.h_hr) { if (n >= 3 && d[2] && d[2] != 0xff) L->live.hr = d[2]; }
    else return false;
    if (L->live.steps >= 0 && L->live.hr) live_finish();
    return true;
}

static void sync_finish(const char *why)
{
    if (cur.f) { fclose(cur.f); cur.f = NULL; }
    free(cur.dir); cur.dir = NULL; cur.active = false;
    if (sync_running) {
        sync_running = false; syncing = NULL;
        bool done = !strcmp(why, "done");
        printf("SYNC_END %s ok=%d fail=%d skip=%d watch=%lu\n", why, stat_ok, stat_fail, stat_skip, (unsigned long)L->serial);
        send_sysevent(SYSEV_SYNC_COMPLETE);
        if (done) last_sync_unix = time_set ? unix_now() : 0;
        if (L->serial && done) {
            watch_t w = { 0 };
            if (!watches_get(L->serial, &w)) { w.serial = L->serial; w.tz_min = (int32_t)tz_offset / 60; }
            if (L->product) w.product = L->product;
            if (time_set) w.last_sync = last_sync_unix;
            watches_put(&w);
            if (cfg_health) live_start(); else send_state(&w);     /* live_finish sends the state too */
            make_room(0);
        }
        L->sync_at = now_ms() + (L->sync_again ? 1000 : done ? AUTO_SYNC_PERIOD_MS : RETRY_SYNC_MS);
        L->sync_again = false;
    }
}

enum { TR_OK, TR_RESEND, TR_ABORT, TR_CRC, TR_OFFSET };     /* our answer to a chunk */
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
    if (archive_next()) return;
    L->archive_once = false;
    sync_finish("done");
}

static void start_sync(void)
{
    if (!L->init_done || syncing == L) { printf("sync: %s\n", L->init_done ? "already running" : "not initialised"); return; }
    if (sync_running) { L->sync_at = now_ms() + 2000; return; }         /* after the other watch */
    if (ble_gap_disc_active()) ble_gap_disc_cancel();                   /* leaves the radio to the transfer */
    sync_running = true; syncing = L; L->sync_at = 0; q_head = q_tail = 0; stat_ok = stat_fail = stat_skip = 0; arch_n = arch_i = arch_ok = arch_bad = 0; arch_ms = 0;
    memset(&cur, 0, sizeof cur);
    cur.active = true; cur.is_dir = true; cur.last_ms = now_ms(); strcpy(cur.name, "DIRECTORY");
    printf("SYNC_START watch=%lu\n", (unsigned long)L->serial);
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
    int asked = 0;
    for (size_t i = 0; i + 16 <= n; i += 16) {
        entry_t e = { .idx = rd16(d + i), .dtype = d[i + 2], .sub = d[i + 3], .size = rd32(d + i + 8), .ts = rd32(d + i + 12) };
        uint16_t number = rd16(d + i + 4); uint8_t sflags = d[i + 6], fflags = d[i + 7];
        bool w = wanted(e.dtype, e.sub);
        bool have = w && have_file(&e);
        if (w && !have && stored_size(&e) < 0) { char name[40]; entry_name(&e, name, sizeof name); have = sent_has(L->serial, name, e.size); }     /* deleted to make room */
        if (!w || have) netlog_mute(true);          /* the whole list would push everything else out of the log */
        printf("DIRENT idx=%u type=%u/%u num=%u sflags=0x%02x fflags=0x%02x size=%lu ts=%lu%s\n", e.idx, e.dtype, e.sub, number, sflags, fflags,
               (unsigned long)e.size, (unsigned long)e.ts, w ? " *" : "");
        netlog_mute(false);
        /* number 65535 is one file that is written over and over, not one of a series */
        if (have && (cfg_archive || L->archive_once) && !(fflags & FILE_ARCHIVED) && number != 0xffff && arch_n < 128) {
            char name[40]; hook_t h; entry_name(&e, name, sizeof name);
            if (!hook_active(HOOK_FILES, L->serial, &h) || sent_has(L->serial, name, e.size)) arch_[arch_n++] = e.idx;
            else if (asked < 20 && have_file(&e) && !hook_waiting(name)) { hook_file(L->serial, name); asked++; }     /* not on record: once more, to be sure */
        }
        if (have) { stat_skip++; w = false; }
        if (w && q_tail - q_head < 128) queue_[q_tail++ % 128] = e;
        else if (w) L->sync_again = true;       /* the rest in another run */
    }
    qsort(queue_, q_tail, sizeof *queue_, by_age);              /* q_head is 0 here */
}

static void on_download_response(const uint8_t *p, size_t n)
{
    /* p: status, dlstatus, size(4) */
    if (syncing != L || !cur.active) return;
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
    if (syncing != L || !cur.active || !cur.got_resp) {
        /* From a transfer that is over for us. The watch repeats it until it gets an answer, and refuses others until then. */
        bool got_it = L->finished && off + dl == L->finished;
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
        L->finished = cur.size;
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
    if (L->init_done) return;
    L->init_done = true;
    printf("INIT_DONE\n");
    L->sync_at = now_ms() + 3000;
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
    case GFDI_SET_FILE_FLAG: if (q[0] != ST_ACK || (qn > 1 && q[1])) printf("SET_FILE_FLAG refused status=%d code=%d\n", q[0], qn > 1 ? q[1] : -1); on_archived(q[0] == ST_ACK && (qn < 2 || !q[1])); break;
    default: printf("RESPONSE to %u status=%d\n", orig, q[0]); break;
    }
}

/* ---------------------------------------------------------------- protobuf transport (GFDI 5043/5044) */
#define PB_MAX 6144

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
    pbhttp_handle(L->serial, req, d, n);
}

static void on_protobuf(const uint8_t *p, size_t n)
{
    if (n < 14) { send_ack(GFDI_PROTOBUF_REQUEST, ST_ACK); return; }
    uint16_t req = rd16(p); uint32_t off = rd32(p + 2), total = rd32(p + 6), clen = rd32(p + 10);
    const uint8_t *d = p + 14; if (clen > n - 14) clen = n - 14;
    if (off == 0 && clen == total) { send_ack(GFDI_PROTOBUF_REQUEST, ST_ACK); pb_complete(req, d, clen); return; }
    /* chunked */
    if (off == 0) { free(L->pbrx.buf); L->pbrx.buf = total <= PB_MAX ? malloc(total) : NULL; L->pbrx.active = L->pbrx.buf != NULL; L->pbrx.req = req; L->pbrx.total = total; L->pbrx.got = 0; }
    if (!L->pbrx.active || L->pbrx.req != req || off != L->pbrx.got || off + clen > L->pbrx.total) {
        uint8_t b[24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
        gfdi_put16(&m, GFDI_PROTOBUF_REQUEST); gfdi_put8(&m, ST_ACK); gfdi_put16(&m, req); gfdi_put32(&m, off); gfdi_put8(&m, 1); gfdi_put8(&m, 102);
        send_gfdi(b, gfdi_msg_finish(&m));
        return;
    }
    memcpy(L->pbrx.buf + off, d, clen); L->pbrx.got += clen;
    send_pb_status(req, off);
    if (L->pbrx.got == L->pbrx.total) { pb_complete(req, L->pbrx.buf, L->pbrx.total); free(L->pbrx.buf); L->pbrx.buf = NULL; L->pbrx.active = false; }
}

/* ---- protobuf responses to the watch: sent in 375-byte chunks, next chunk after the watch's status */
#define PB_CHUNK 375

static void pbtx_chunk(void)
{
    uint32_t len = L->pbtx.it.total - L->pbtx.off; if (len > PB_CHUNK) len = PB_CHUNK;
    uint8_t b[PB_CHUNK + 24]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_PROTOBUF_RESPONSE);
    gfdi_put16(&m, L->pbtx.it.req); gfdi_put32(&m, L->pbtx.off); gfdi_put32(&m, L->pbtx.it.total); gfdi_put32(&m, len);
    gfdi_putbytes(&m, L->pbtx.it.buf + L->pbtx.off, len);
    L->pbtx.last_ms = now_ms();
    send_gfdi(b, gfdi_msg_finish(&m));
}
static void pbtx_start_next(void)
{
    if (L->pbtx.active || L->pbq_n == 0) return;
    L->pbtx.it = L->pbq[0]; memmove(L->pbq, L->pbq + 1, (--L->pbq_n) * sizeof L->pbq[0]);
    L->pbtx.active = true; L->pbtx.off = 0;
    printf("PBTX start req=%u total=%lu\n", L->pbtx.it.req, (unsigned long)L->pbtx.it.total);
    pbtx_chunk();
}
static void pbtx_done(const char *why)
{
    printf("PBTX end req=%u %s\n", L->pbtx.it.req, why);
    free(L->pbtx.it.buf); L->pbtx.active = false;
    pbtx_start_next();
}
static void pbtx_on_status(const uint8_t *q, size_t qn)   /* RESPONSE to 5044: status, reqId, offset, chunkStatus, code */
{
    if (qn < 9 || !L->pbtx.active) return;
    uint16_t req = rd16(q + 1); uint32_t off = rd32(q + 3);
    if (q[0] != ST_ACK || q[7] != 0 || q[8] != 0 || req != L->pbtx.it.req) { printf("PBTX status problem st=%u chunk=%u code=%u\n", q[0], q[7], q[8]); if (req == L->pbtx.it.req) pbtx_done("aborted"); return; }
    if (L->pbtx.it.total <= off + PB_CHUNK) { pbtx_done("complete"); return; }
    L->pbtx.off = off + PB_CHUNK; pbtx_chunk();
}
/* "Find my watch": it vibrates and sounds until it is told to stop. A notification itself is only as loud as the watch's
 * own settings make it, and has no field to change that. */
#define RING_MS 3000
#define CAP_FIND_MY_WATCH 9
static void send_ring(bool on)
{
    static uint16_t req;
    static const uint8_t start[] = { 0x62, 4, 0x0a, 2, 0x08, RING_MS / 1000 + 2 };     /* stops by itself after that, should the link break */
    static const uint8_t stop[] = { 0x62, 2, 0x1a, 0 };
    size_t n = on ? sizeof start : sizeof stop;
    uint8_t b[40]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_PROTOBUF_REQUEST);
    gfdi_put16(&m, req = (req + 1) & 0x7fff); gfdi_put32(&m, 0); gfdi_put32(&m, n); gfdi_put32(&m, n); gfdi_putbytes(&m, on ? start : stop, n);
    send_gfdi(b, gfdi_msg_finish(&m));
    L->ring_until = on ? now_ms() + RING_MS : 0;
    printf("RING %s\n", on ? "start" : "stop");
}

void gfdi_send_pb_response(uint32_t watch, uint16_t req, uint8_t *buf, size_t len)
{
    if (req >= 0xFF00) {                       /* self-test: dump instead of transmitting */
        printf("PBTEST_RESPONSE %u ", (unsigned)len);
        for (size_t i = 0; i < len; i++) printf("%02x", buf[i]);
        printf("\n"); free(buf); return;
    }
    for (int i = 0; i < LINKS; i++) {
        if (!links[i].used || links[i].serial != watch) continue;
        pbtx_item_t it = { req, buf, len };
        ev_t e; e.kind = EV_PBTX; e.link = i; e.len = sizeof it; memcpy(e.d, &it, sizeof it);
        if (xQueueSend(evq, &e, pdMS_TO_TICKS(2000)) != pdTRUE) break;
        return;
    }
    free(buf);                                  /* it has gone meanwhile */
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
        L->serial = n >= 8 ? rd32(p + 4) : 0; L->product = n >= 4 ? rd16(p + 2) : 0;
        printf("DEVINFO unit=%lu\n", (unsigned long)L->serial);
        notify_set_watch(L->serial);
        if (L->serial) {                        /* from here on it is known, with its address */
            watch_t w = { 0 };
            if (!watches_get(L->serial, &w)) { w.serial = L->serial; w.tz_min = (int32_t)tz_offset / 60; }
            w.product = L->product; memcpy(w.addr, L->addr, 6); watches_put(&w);
        }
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
        L->can_ring = n > 1 + CAP_FIND_MY_WATCH / 8 && p[0] > CAP_FIND_MY_WATCH / 8 && (p[1 + CAP_FIND_MY_WATCH / 8] >> (CAP_FIND_MY_WATCH % 8) & 1);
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
            if (wanted(e.dtype, e.sub)) { if (syncing == L) L->sync_again = true; else L->sync_at = now_ms() + 1000; }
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

static uint8_t dec_tmp[DEC_SIZE];       /* only used within a call */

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
            if (svc == SVC_GFDI && st == 0) { L->gfdi_handle = h; gfdi_decoder_reset(&L->decoder); printf("GFDI_READY\n"); }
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
    if (d[0] == L->gfdi_handle) gfdi_decoder_feed(&L->decoder, d + 1, n - 1);
    else if (!live_data(d, n)) printf("ML data for unknown handle 0x%02x (%u bytes)\n", d[0], (unsigned)n);
}

static void reset_link(void)
{
    notify_link_down();
    live_finish();
    L->ring_until = 0; L->can_ring = false;
    L->gfdi_handle = -1; L->init_done = false; L->sync_at = 0; L->sync_again = false; L->finished = 0;
    if (L->pbtx.active) { free(L->pbtx.it.buf); L->pbtx.active = false; }
    while (L->pbq_n > 0) free(L->pbq[--L->pbq_n].buf);
    free(L->pbrx.buf); memset(&L->pbrx, 0, sizeof L->pbrx);
    if (syncing == L) {
        printf("SYNC_END gone ok=%d fail=%d skip=%d watch=%lu\n", stat_ok, stat_fail, stat_skip, (unsigned long)L->serial);
        if (cur.f) fclose(cur.f);
        if (cur.active && !cur.is_dir) unlink(PART_FILE);
        free(cur.dir); memset(&cur, 0, sizeof cur); arch_n = arch_i = 0; arch_ms = 0;
        q_head = q_tail = 0; sync_running = false; syncing = NULL;
    }
    L->serial = 0; L->product = 0; L->archive_once = false;
    free(L->dec_buf); L->dec_buf = NULL;
    L->used = false;                            /* last: a new connection can have it now */
}

static void stamp(notify_t *n)
{
    time_t t = (time_t)unix_now() + (int32_t)tz_offset; struct tm tm; gmtime_r(&t, &tm);
    strftime(n->when, sizeof n->when, "%Y%m%dT%H%M%S", &tm);
}
static struct { uint32_t watch, id; char answer[12]; } answers[WATCHES_MAX];   /* the last one of each watch, for the web UI */
static portMUX_TYPE answer_mux = portMUX_INITIALIZER_UNLOCKED;
bool app_notify_answer(uint32_t watch, uint32_t *id, char answer[12])
{
    bool any = false;
    portENTER_CRITICAL(&answer_mux);
    for (int i = 0; i < WATCHES_MAX; i++) if (watch && answers[i].watch == watch) { *id = answers[i].id; memcpy(answer, answers[i].answer, 12); any = true; }
    portEXIT_CRITICAL(&answer_mux);
    return any;
}
static void on_answer(const notify_t *n, const char *answer)
{
    portENTER_CRITICAL(&answer_mux);
    int i = 0; while (i < WATCHES_MAX - 1 && answers[i].watch && answers[i].watch != n->watch) i++;
    answers[i].watch = n->watch; answers[i].id = n->id; strlcpy(answers[i].answer, answer, sizeof answers[i].answer);
    portEXIT_CRITICAL(&answer_mux);
    printf("NOTIFY watch=%lu id=%lu answer=%s\n", (unsigned long)n->watch, (unsigned long)n->id, answer);
    if (L->ring_until) send_ring(false);
    if (n->reply[0]) pbhttp_answer(n->reply, n->watch, n->id, answer);
}

static void handle_cmd(char *line)
{
    if (!strncmp(line, "sync", 4) && (!line[4] || line[4] == ' ')) {      /* all, or the one with this serial number */
        uint32_t one = strtoul(line + 4, NULL, 10);
        EACH_LINK if (L->init_done && (!one || L->serial == one)) start_sync();
    }
    else if (!strcmp(line, "ls")) list_files();
    else if (!strncmp(line, "dump ", 5)) dump_file(line + 5);
    else if (!strncmp(line, "get ", 4)) get_chunk(line + 4);
    else if (!strncmp(line, "rm ", 3)) remove_files(line + 3);
    else if (!strncmp(line, "archive once ", 13)) {         /* on one watch, to try it */
        uint32_t one = strtoul(line + 13, NULL, 10); bool found = false;
        EACH_LINK if (one && L->serial == one && L->init_done) { found = L->archive_once = true; L->sync_at = now_ms(); }
        printf("archive once: %s\n", found ? "with the next sync" : "this watch is not connected");
    }
    else if (!strncmp(line, "archive ", 8)) { cfg_archive = atoi(line + 8); cfg_save("archive", cfg_archive); printf("archive=%d\n", cfg_archive); }
    else if (!strncmp(line, "alltypes ", 9)) { cfg_all_types = atoi(line + 9); cfg_save("alltypes", cfg_all_types); printf("alltypes=%d\n", cfg_all_types); }
    else if (!strncmp(line, "autodump ", 9)) { cfg_auto_dump = atoi(line + 9); cfg_save("autodump", cfg_auto_dump); printf("autodump=%d\n", cfg_auto_dump); }
    else if (!strncmp(line, "netdebug ", 9)) { cfg_net_debug = atoi(line + 9); cfg_save("netdebug", cfg_net_debug); printf("netdebug=%d\n", cfg_net_debug); }
    else if (!strncmp(line, "health ", 7)) { cfg_health = atoi(line + 7); cfg_save("health", cfg_health); printf("health=%d\n", cfg_health); }
    else if (!strncmp(line, "legacy ", 7)) { cfg_legacy = atoi(line + 7); notify_set_legacy(cfg_legacy); cfg_save("legacy", cfg_legacy); printf("legacy=%d\n", cfg_legacy); }
    else if (!strncmp(line, "notify ", 7)) {        /* a try from the console; the answer is printed */
        EACH_LINK if (L->init_done) {
            notify_t n = { .watch = L->serial, .id = 1, .body = "Have you done this?", .yes = "Done", .no = "Not yet" };
            strlcpy(n.title, line + 7, sizeof n.title); stamp(&n); notify_add(&n);
            printf("notify watch=%lu %s\n", (unsigned long)L->serial, notify_enabled() ? "sent" : "waits: the watch did not ask for notifications");
        }
    }
    else if (!strncmp(line, "autoupdate ", 11)) { cfg_auto_update = atoi(line + 11); cfg_save("autoupdate", cfg_auto_update); printf("autoupdate=%d\n", cfg_auto_update); }
    else if (!strcmp(line, "status")) {
        printf("STATUS heap=%lu sync=%d watches=%d\n", (unsigned long)esp_get_free_heap_size(), sync_running, nknown);
        for (link_t *l = links; l < links + LINKS; l++) if (l->used)
            printf("LINK %d watch=%lu mtu=%u gfdi=%d init=%d next sync in %ds\n", (int)(l - links), (unsigned long)l->serial, l->mtu, l->gfdi_handle, l->init_done, l->sync_at ? (int)((l->sync_at - now_ms()) / 1000) : -1);
    }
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
 * To every watch, once a day and by day. One that is not here gets it when it connects. */
#define WARN_ID      4000000001u
#define WARN_EVERY_S (24 * 3600)
static uint32_t up_now(void) { return now_ms() / 1000; }
static void warn_tick(void)
{
    static struct { uint32_t serial, at, up; } warned[WATCHES_MAX];        /* at: unix, or 0 and up: uptime */
    static int64_t look_ms;
    if (now_ms() < look_ms || sync_running) return;
    look_ms = now_ms() + 5000;
    int h = hook_failing(), hour = (unix_now() + (int32_t)tz_offset) / 3600 % 24;
    EACH_LINK {
        if (!L->serial || !L->init_done || !notify_enabled()) continue;
        if (!h) { notify_remove(L->serial, WARN_ID); continue; }
        if (time_set && (hour < 8 || hour >= 21)) continue;
        int i = 0; while (i < WATCHES_MAX - 1 && warned[i].serial && warned[i].serial != L->serial) i++;
        nvs_handle_t nv; char k[16]; snprintf(k, sizeof k, "s%08lx", (unsigned long)L->serial);
        if (warned[i].serial != L->serial) {
            memset(&warned[i], 0, sizeof warned[i]); warned[i].serial = L->serial;
            if (nvs_open("warn", NVS_READONLY, &nv) == ESP_OK) { nvs_get_u32(nv, k, &warned[i].at); nvs_close(nv); }
        }
        if (warned[i].up && up_now() - warned[i].up < WARN_EVERY_S) continue;
        if (warned[i].at && time_set && unix_now() - warned[i].at < WARN_EVERY_S) continue;
        uint32_t d; notify_t n = { .watch = L->serial, .id = WARN_ID, .title = "Uploads have stopped" };
        snprintf(n.body, sizeof n.body, "The Garmin bridge has not uploaded anything for %d hours. %d waiting. Check its Wi-Fi and the webhook.", h, hook_queue(&d));
        stamp(&n); notify_add(&n);
        warned[i].up = up_now(); warned[i].at = time_set ? unix_now() : 0;
        if (warned[i].at && nvs_open("warn", NVS_READWRITE, &nv) == ESP_OK) { nvs_set_u32(nv, k, warned[i].at); nvs_commit(nv); nvs_close(nv); }
        printf("WARN sent to watch %lu\n", (unsigned long)L->serial);
    }
}

#define SETUP_MS (90 * 1000)            /* a connection that is of no use after that makes room */
static void tick(void)
{
    bool live = false;
    if (now_ms() - last_rescan_ms > 15000) rescan();
    if (syncing && cur.active && now_ms() - cur.last_ms > 30000) {
        select_link(syncing);
        printf("SYNC_TIMEOUT %s off=%lu\n", cur.name, (unsigned long)cur.off);
        if (cur.got_resp) transfer_ack(TR_ABORT, cur.off);
        file_done(false);
    }
    if (syncing && arch_ms && now_ms() - arch_ms > 10000) { select_link(syncing); on_archived(false); }
    EACH_LINK {
        if (L->ring_until && now_ms() >= L->ring_until) send_ring(false);
        if (L->pbtx.active && now_ms() - L->pbtx.last_ms > 10000) pbtx_done("timeout");
        if (L->live.active && now_ms() > L->live.until) live_finish();
        live |= L->live.active;
        if (!L->init_done && !L->need_pin && L->conn != BLE_HS_CONN_HANDLE_NONE && now_ms() - L->since_ms > SETUP_MS) {
            printf("LINK %d was never set up\n", (int)(L - links)); L->since_ms = now_ms();
            ble_gap_terminate(L->conn, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
    link_t *next = NULL;                        /* the one that has waited longest */
    for (link_t *l = links; l < links + LINKS; l++) if (l->used && l->init_done && l->sync_at && now_ms() >= l->sync_at && (!next || l->sync_at < next->sync_at)) next = l;
    if (next && !sync_running && !live) { select_link(next); start_sync(); }
    if (!sync_running && !live) hook_tick();
    warn_tick();
}
static void gfdi_task(void *arg)
{
    static ev_t ev; int64_t tick_ms = 0;
    learn_stored();
    for (;;) {
        gfdi_alive_ms = now_ms();
        if (now_ms() - tick_ms >= 500) { tick(); tick_ms = now_ms(); }
        if (xQueueReceive(evq, &ev, pdMS_TO_TICKS(250)) != pdTRUE) continue;
        if (ev.link < LINKS) select_link(&links[ev.link]);
        switch (ev.kind) {
        case EV_NOTIFY: if (L->dec_buf) on_ml_packet(ev.d, ev.len); break;
        case EV_LINK_UP:
            if (!L->dec_buf && (L->dec_buf = malloc(DEC_SIZE))) gfdi_decoder_init(&L->decoder, L->dec_buf, dec_tmp, DEC_SIZE, on_frame, NULL);
            if (!L->dec_buf) { printf("LINK_UP out of memory\n"); ble_gap_terminate(L->conn, BLE_ERR_REM_USER_CONN_TERM); break; }
            printf("LINK_UP %d sending close-all\n", ev.link); send_ml_ctl(5, 0, 0, false); break;
        case EV_DISC: reset_link(); break;
        case EV_PBTX: { pbtx_item_t it; memcpy(&it, ev.d, sizeof it);
            if (L->gfdi_handle < 0) { free(it.buf); break; }
            if (L->pbq_n < 4) { L->pbq[L->pbq_n++] = it; pbtx_start_next(); } else free(it.buf);
            break; }
        case EV_TELL: { notify_t *n; memcpy(&n, ev.d, sizeof n); stamp(n);
            bool here = false;
            EACH_LINK if (L->serial == n->watch) { here = true; notify_add(n); if (n->alert && L->can_ring) send_ring(true); break; }
            if (!here) notify_add(n);                       /* it just left: waits until it is back */
            free(n); break; }
        case EV_UNTELL: { uint32_t x[2]; memcpy(x, ev.d, sizeof x); bool here = false;
            EACH_LINK if (L->serial == x[0]) { here = true; notify_remove(x[0], x[1]); }
            if (!here) notify_remove(x[0], x[1]);           /* it waits for a watch that is away */
            break; }
        case EV_CMD: ev.d[ev.len] = 0; handle_cmd((char *)ev.d); break;
        }
    }
}

#define NO_LINK 255
static void post_link(ev_kind_t k, int link, const void *d, size_t n)
{
    ev_t t; t.kind = k; t.link = link; t.len = n > 511 ? 511 : n;
    if (n) memcpy(t.d, d, t.len);
    xQueueSend(evq, &t, pdMS_TO_TICKS(1000));
}
static void post(ev_kind_t k, const void *d, size_t n) { post_link(k, NO_LINK, d, n); }

/* ---------------------------------------------------------------- BLE links: NimBLE host task */
static int gap_event(struct ble_gap_event *ev, void *arg);
static link_t *link_of(uint16_t ch)
{
    for (link_t *l = links; l < links + LINKS; l++) if (l->used && l->conn == ch) return l;
    return NULL;
}
static bool linked(const uint8_t *a)
{
    for (link_t *l = links; l < links + LINKS; l++) if (l->used && !memcmp(l->addr, a, 6)) return true;
    return false;
}
static link_t *free_link(void)
{
    for (link_t *l = links; l < links + LINKS; l++) if (!l->used) return l;
    return NULL;
}
/* A watch at the edge of the range would be tried again and again, which costs its battery and everybody's radio time. So
 * after each attempt that came to nothing it is left alone for longer, up to five minutes. */
static struct { uint8_t a[6]; int fails; int64_t until; } backoff[LINKS + 1];
static void attempt_failed(const uint8_t *a)
{
    int i = 0; while (i < LINKS && backoff[i].fails && memcmp(backoff[i].a, a, 6)) i++;
    if (memcmp(backoff[i].a, a, 6)) { memcpy(backoff[i].a, a, 6); backoff[i].fails = 0; }
    if (backoff[i].fails < 10) backoff[i].fails++;
    backoff[i].until = now_ms() + (backoff[i].fails > 2 ? 30000 * backoff[i].fails : 3000);
}
static bool backed_off(const uint8_t *a)
{
    for (int i = 0; i <= LINKS; i++) if (backoff[i].fails && !memcmp(backoff[i].a, a, 6)) return now_ms() < backoff[i].until;
    return false;
}
static bool is_known(const uint8_t *a) { for (int i = 0; i < nknown; i++) if (!memcmp(known[i].val, a, 6)) return true; return false; }
static void known_refresh(void)
{
    ble_addr_t p[LINKS]; int n = 0;
    if (ble_store_util_bonded_peers(p, &n, LINKS)) return;
    nknown = 0; for (int i = 0; i < n; i++) known[i] = p[i];
    nknown = n;
    if (have_target && !is_known(target.val)) { known[n] = target; nknown = n + 1; }
}

static int cccd_cb(uint16_t ch, const struct ble_gatt_error *e, struct ble_gatt_attr *a, void *arg)
{
    link_t *l = link_of(ch);
    printf("CCCD write status=%d\n", e->status);
    if (e->status == 0 && l) post_link(EV_LINK_UP, l - links, NULL, 0);
    return 0;
}

static void disc_next_chrs(link_t *l);
static int chr_cb(uint16_t ch, const struct ble_gatt_error *e, const struct ble_gatt_chr *c, void *arg)
{
    link_t *l = link_of(ch);
    if (!l) return 0;
    if (e->status == 0) {
        char s[BLE_UUID_STR_LEN]; ble_uuid_to_str(&c->uuid.u, s);
        unsigned id;
        if (sscanf(s, "6a4e%4x-", &id) == 1 && !strcmp(s + 8, "-667b-11e3-949a-0800200c9a66")) {
            if (id >= 0x2810 && id < 0x2810 + ML_PAIRS) l->ml_rx[id - 0x2810] = c->val_handle;
            if (id >= 0x2820 && id < 0x2820 + ML_PAIRS) l->ml_tx[id - 0x2820] = c->val_handle;
        }
    } else if (e->status == BLE_HS_EDONE) { l->cur_svc++; disc_next_chrs(l); }
    return 0;
}
static void disc_next_chrs(link_t *l)
{
    if (l->cur_svc >= l->nsvc) {
        int i = 0;
        while (i < ML_PAIRS && !(l->ml_rx[i] && l->ml_tx[i])) i++;   /* first complete pair, as Gadgetbridge does */
        if (i == ML_PAIRS) { printf("GATT_DONE no Multi-Link characteristics in %d services: watch not supported\n", l->nsvc); return; }
        l->rx = l->ml_rx[i]; l->tx = l->ml_tx[i];
        printf("GATT_DONE pair=%04x/%04x rx=%u tx=%u\n", 0x2810 + i, 0x2820 + i, l->rx, l->tx);
        uint8_t on[2] = {1, 0}; ble_gattc_write_flat(l->conn, l->rx + 1, on, 2, cccd_cb, NULL);
        return;
    }
    ble_gattc_disc_all_chrs(l->conn, l->svcs[l->cur_svc].s, l->svcs[l->cur_svc].e, chr_cb, NULL);
}
static int svc_cb(uint16_t ch, const struct ble_gatt_error *e, const struct ble_gatt_svc *s, void *arg)
{
    link_t *l = link_of(ch);
    if (!l) return 0;
    if (e->status == 0) { if (l->nsvc < MAX_SVC) { l->svcs[l->nsvc].s = s->start_handle; l->svcs[l->nsvc].e = s->end_handle; l->nsvc++; } }
    else if (e->status == BLE_HS_EDONE) { l->cur_svc = 0; disc_next_chrs(l); }
    return 0;
}

/* The radio is shared by Wi-Fi, the connections and the search for the other watches. Somebody who is adding a watch gets all
 * of it; otherwise it listens 60 of every 100 ms while no watch is connected, and 30 with one. */
static volatile int64_t near_until;     /* ms; the list of nearby watches is being looked at */
static bool anybody_missing(void)
{
    for (int i = 0; i < nknown; i++) if (!linked(known[i].val)) return true;
    return false;
}
static void start_scan(void)
{
    bool near = now_ms() < near_until, some = false;
    if (ble_gap_disc_active() || ble_gap_conn_active()) return;
    if (!near && (!anybody_missing() || sync_running)) return;
    for (link_t *l = links; l < links + LINKS; l++) some |= l->used;
    struct ble_gap_disc_params p = { .passive = 0, .filter_duplicates = 1 };
    if (!near) { p.itvl = 160; p.window = some ? 48 : 96; }     /* of 0.625 ms */
    ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &p, gap_event, NULL);
}
static void rescan(void)
{
    /* controller-side duplicate filtering hides devices already seen: restart the scan to see them again */
    if (!ble_hs_synced() || ble_gap_conn_active()) return;
    last_rescan_ms = now_ms();
    if (ble_gap_disc_active()) ble_gap_disc_cancel();
    start_scan();
}

static uint8_t trying[6];
static void on_disc(const struct ble_gap_disc_desc *d)
{
    disc_count++;
    struct ble_hs_adv_fields f;
    if (ble_hs_adv_parse_fields(&f, d->data, d->length_data) == 0) {
        char name[24] = "";
        if (f.name && f.name_len) { int n = f.name_len < 23 ? f.name_len : 23; memcpy(name, f.name, n); name[n] = 0; }
        bool garmin = (f.mfg_data_len >= 2 && f.mfg_data[0] == 0x87 && f.mfg_data[1] == 0x00) || strcasestr(name, "garmin") || strcasestr(name, "forerunner");
        int slot = -1, oldest = 0;
        for (int i = 0; i < 8; i++) {
            if (memcmp(near_[i].a.val, d->addr.val, 6) == 0 && near_[i].seen_ms) { slot = i; break; }
            if (near_[i].seen_ms < near_[oldest].seen_ms) oldest = i;
        }
        if (slot < 0 && garmin) slot = oldest;
        if (slot >= 0) {
            near_[slot].a = d->addr; near_[slot].rssi = d->rssi; near_[slot].seen_ms = now_ms(); near_[slot].garmin = garmin;
            if (name[0]) strlcpy(near_[slot].name, name, sizeof near_[slot].name);
        }
    }
    if (!is_known(d->addr.val) || linked(d->addr.val) || sync_running || !free_link() || (backed_off(d->addr.val) && now_ms() >= near_until)) return;
    printf("FOUND watch ..%02x:%02x rssi=%d\n", d->addr.val[1], d->addr.val[0], d->rssi);
    ble_gap_disc_cancel();
    int rc = ble_gap_connect(own_addr_type, &d->addr, 10000, NULL, gap_event, NULL);
    if (rc) { printf("connect rc=%d\n", rc); start_scan(); } else memcpy(trying, d->addr.val, 6);
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    link_t *l;
    switch (ev->type) {
    case BLE_GAP_EVENT_DISC: on_disc(&ev->disc); break;
    case BLE_GAP_EVENT_CONNECT: {
        printf("CONNECT status=%d\n", ev->connect.status);
        struct ble_gap_conn_desc d;
        if (ev->connect.status == 0 && ble_gap_conn_find(ev->connect.conn_handle, &d) == 0) {
            if (!(l = free_link())) { ble_gap_terminate(ev->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM); break; }
            l->conn = ev->connect.conn_handle; l->mtu = 23; l->rx = l->tx = 0; l->need_pin = false; l->nsvc = 0; l->since_ms = now_ms();
            memcpy(l->addr, d.peer_id_addr.val, 6);
            memset(l->ml_rx, 0, sizeof l->ml_rx); memset(l->ml_tx, 0, sizeof l->ml_tx);
            l->used = true;
            printf("LINK %d security_initiate rc=%d\n", (int)(l - links), ble_gap_security_initiate(l->conn));
        } else attempt_failed(trying);
        start_scan();
        break;
    }
    case BLE_GAP_EVENT_DISCONNECT:
        l = link_of(ev->disconnect.conn.conn_handle);
        printf("DISCONNECT reason=%d (0x%x) link=%d\n", ev->disconnect.reason, ev->disconnect.reason, l ? (int)(l - links) : -1);
        if (l) {
            if (!l->init_done) attempt_failed(l->addr);
            else for (int i = 0; i <= LINKS; i++) if (!memcmp(backoff[i].a, l->addr, 6)) backoff[i].fails = 0;
            l->conn = BLE_HS_CONN_HANDLE_NONE; l->need_pin = false; post_link(EV_DISC, l - links, NULL, 0);
        }
        last_rescan_ms = now_ms() - 14000;      /* look for it in a second */
        break;
    case BLE_GAP_EVENT_PASSKEY_ACTION:
        printf("PASSKEY_ACTION action=%d\n", ev->passkey.params.action);
        if (ev->passkey.params.action == BLE_SM_IOACT_INPUT && (l = link_of(ev->passkey.conn_handle))) { l->need_pin = true; printf("NEED_PIN\n"); }
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        printf("ENC_CHANGE status=%d\n", ev->enc_change.status);
        if ((l = link_of(ev->enc_change.conn_handle))) l->need_pin = false;
        if (ev->enc_change.status == 0) {
            struct ble_gap_conn_desc d; ble_gap_conn_find(ev->enc_change.conn_handle, &d);
            printf("encrypted=%d authenticated=%d bonded=%d\n", d.sec_state.encrypted, d.sec_state.authenticated, d.sec_state.bonded);
            known_refresh();
            ble_gattc_exchange_mtu(ev->enc_change.conn_handle, NULL, NULL);
        }
        break;
    case BLE_GAP_EVENT_MTU:
        printf("MTU %d\n", ev->mtu.value);
        if (!(l = link_of(ev->mtu.conn_handle))) break;
        l->mtu = ev->mtu.value; l->nsvc = 0; ble_gattc_disc_all_svcs(l->conn, svc_cb, NULL);
        break;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        l = link_of(ev->notify_rx.conn_handle);
        if (!l || ev->notify_rx.attr_handle != l->rx) break;
        uint8_t buf[512]; uint16_t n = OS_MBUF_PKTLEN(ev->notify_rx.om);
        if (n > sizeof buf) n = sizeof buf;
        os_mbuf_copydata(ev->notify_rx.om, 0, n, buf);
        post_link(EV_NOTIFY, l - links, buf, n);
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
    known_refresh();
    printf("SYNCED looking for %d watches\n", nknown);
    start_scan();
}
static void host_task(void *p) { nimble_port_run(); nimble_port_freertos_deinit(); }

/* ---------------------------------------------------------------- serial commands */
static void run_line(char *line)
{
    if (!strncmp(line, "pin ", 4)) app_enter_pin(strtoul(line + 4, NULL, 10));
    else if (!strcmp(line, "unbond")) app_unbond();
    else if (!strncmp(line, "forget ", 7)) printf("forget %s\n", app_forget(line + 7) ? "ok" : "not paired");
    else if (!strcmp(line, "disc")) app_disconnect("");
    else if (!strncmp(line, "pbtest ", 7)) { char u[200]; sscanf(line + 7, "%199s", u); pbhttp_selftest(u, strstr(line, " post") != NULL); }
    else if (!strncmp(line, "oauthtest ", 10)) { char e[80]; printf("oauthtest %s\n", pbhttp_oauth_submit(line + 10, e, sizeof e) ? "sent" : e); }
    else if (!strcmp(line, "mem")) print_mem();
    else if (!strcmp(line, "near")) { app_near_t n[8]; int c = app_nearby(n, 8); for (int i = 0; i < c; i++) printf("NEAR %s '%s' rssi=%d age=%us\n", n[i].addr, n[i].name, n[i].rssi, (unsigned)n[i].age_s); printf("NEAR_DONE %d disc_events=%lu\n", c, (unsigned long)disc_count); }
    else if (!strncmp(line, "target ", 7)) { const char *why = app_set_target(line + 7); printf("target %s\n", why ? why : "ok"); }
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
static link_t *link_by_serial(uint32_t serial)
{
    for (link_t *l = links; serial && l < links + LINKS; l++) if (l->used && l->serial == serial) return l;
    return NULL;
}
const char *app_notify(const notify_t *n)
{
    link_t *l = link_by_serial(n->watch);
    if (!l || !l->init_done) return "this watch is not connected";
    if (!notify_enabled_on(l - links)) return "this watch takes no notifications";
    notify_t *copy = malloc(sizeof *copy);
    if (!copy) return "out of memory";
    *copy = *n;
    ev_t e; e.kind = EV_TELL; e.link = NO_LINK; e.len = sizeof copy; memcpy(e.d, &copy, sizeof copy);
    if (xQueueSend(evq, &e, pdMS_TO_TICKS(1000)) != pdTRUE) { free(copy); return "busy"; }
    return NULL;
}
void app_notify_remove(uint32_t watch, uint32_t id) { uint32_t x[2] = { watch, id }; post(EV_UNTELL, x, sizeof x); }
static void addr_str(char out[18], const uint8_t *v) { snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", v[5], v[4], v[3], v[2], v[1], v[0]); }
int app_links(app_link_t *out, int max)
{
    int n = 0;
    for (int i = 0; i < nknown && n < max; i++) {
        app_link_t *o = &out[n++]; memset(o, 0, sizeof *o); addr_str(o->addr, known[i].val); memcpy(o->raw, known[i].val, 6);
        o->buttons = "unknown";
        for (link_t *l = links; l < links + LINKS; l++) {
            if (!l->used || memcmp(l->addr, known[i].val, 6)) continue;
            o->serial = l->serial; o->connected = l->conn != BLE_HS_CONN_HANDLE_NONE; o->ready = l->init_done; o->need_pin = l->need_pin;
            o->syncing = syncing == l; o->notifications = l->init_done && notify_enabled_on(l - links); o->can_alert = l->can_ring; o->buttons = notify_style_on(l - links);
        }
    }
    return n;
}
void app_get_status(app_status_t *s)
{
    memset(s, 0, sizeof *s);
    app_link_t l[LINKS + 1]; s->watches = app_links(l, LINKS + 1);
    for (int i = 0; i < s->watches; i++) { s->connected += l[i].connected; s->ready += l[i].ready; s->need_pin |= l[i].need_pin; }
    s->cfg_legacy = cfg_legacy; s->sync_running = sync_running;
    s->stat_ok = stat_ok; s->stat_fail = stat_fail; s->stat_skip = stat_skip;
    if (cur.active) { strlcpy(s->cur_file, cur.name, sizeof s->cur_file); s->cur_off = cur.off; s->cur_size = cur.size; }
    s->last_sync_unix = last_sync_unix;
    s->cfg_archive = cfg_archive; s->cfg_all_types = cfg_all_types; s->cfg_auto_dump = cfg_auto_dump; s->cfg_auto_update = cfg_auto_update; s->cfg_health = cfg_health; s->cfg_net_debug = cfg_net_debug;
    s->time_set = time_set; s->unix_now = time_set ? unix_now() : 0; s->tz_offset = tz_offset;
}
void app_command(const char *cmd) { post(EV_CMD, cmd, strlen(cmd)); }
void app_enter_pin(uint32_t pin)
{
    for (link_t *l = links; l < links + LINKS; l++) {
        if (!l->used || !l->need_pin) continue;
        struct ble_sm_io io = { .action = BLE_SM_IOACT_INPUT, .passkey = pin };
        printf("inject pin rc=%d\n", ble_sm_inject_io(l->conn, &io));
    }
}
void app_disconnect(const char *addr)
{
    ble_addr_t a; bool one = addr[0];
    if (one && !parse_addr(addr, &a)) return;
    for (link_t *l = links; l < links + LINKS; l++) if (l->used && l->conn != BLE_HS_CONN_HANDLE_NONE && (!one || !memcmp(l->addr, a.val, 6))) ble_gap_terminate(l->conn, BLE_ERR_REM_USER_CONN_TERM);
}
static void clear_target(void) { have_target = false; target_str[0] = 0; cfg_save_str("target", ""); }
bool app_forget(const char *addr)
{
    ble_addr_t a, p[LINKS]; int n = 0; bool ok = false;
    if (!parse_addr(addr, &a)) return false;
    app_disconnect(addr);
    if (have_target && !memcmp(target.val, a.val, 6)) { clear_target(); ok = true; }
    if (ble_store_util_bonded_peers(p, &n, LINKS) == 0) for (int i = 0; i < n; i++) if (!memcmp(p[i].val, a.val, 6)) { ble_store_util_delete_peer(&p[i]); ok = true; }
    watches_forget(a.val); known_refresh();
    return ok;
}
void app_unbond(void) { app_disconnect(""); ble_store_clear(); clear_target(); known_refresh(); printf("bonds cleared\n"); }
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
const char *app_set_target(const char *addr)
{
    ble_addr_t a;
    if (!addr[0]) { clear_target(); known_refresh(); return NULL; }
    if (!parse_addr(addr, &a)) return "invalid address";
    known_refresh();
    if (is_known(a.val)) { last_rescan_ms = 0; return NULL; }
    if (nknown - (have_target && nknown > LINKS) >= LINKS) return "three watches are paired already: forget one first";
    target = a; have_target = true;
    strlcpy(target_str, addr, sizeof target_str);
    cfg_save_str("target", target_str);
    known_refresh(); last_rescan_ms = 0;
    printf("target=%s\n", target_str);
    return NULL;
}
int app_nearby(app_near_t *out, int max)
{
    int n = 0;
    if (now_ms() >= near_until) last_rescan_ms = 0;      /* search with all there is, for as long as somebody looks */
    near_until = now_ms() + 15000;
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
    for (int i = 0; i < LINKS; i++) { links[i].conn = BLE_HS_CONN_HANDLE_NONE; links[i].gfdi_handle = -1; }
    nimble_port_freertos_init(host_task);
    wifi_mgr_start();
    ota_start();
    webui_start();
    guard_start();
    /* stack sizes: after a day with two watches, "mem" showed at most 3000 and 750 bytes in use */
    xTaskCreate(gfdi_task, "gfdi", 6144, NULL, 5, NULL);
    xTaskCreate(cmd_task, "cmd", 3072, NULL, 5, NULL);
}
