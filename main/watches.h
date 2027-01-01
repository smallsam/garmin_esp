/* What is known of each watch that was ever synced, kept in NVS. */
#pragma once
#include "health.h"

#define WATCHES_MAX 4
void watches_load(void);
int  watches_list(watch_t *out);                    /* up to WATCHES_MAX; returns how many */
bool watches_get(uint32_t serial, watch_t *out);
void watches_forget(const uint8_t addr[6]);
void watches_put(const watch_t *w);                 /* adds or replaces; the one that was synced longest ago makes room */
