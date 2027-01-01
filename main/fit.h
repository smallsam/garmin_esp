/* Which watch wrote a FIT file (from the file_id message every FIT file starts with), and a small reader for the
 * messages behind it. No ESP-IDF in here, so tools/test_fit.c and tools/test_health.c run it on a computer. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define FIT_HEAD 192    /* bytes from the start of the file that are enough to hold file_id */

typedef struct { uint16_t product; uint32_t serial; } fit_id_t;

bool fit_parse_id(const uint8_t *d, size_t n, fit_id_t *out);
bool fit_read_id(const char *path, fit_id_t *out);
const char *fit_model(uint16_t product);        /* "Forerunner 935", or NULL if it is not one we know */

#define FIT_EPOCH 631065600u    /* FIT and GFDI times count from 1989-12-31 */

/* One data message. ts is its timestamp, also when it came in a compressed header; 0 if it has none. */
typedef struct {
    uint16_t global; uint32_t ts;
    uint8_t n; struct { uint8_t num, size; uint32_t v; } f[32];
} fit_msg_t;
bool fit_get(const fit_msg_t *m, uint8_t num, uint32_t *v);    /* false if missing or marked invalid */
/* Calls fn for the messages this firmware reads: file_id, record, monitoring, monitoring_info. False if the file is damaged. */
bool fit_walk(const char *path, void (*fn)(void *ctx, const fit_msg_t *m), void *ctx);
