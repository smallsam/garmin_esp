/* Stands in for the parts of ESP-IDF that main/webhook.c and main/watches.c use; implemented in tools/test_webhook.c. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NVS_NOT_FOUND 0x1102

typedef int nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };
esp_err_t nvs_open(const char *ns, int mode, nvs_handle_t *h);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *k, void *d, size_t *n);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *k, const void *d, size_t n);
esp_err_t nvs_erase_key(nvs_handle_t h, const char *k);
static inline esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
#define nvs_close(h) ((void)(h))

typedef int *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
int xSemaphoreTake(SemaphoreHandle_t s, int wait);      /* aborts when it is taken already */
void xSemaphoreGive(SemaphoreHandle_t s);
#define portMAX_DELAY -1
#define pdPASS 1
#define pdTRUE 1
#define xTaskCreate(fn, name, stack, arg, prio, out) ((fn)(arg), pdPASS)
#define vTaskDelete(t) ((void)0)

int64_t esp_timer_get_time(void);
uint32_t esp_random(void);

typedef struct { int unused; } wifi_ap_record_t;
typedef struct client *esp_http_client_handle_t;
enum { HTTP_METHOD_POST = 1, HTTP_EVENT_ON_HEADER = 1 };
typedef struct { int event_id; char *header_key, *header_value; void *user_data; } esp_http_client_event_t;
typedef struct { const char *url; int method, timeout_ms, buffer_size_tx; void *crt_bundle_attach; bool disable_auto_redirect; esp_err_t (*event_handler)(esp_http_client_event_t *); void *user_data; } esp_http_client_config_t;
#define esp_crt_bundle_attach NULL
esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *c);
esp_err_t esp_http_client_set_header(esp_http_client_handle_t c, const char *k, const char *v);
esp_err_t esp_http_client_open(esp_http_client_handle_t c, int len);
int esp_http_client_write(esp_http_client_handle_t c, const char *d, int n);
int64_t esp_http_client_fetch_headers(esp_http_client_handle_t c);
int esp_http_client_get_status_code(esp_http_client_handle_t c);
esp_err_t esp_http_client_cleanup(esp_http_client_handle_t c);
