/* Wi-Fi manager: STA with saved credentials; falls back to an open provisioning AP with a captive-portal DNS. */
#include <string.h>
#include <stdio.h>
#include "wifi_mgr.h"
#include "app.h"
#include "pbhttp.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mac.h"
#include "esp_sntp.h"
#include "nvs.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "wifi";
static esp_netif_t *sta_netif, *ap_netif;
static wifi_info_t info;
static SemaphoreHandle_t lock;
static char pend_ssid[33], pend_pass[65];
static bool pend_save;               /* credentials being tried are not yet in NVS */
static int fail_count;
static esp_timer_handle_t ap_off_timer, retry_timer;
static bool ap_forced;
static bool dns_running;
static int ignore_disc;
static esp_timer_handle_t roam_soon; static bool moving;     /* a look around a minute after joining, unless that was a move already */
/* Of several access points with the same name, by default the first one found is taken, however far away it is. */
#define STRONGEST { .sta = { .scan_method = WIFI_ALL_CHANNEL_SCAN, .sort_method = WIFI_CONNECT_AP_BY_SIGNAL } }

/* ------------------------------------------------------------ NVS */
static bool nv_load(char *ssid, size_t sl, char *pass, size_t pl)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return false;
    bool ok = nvs_get_str(h, "ssid", ssid, &sl) == ESP_OK;
    if (ok && nvs_get_str(h, "pass", pass, &pl) != ESP_OK) pass[0] = 0;
    nvs_close(h);
    return ok && ssid[0];
}
static void nv_save(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", ssid); nvs_set_str(h, "pass", pass); nvs_commit(h); nvs_close(h);
}
static void nv_erase(void)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_erase_all(h); nvs_commit(h); nvs_close(h);
}

/* ------------------------------------------------------------ captive DNS: answer every A query with the AP address */
static void dns_task(void *arg)
{
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0) { ESP_LOGE(TAG, "dns bind failed"); dns_running = false; vTaskDelete(NULL); }
    struct timeval tv = { .tv_sec = 1 }; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint8_t buf[512];
    while (info.ap_active) {
        struct sockaddr_in from; socklen_t fl = sizeof from;
        int n = recvfrom(s, buf, sizeof buf - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12 || (buf[2] & 0x80)) continue;                    /* too short or not a query */
        int qend = 12; while (qend < n && buf[qend]) qend += buf[qend] + 1;
        qend += 5;                                                   /* null + qtype + qclass */
        if (qend > n) continue;
        uint16_t qtype = (buf[qend - 4] << 8) | buf[qend - 3];
        buf[2] = 0x81; buf[3] = 0x80;                                /* response, recursion available */
        buf[6] = 0; buf[7] = (qtype == 1) ? 1 : 0;                   /* answer count: only for A */
        buf[8] = buf[9] = buf[10] = buf[11] = 0;
        int len = qend;
        if (qtype == 1) {
            static const uint8_t ans[] = { 0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 30, 0, 4, 192, 168, 4, 1 };
            memcpy(buf + len, ans, sizeof ans); len += sizeof ans;
        }
        sendto(s, buf, len, 0, (struct sockaddr *)&from, fl);
    }
    close(s); dns_running = false; vTaskDelete(NULL);
}

/* ------------------------------------------------------------ AP control */
static void ap_start(void)
{
    if (info.ap_active) return;
    uint8_t mac[6]; esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t ap = { 0 };
    snprintf((char *)ap.ap.ssid, sizeof ap.ap.ssid, "GarminESP-%02X%02X", mac[4], mac[5]);
    ap.ap.ssid_len = strlen((char *)ap.ap.ssid);
    ap.ap.channel = 1; ap.ap.max_connection = 4; ap.ap.authmode = WIFI_AUTH_OPEN;
    strlcpy(info.ap_ssid, (char *)ap.ap.ssid, sizeof info.ap_ssid);
    wifi_mode_t m; esp_wifi_get_mode(&m);
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap);
    /* advertise the portal via DHCP option 114 so modern phones pop the sign-in page */
    static char uri[] = "http://192.168.4.1/";
    esp_netif_dhcps_stop(ap_netif);
    esp_netif_dhcps_option(ap_netif, ESP_NETIF_OP_SET, ESP_NETIF_CAPTIVEPORTAL_URI, uri, strlen(uri));
    esp_netif_dhcps_start(ap_netif);
    info.ap_active = true; strcpy(info.ap_ip, "192.168.4.1");
    if (!dns_running) { dns_running = true; xTaskCreate(dns_task, "dns", 3072, NULL, 4, NULL); }
    printf("AP_UP ssid=%s ip=192.168.4.1\n", info.ap_ssid);
    wifi_mgr_scan_start();                       /* have the network list ready before anyone asks */
}
static void ap_stop(void)
{
    if (!info.ap_active) return;
    info.ap_active = false;
    esp_wifi_set_mode(WIFI_MODE_STA);
    printf("AP_DOWN\n");
}
static void ap_off_cb(void *arg) { if (!ap_forced && info.sta == WIFI_ST_CONNECTED) ap_stop(); }
static void retry_cb(void *arg) { if (info.saved && info.sta != WIFI_ST_CONNECTED) { info.sta = WIFI_ST_CONNECTING; esp_wifi_connect(); } }

