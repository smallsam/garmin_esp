/* Steps and heart rate: read from the watch's monitoring files, kept as a current state per watch, and written as
 * CloudEvents 1.0 whose data are IEEE 1752.1 (steps) and Open mHealth (heart rate) data points.
 * No ESP-IDF in here, so tools/test_health.c runs it on a computer. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t serial;        /* 0 = free slot */
    uint16_t product;
    int16_t tz_min;         /* the watch's time zone, minutes east of UTC */
    uint32_t last_sync;     /* unix, 0 if not known */
    uint32_t mon_seen;      /* not used any more; kept for the layout in NVS */
    uint32_t steps_at;      /* unix; the steps are from local midnight until here. 0 = none known */
    int32_t day;            /* local day of steps_at, counted from 1970 */
    uint32_t walk, run;     /* steps on that day */
    uint32_t hr_at;         /* unix, 0 = none known */
    uint8_t hr;
    uint32_t live;          /* all steps on that day as the watch itself counted them at steps_at, 0 = not asked */
    uint8_t addr[6];        /* of its Bluetooth, 0 = not known. New fields go at the end: see watches_load */
} watch_t;

typedef struct { int hr, steps; } health_found_t;
/* Takes a monitoring or activity file into w, and counts the measurements a history event would have. Older files than
 * what w already knows leave it alone. False if the file is damaged; w is not changed then. */
bool health_ingest(const char *path, watch_t *w, health_found_t *found);

/* Takes in what the watch says right now: the steps since its midnight (-1 = not known) and the heart rate (0 = not known). */
void health_live(watch_t *w, uint32_t now, int64_t steps, uint8_t hr);
uint32_t health_steps(const watch_t *w);            /* on w->day, walking and running */

typedef struct { void (*put)(void *ctx, const void *d, size_t n); void *ctx; } sink_t;
typedef struct {
    const char *id;                                     /* CloudEvents id */
    uint32_t time;                                      /* unix */
    void (*uuid)(char out[37], const char *name);       /* the same name always gives the same UUID */
} event_t;
void health_put_history(const sink_t *s, const event_t *e, const watch_t *w, const char *path, const char *name);
void health_put_state(const sink_t *s, const event_t *e, const watch_t *w);
void health_put_test(const sink_t *s, const event_t *e, uint32_t serial);
void health_time(char out[32], uint32_t unix_time, int tz_min);     /* RFC 3339 */
