/* Firmware updates from the project's GitHub releases.
 *
 * https://github.com/<repo>/releases/latest redirects to the newest non-prerelease tag, which is all a check needs.
 * version.c decides from the tag whether that release may be installed unattended. The image goes into the spare app
 * slot; a new image has to get back on Wi-Fi before it is confirmed, otherwise the bootloader returns to the old one. */
#include <string.h>
#include <stdio.h>
#include "ota.h"
#include "app.h"
#include "pbhttp.h"
#include "wifi_mgr.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#ifndef OTA_RELEASES_URL
#define OTA_RELEASES_URL "https://github.com/smallsam/garmin_esp/releases"
#endif
#ifndef OTA_FIRST_CHECK_S
#define OTA_FIRST_CHECK_S  120
#endif
#define OTA_CHECK_EVERY_S  (24 * 3600)
#define OTA_RETRY_S        3600
#define OTA_TICK_S         5
#define OTA_STALL_S        90       /* without a byte: give up, as others wait for the network lock */
#ifndef OTA_CONFIRM_S
#define OTA_CONFIRM_S      30       /* a new image must stay on Wi-Fi this long to be kept */
#endif
#ifndef OTA_GIVE_UP_S
#define OTA_GIVE_UP_S      600      /* ... and must manage it within this time */
#endif

static SemaphoreHandle_t lock;       /* guards st, checked_s and next_check_s */
static ota_info_t st;
static int64_t checked_s = -1, next_check_s = OTA_FIRST_CHECK_S;
static bool unconfirmed;

static int64_t up_s(void) { return esp_timer_get_time() / 1000000; }
static bool online(void) { wifi_info_t w; wifi_mgr_info(&w); return w.sta == WIFI_ST_CONNECTED; }

const char *ota_running_version(void) { return esp_app_get_description()->version; }

static void set_state(ota_state_t s) { xSemaphoreTake(lock, portMAX_DELAY); st.state = s; xSemaphoreGive(lock); }
static bool fail(const char *msg)
{
    xSemaphoreTake(lock, portMAX_DELAY); strlcpy(st.error, msg, sizeof st.error); xSemaphoreGive(lock);
    printf("OTA_FAIL %s\n", msg);
    return false;
}

static bool was_rolled_back(const char *tag)
{
    const esp_partition_t *p = esp_ota_get_last_invalid_partition();
    esp_app_desc_t d;
    return p && esp_ota_get_partition_description(p, &d) == ESP_OK && !strcmp(d.version, tag);
}

/* ------------------------------------------------------------ check */
static esp_err_t location_ev(esp_http_client_event_t *e)
{
    static const char want[] = OTA_RELEASES_URL "/tag/";
    if (e->event_id == HTTP_EVENT_ON_HEADER && !strcasecmp(e->header_key, "Location") && !strncmp(e->header_value, want, sizeof want - 1))
        strlcpy(e->user_data, e->header_value + sizeof want - 1, sizeof st.latest);
    return ESP_OK;
}

static bool check(void)
{
    char tag[sizeof st.latest] = "";
    esp_http_client_config_t c = { .url = OTA_RELEASES_URL "/latest", .method = HTTP_METHOD_HEAD, .event_handler = location_ev, .user_data = tag,
                                   .disable_auto_redirect = true, .timeout_ms = 15000, .buffer_size = 1536, .crt_bundle_attach = esp_crt_bundle_attach };
    esp_http_client_handle_t cl = esp_http_client_init(&c);
    if (!cl) return fail("Out of memory");
    esp_err_t e = esp_http_client_perform(cl);
    int code = esp_http_client_get_status_code(cl);
    esp_http_client_cleanup(cl);
    if (e != ESP_OK) return fail("Could not reach GitHub");
    if (code != 302) { char m[48]; snprintf(m, sizeof m, "GitHub answered with HTTP %d", code); return fail(m); }

    upd_kind_t k = tag[0] ? version_classify(ota_running_version(), tag) : UPD_NONE;     /* no tag: nothing released yet */
    bool bad = tag[0] && was_rolled_back(tag);
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(st.latest, tag, sizeof st.latest); st.kind = k; st.rolled_back = bad; checked_s = up_s();
    xSemaphoreGive(lock);
    printf("OTA_CHECK running=%s latest=%s kind=%d rolled_back=%d\n", ota_running_version(), tag[0] ? tag : "none", k, bad);
    return true;
}