/* ------------------------------------------------------------ events */
static void sntp_cb(struct timeval *tv) { app_set_time(tv->tv_sec, 0, false); }

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START: if (info.saved) { info.sta = WIFI_ST_CONNECTING; esp_wifi_connect(); } break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *d = data;
            if (ignore_disc > 0) { ignore_disc--; break; }            /* caused by our own esp_wifi_disconnect() */
            if (info.sta == WIFI_ST_IDLE) break;
            info.fail_reason = d->reason; info.ip[0] = 0;
            fail_count++;
            printf("WIFI_DISC reason=%d count=%d\n", d->reason, fail_count);
            if (pend_save) {                                          /* the credentials the user just entered do not work */
                pend_save = false; info.sta = WIFI_ST_FAILED; ap_start();
                char s[33] = "", p[65] = "";
                if (nv_load(s, sizeof s, p, sizeof p)) {              /* go back to the saved network */
                    wifi_config_t c = STRONGEST; strlcpy((char *)c.sta.ssid, s, 32); strlcpy((char *)c.sta.password, p, 64);
                    esp_wifi_set_config(WIFI_IF_STA, &c); esp_timer_start_once(retry_timer, 15 * 1000000LL);
                }
            } else if (fail_count >= 3) {                             /* saved network unreachable: open the portal, keep retrying */
                info.sta = WIFI_ST_FAILED; ap_start(); esp_timer_start_once(retry_timer, 30 * 1000000LL);
            } else { info.sta = WIFI_ST_CONNECTING; esp_wifi_connect(); }
            break;
        }
        case WIFI_EVENT_AP_STACONNECTED: info.ap_clients++; printf("AP_STA_JOIN clients=%d\n", info.ap_clients); break;
        case WIFI_EVENT_AP_STADISCONNECTED: { wifi_event_ap_stadisconnected_t *d = data; if (info.ap_clients > 0) info.ap_clients--; printf("AP_STA_LEAVE reason=%d clients=%d\n", d->reason, info.ap_clients); break; }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(info.ip, sizeof info.ip, IPSTR, IP2STR(&e->ip_info.ip));
        info.sta = WIFI_ST_CONNECTED; fail_count = 0;
        if (pend_save) { nv_save(pend_ssid, pend_pass); info.saved = true; pend_save = false; strlcpy(info.ssid, pend_ssid, sizeof info.ssid); }
        if (!moving) { esp_timer_stop(roam_soon); esp_timer_start_once(roam_soon, 60 * 1000000LL); }
        moving = false;
        printf("WIFI_GOT_IP %s ssid=%s\n", info.ip, info.ssid);
        if (!esp_sntp_enabled()) { esp_sntp_setoperatingmode(SNTP_OPMODE_POLL); esp_sntp_setservername(0, "pool.ntp.org"); sntp_set_time_sync_notification_cb(sntp_cb); esp_sntp_init(); }
        if (info.ap_active && !ap_forced) esp_timer_start_once(ap_off_timer, 45 * 1000000LL);   /* grace so the phone can read the result */
    }
}

/* ------------------------------------------------------------ public API */
#define ROAM_TICK_S   600               /* look again this often when the signal is weak */
static void roam_cb(void *arg);
void wifi_mgr_start(void)
{
    lock = xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();
    ap_netif = esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    esp_timer_create_args_t a1 = { .callback = ap_off_cb, .name = "apoff" }; esp_timer_create(&a1, &ap_off_timer);
    esp_timer_create_args_t a2 = { .callback = retry_cb, .name = "wretry" }; esp_timer_create(&a2, &retry_timer);
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_wifi_set_ps(WIFI_PS_NONE);

    char s[33] = "", p[65] = "";
    info.saved = nv_load(s, sizeof s, p, sizeof p);
    wifi_config_t sc = STRONGEST;
    if (info.saved) { strlcpy((char *)sc.sta.ssid, s, 32); strlcpy((char *)sc.sta.password, p, 64); strlcpy(info.ssid, s, sizeof info.ssid); }
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &sc);
    esp_timer_handle_t rt; esp_timer_create_args_t a3 = { .callback = roam_cb, .name = "roam" }; esp_timer_create(&a3, &rt); esp_timer_create(&a3, &roam_soon);
    esp_timer_start_periodic(rt, ROAM_TICK_S * 1000000LL);
    ESP_ERROR_CHECK(esp_wifi_start());
    if (!info.saved) ap_start();            /* nothing saved: go straight to the provisioning portal */
    printf("WIFI_START saved=%d ssid=%s\n", info.saved, s);
}

