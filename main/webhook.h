/* Webhooks for synced FIT files and for steps and heart rate. Each of the two has one endpoint for all watches, and each
 * watch can have its own instead, or none. Payloads are CloudEvents 1.0, signing and retries follow Standard Webhooks. */
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum { HOOK_FILES, HOOK_HEALTH, HOOK_KINDS } hook_kind_t;
typedef enum { HOOK_GLOBAL, HOOK_OWN, HOOK_OFF } hook_mode_t;       /* of a watch: the one for all watches, its own, none */
typedef struct {
    uint8_t mode;               /* for serial 0 (all watches) HOOK_OWN or HOOK_OFF */
    bool history, state;        /* which events HOOK_HEALTH sends */
    bool gone;                  /* the endpoint answered 410 Gone; nothing is sent until it is saved again */
    char url[256], secret[100]; /* secret: "whsec_…", or empty for unsigned */
} hook_t;
typedef struct { uint32_t uptime_s, serial; char what[40]; int http, ms; } hook_log_t;

void hook_init(void);
void hook_get(hook_kind_t k, uint32_t serial, hook_t *out);          /* as configured; serial 0 for all watches */
const char *hook_set(hook_kind_t k, uint32_t serial, const hook_t *h);     /* NULL, or what is wrong with it */
bool hook_active(hook_kind_t k, uint32_t serial, hook_t *out);       /* the endpoint that applies to a watch */

void hook_file(uint32_t serial, const char *name);       /* queue a stored FIT file */
void hook_history(uint32_t serial, const char *name);    /* queue the measurements in a stored monitoring file */
void hook_state(uint32_t serial);                        /* queue the current state; replaces one that still waits */
bool hook_test(hook_kind_t k, uint32_t serial);
bool hook_waiting(const char *name);                     /* the file is still needed for a delivery */
void hook_tick(void);                                    /* call now and then; starts deliveries that are due */
/* Hours since something was last delivered, if that is too long and something waits or was given up; otherwise 0 */
int  hook_failing(void);
int  hook_queue(uint32_t *dropped);                      /* how many wait; dropped since the start */
int  hook_log(hook_log_t *out, int max);                 /* newest first */