/* ------------------------------------------------------------ install */
static bool install(const char *tag)
{
    if (!esp_ota_get_next_update_partition(NULL)) return fail("No OTA partition. Flash the full image over USB once.");
    char url[160]; snprintf(url, sizeof url, OTA_RELEASES_URL "/download/%s/garmin_esp.bin", tag);
    /* GitHub redirects downloads to a signed URL of about 1 KB, which has to fit the transmit buffer */
    esp_http_client_config_t hc = { .url = url, .timeout_ms = 20000, .buffer_size = 2048, .buffer_size_tx = 3072,
                                    .keep_alive_enable = true, .crt_bundle_attach = esp_crt_bundle_attach };
    esp_https_ota_config_t oc = { .http_config = &hc };
    esp_https_ota_handle_t h = NULL;
    printf("OTA_START %s\n", url);
    if (esp_https_ota_begin(&oc, &h) != ESP_OK) return fail("Could not download the firmware. The release may still be building.");

    esp_app_desc_t d;
    if (esp_https_ota_get_img_desc(h, &d) != ESP_OK || strcmp(d.project_name, esp_app_get_description()->project_name) || strcmp(d.version, tag)) {
        esp_https_ota_abort(h);
        return fail("The published file does not match the release");
    }
    int size = esp_https_ota_get_image_size(h);
    esp_err_t e;
    int got = 0; int64_t moved_s = up_s();
    while ((e = esp_https_ota_perform(h)) == ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
        int n = esp_https_ota_get_image_len_read(h);
        if (n != got) { got = n; moved_s = up_s(); }
        else if (up_s() - moved_s > OTA_STALL_S) { esp_https_ota_abort(h); return fail("The download came to a standstill"); }    /* a dead connection reads as "in progress" for ever */
        int pc = size > 0 ? (int)(100LL * esp_https_ota_get_image_len_read(h) / size) : 0;
        xSemaphoreTake(lock, portMAX_DELAY); st.percent = pc; xSemaphoreGive(lock);
        vTaskDelay(1);
    }
    if (e != ESP_OK || !esp_https_ota_is_complete_data_received(h)) { esp_https_ota_abort(h); return fail("The download was interrupted"); }
    if (esp_https_ota_finish(h) != ESP_OK) return fail("The downloaded firmware failed verification");
    printf("OTA_DONE %s\n", tag);
    return true;
}

static void restart(void)
{
    set_state(OTA_RESTARTING);
    app_status_t a;
    for (int i = 0; i < 300; i++) { app_get_status(&a); if (!a.sync_running) break; vTaskDelay(pdMS_TO_TICKS(1000)); }
    app_disconnect("");                              /* drops a half-written activity file, if any */
    vTaskDelay(pdMS_TO_TICKS(3000));               /* also lets the web UI see the state */
    esp_restart();
}

/* ------------------------------------------------------------ scheduling */
typedef enum { JOB_CHECK, JOB_INSTALL, JOB_AUTO, JOB_TAG } job_t;
static char want_tag[32];            /* for JOB_TAG; written while no task runs */