void wifi_mgr_info(wifi_info_t *out)
{
    *out = info;
    out->rssi = 0;
    if (info.sta == WIFI_ST_CONNECTED) { wifi_ap_record_t r; if (esp_wifi_sta_get_ap_info(&r) == ESP_OK) out->rssi = r.rssi; }
}

/* ------------------------------------------------------------ scanning (gentle: one channel at a time) */
#define NET_MAX 24
static wifi_net_t cache[NET_MAX]; static int cache_n; static int64_t cache_ms; static volatile bool scanning;

static void merge(wifi_net_t *list, int *n, const wifi_ap_record_t *r)
{
    if (!r->ssid[0]) return;
    for (int i = 0; i < *n; i++) if (!strcmp(list[i].ssid, (const char *)r->ssid)) { if (r->rssi > list[i].rssi) list[i].rssi = r->rssi; return; }
    if (*n >= NET_MAX) return;
    strlcpy(list[*n].ssid, (const char *)r->ssid, sizeof list[*n].ssid); list[*n].rssi = r->rssi; list[*n].secure = r->authmode != WIFI_AUTH_OPEN; (*n)++;
}

/* ---- moving to a better access point: Wi-Fi itself stays with the one it has until that is gone */
#define ROAM_CALM     6                 /* ... and only every so many times when it is good */
#define ROAM_WEAK     -65
#define ROAM_GAIN     8                 /* dB; a difference that does not come and go */
static volatile bool roam;
static void roam_cb(void *arg)
{
    static int calm; wifi_info_t i; wifi_mgr_info(&i);
    if (i.sta != WIFI_ST_CONNECTED || i.ap_active || pend_save) return;
    if (i.rssi > ROAM_WEAK && ++calm < ROAM_CALM) return;
    calm = 0; roam = true; wifi_mgr_scan_start();
}
static void roam_to_best(int here, int best)
{
    wifi_ap_record_t r;
    if (info.sta != WIFI_ST_CONNECTED || pend_save || esp_wifi_sta_get_ap_info(&r) != ESP_OK) return;
    if (r.rssi > here) here = r.rssi;
    printf("WIFI_ROAM here=%d best other=%d\n", here, best);
    if (best < here + ROAM_GAIN || !pbhttp_net_lock(60000)) return;      /* not in the middle of an upload or update */
    if (info.sta == WIFI_ST_CONNECTED && !pend_save) {
        printf("WIFI_ROAM moving\n");
        info.sta = WIFI_ST_CONNECTING; fail_count = 0; moving = true;
        if (esp_wifi_disconnect() == ESP_OK) ignore_disc++;
        esp_wifi_connect();                                             /* takes the strongest */
    }
    pbhttp_net_unlock();
}

static void scan_task(void *arg)
{
    static wifi_net_t tmp[NET_MAX]; int n = 0; bool ok = true;
    int here = -127, best = -127; wifi_ap_record_t cur; bool linked = esp_wifi_sta_get_ap_info(&cur) == ESP_OK;
    for (int ch = 1; ch <= 13 && ok; ch++) {
        wifi_scan_config_t sc = { .channel = ch, .show_hidden = false, .scan_type = WIFI_SCAN_TYPE_ACTIVE, .scan_time.active.min = 40, .scan_time.active.max = 80 };
        if (esp_wifi_scan_start(&sc, true) != ESP_OK) { ok = false; break; }
        wifi_ap_record_t rec[12]; uint16_t cnt = 12;
        if (esp_wifi_scan_get_ap_records(&cnt, rec) == ESP_OK) for (int i = 0; i < cnt; i++) {
            merge(tmp, &n, &rec[i]);
            if (!linked || strcmp((char *)rec[i].ssid, info.ssid)) continue;
            int *to = memcmp(rec[i].bssid, cur.bssid, 6) ? &best : &here;
            if (rec[i].rssi > *to) *to = rec[i].rssi;
        }
        vTaskDelay(pdMS_TO_TICKS(150));            /* back on the AP channel: lets beacons and client traffic through */
    }
    if (ok || n) {
        for (int i = 1; i < n; i++) { wifi_net_t x = tmp[i]; int j = i - 1; while (j >= 0 && tmp[j].rssi < x.rssi) { tmp[j + 1] = tmp[j]; j--; } tmp[j + 1] = x; }
        xSemaphoreTake(lock, portMAX_DELAY); memcpy(cache, tmp, n * sizeof tmp[0]); cache_n = n; cache_ms = esp_timer_get_time() / 1000; xSemaphoreGive(lock);
    }
    printf("WIFI_SCAN_DONE %d networks%s\n", n, ok ? "" : " (interrupted)");
    bool r = roam; roam = false;
    scanning = false;
    if (r && ok && linked) roam_to_best(here, best);
    vTaskDelete(NULL);
}

