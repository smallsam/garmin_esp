#include <string.h>
#include "watches.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static watch_t all[WATCHES_MAX];
static SemaphoreHandle_t mx;
#define LOCK() xSemaphoreTake(mx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(mx)

void watches_load(void)
{
    mx = xSemaphoreCreateMutex();
    nvs_handle_t h; size_t n = sizeof all;
    if (nvs_open("watches", NVS_READONLY, &h) != ESP_OK) return;
    static uint8_t b[sizeof all];
    if (nvs_get_blob(h, "v1", b, &n) == ESP_OK && n % WATCHES_MAX == 0)      /* entries of older firmware are shorter */
        for (int i = 0; i < WATCHES_MAX; i++) memcpy(&all[i], b + i * (n / WATCHES_MAX), n / WATCHES_MAX);
    nvs_close(h);
    for (int i = 0; i < WATCHES_MAX; i++) if (all[i].hr == 0xff) all[i].hr = all[i].hr_at = 0;      /* "none", kept by v0.6.2 */
}
int watches_list(watch_t *out)
{
    int n = 0;
    LOCK();
    for (int i = 0; i < WATCHES_MAX; i++) if (all[i].serial) out[n++] = all[i];
    UNLOCK();
    return n;
}
bool watches_get(uint32_t serial, watch_t *out)
{
    bool ok = false;
    LOCK();
    for (int i = 0; i < WATCHES_MAX && serial; i++) if (all[i].serial == serial) { *out = all[i]; ok = true; }
    UNLOCK();
    return ok;
}
static void store(void)
{
    nvs_handle_t h;
    if (nvs_open("watches", NVS_READWRITE, &h) == ESP_OK) { nvs_set_blob(h, "v1", all, sizeof all); nvs_commit(h); nvs_close(h); }
}
void watches_forget(const uint8_t addr[6])
{
    LOCK();
    for (int i = 0; i < WATCHES_MAX; i++) if (all[i].serial && !memcmp(all[i].addr, addr, 6)) { memset(&all[i], 0, sizeof all[i]); store(); }
    UNLOCK();
}
void watches_put(const watch_t *w)
{
    if (!w->serial) return;
    LOCK();
    int slot = -1;
    for (int i = 0; i < WATCHES_MAX; i++) if (all[i].serial == w->serial) slot = i;
    for (int i = 0; i < WATCHES_MAX && slot < 0; i++) if (!all[i].serial) slot = i;
    if (slot < 0) { slot = 0; for (int i = 1; i < WATCHES_MAX; i++) if (all[i].last_sync < all[slot].last_sync) slot = i; }
    bool changed = memcmp(&all[slot], w, sizeof *w);
    all[slot] = *w;
    if (changed) store();
    UNLOCK();
}