static void ota_task(void *arg)
{
    job_t job = (job_t)(intptr_t)arg;
    bool ok = pbhttp_net_lock(35000), done = false;     /* one TLS session at a time: there is not enough heap for two */
    if (!ok) fail("Busy, or too little free memory. It is tried again later.");
    else if (job == JOB_TAG) {
        set_state(OTA_DOWNLOADING);
        ok = done = install(want_tag);
        pbhttp_net_unlock();
    } else {
        ok = check();
        /* only this task writes st.latest and st.kind, so they can be read without the lock */
        if (ok && st.kind != UPD_NONE && (job == JOB_INSTALL || (job == JOB_AUTO && st.kind == UPD_AUTO && !st.rolled_back))) {
            set_state(OTA_DOWNLOADING);
            ok = done = install(st.latest);
        }
        pbhttp_net_unlock();
    }
    if (done) restart();
    xSemaphoreTake(lock, portMAX_DELAY);
    st.state = OTA_IDLE; next_check_s = up_s() + (ok ? OTA_CHECK_EVERY_S : OTA_RETRY_S);
    xSemaphoreGive(lock);
    vTaskDelete(NULL);
}

static bool launch(job_t job, const char *tag)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    bool ok = st.state == OTA_IDLE;
    if (ok && tag) strlcpy(want_tag, tag, sizeof want_tag);
    if (ok) { st.state = OTA_CHECKING; st.percent = 0; st.error[0] = 0; }
    xSemaphoreGive(lock);
    if (ok && xTaskCreate(ota_task, "ota", 8192, (void *)(intptr_t)job, 3, NULL) != pdPASS) {
        fail("Out of memory");
        xSemaphoreTake(lock, portMAX_DELAY); st.state = OTA_IDLE; next_check_s = up_s() + OTA_RETRY_S; xSemaphoreGive(lock);
    }
    return ok;
}
bool ota_request(bool inst) { return launch(inst ? JOB_INSTALL : JOB_CHECK, NULL); }
bool ota_install_tag(const char *tag)
{
    size_t n = strlen(tag);
    if (tag[0] != 'v' || n >= sizeof want_tag || strspn(tag, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ.-") != n) return false;
    return launch(JOB_TAG, tag);
}

static void confirm_image(bool on)
{
    static int up;
    up = on ? up + OTA_TICK_S : 0;
    if (up >= OTA_CONFIRM_S) {
        esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
        printf("OTA_CONFIRMED %s %s\n", ota_running_version(), esp_err_to_name(e));
        unconfirmed = false;
    } else if (up_s() >= OTA_GIVE_UP_S && !up) {
        printf("OTA_ROLLBACK %s never got online\n", ota_running_version());
        esp_ota_mark_app_invalid_rollback_and_reboot();
        unconfirmed = false;                       /* only reached if there is nothing to go back to */
    }
}

static void tick(void *arg)
{
    bool on = online();
    if (unconfirmed) { confirm_image(on); return; }
    app_status_t a; app_get_status(&a);
    xSemaphoreTake(lock, portMAX_DELAY); bool due = up_s() >= next_check_s; xSemaphoreGive(lock);
    if (due && on && a.cfg_auto_update && !a.sync_running) launch(JOB_AUTO, NULL);
}

void ota_info(ota_info_t *out)
{
    xSemaphoreTake(lock, portMAX_DELAY);
    *out = st; out->checked_age_s = checked_s < 0 ? -1 : (int32_t)(up_s() - checked_s);
    xSemaphoreGive(lock);
}

void ota_start(void)
{
    lock = xSemaphoreCreateMutex();
    esp_ota_img_states_t s;
    unconfirmed = esp_ota_get_state_partition(esp_ota_get_running_partition(), &s) == ESP_OK && s == ESP_OTA_IMG_PENDING_VERIFY;
    printf("OTA_START_UP version=%s slot=%s%s\n", ota_running_version(), esp_ota_get_running_partition()->label, unconfirmed ? " (unconfirmed)" : "");
    esp_timer_handle_t t; esp_timer_create_args_t ta = { .callback = tick, .name = "ota" };
    ESP_ERROR_CHECK(esp_timer_create(&ta, &t));
    ESP_ERROR_CHECK(esp_timer_start_periodic(t, OTA_TICK_S * 1000000LL));
}