void wifi_mgr_scan_start(void)
{
    if (scanning) return;
    scanning = true;
    if (xTaskCreate(scan_task, "wscan", 4096, NULL, 3, NULL) != pdPASS) scanning = false;
}

int wifi_mgr_scan_results(wifi_net_t *out, int max, bool *is_scanning, uint32_t *age_s)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    int n = cache_n < max ? cache_n : max;
    memcpy(out, cache, n * sizeof cache[0]);
    *age_s = cache_ms ? (esp_timer_get_time() / 1000 - cache_ms) / 1000 : 0xffffffff;
    xSemaphoreGive(lock);
    *is_scanning = scanning;
    return n;
}

int wifi_mgr_scan(wifi_ap_record_t *out, int max)
{
    wifi_mgr_scan_start();
    while (scanning) vTaskDelay(pdMS_TO_TICKS(200));
    wifi_net_t l[NET_MAX]; bool sc; uint32_t age; int n = wifi_mgr_scan_results(l, NET_MAX, &sc, &age);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) { memset(&out[i], 0, sizeof out[i]); strlcpy((char *)out[i].ssid, l[i].ssid, sizeof out[i].ssid); out[i].rssi = l[i].rssi; out[i].authmode = l[i].secure ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN; }
    return n;
}

void wifi_mgr_connect(const char *ssid, const char *pass)
{
    strlcpy(pend_ssid, ssid, sizeof pend_ssid); strlcpy(pend_pass, pass, sizeof pend_pass);
    pend_save = true; fail_count = 0;
    wifi_config_t c = STRONGEST;
    strlcpy((char *)c.sta.ssid, ssid, 32); strlcpy((char *)c.sta.password, pass, 64);
    c.sta.threshold.authmode = pass[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    strlcpy(info.ssid, ssid, sizeof info.ssid);
    info.sta = WIFI_ST_CONNECTING; info.fail_reason = 0;
    esp_timer_stop(retry_timer);
    if (esp_wifi_disconnect() == ESP_OK) ignore_disc++;      /* ESP_OK means we were associated: a DISCONNECTED event follows */
    esp_wifi_set_config(WIFI_IF_STA, &c);
    esp_wifi_connect();
}

void wifi_mgr_forget(void)
{
    nv_erase(); info.saved = false; info.ssid[0] = 0; info.ip[0] = 0; pend_save = false;
    info.sta = WIFI_ST_IDLE;
    esp_timer_stop(retry_timer);
    esp_wifi_disconnect();
    ap_start();   /* IDLE state makes the resulting DISCONNECTED event harmless */
}

void wifi_mgr_ap(bool on)
{
    ap_forced = on;
    if (on) ap_start(); else if (info.sta == WIFI_ST_CONNECTED) ap_stop();
}

void wifi_mgr_serial(const char *args)
{
    if (!strncmp(args, "ap ", 3)) wifi_mgr_ap(args[3] == '1');
    else if (!strcmp(args, "forget")) wifi_mgr_forget();
    else if (!strncmp(args, "connect ", 8)) {
        char ssid[33] = "", pass[65] = "";
        sscanf(args + 8, "%32s %64s", ssid, pass);
        wifi_mgr_connect(ssid, pass);
    } else if (!strcmp(args, "scan")) {
        static wifi_ap_record_t r[20]; int n = wifi_mgr_scan(r, 20);
        for (int i = 0; i < n; i++) printf("WIFI_AP %s rssi=%d auth=%d\n", r[i].ssid, r[i].rssi, r[i].authmode);
        printf("WIFI_SCAN_DONE %d\n", n);
    } else if (!strcmp(args, "roam")) { roam = true; wifi_mgr_scan_start();
    } else if (!strcmp(args, "info")) {
        wifi_info_t i; wifi_mgr_info(&i);
        printf("WIFI_INFO sta=%d ssid=%s ip=%s ap=%d ap_ssid=%s clients=%d reason=%d\n", i.sta, i.ssid, i.ip, i.ap_active, i.ap_ssid, i.ap_clients, i.fail_reason);
    }
}
