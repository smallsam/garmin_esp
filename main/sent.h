/* Which files a webhook has received. They may be deleted here to make room, and are not fetched from the watch again.
 * Kept in a file next to them, newest last; the oldest entries go when there are many. */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#define SENT_FILE "SENT"                /* capitals: not a name the web UI lists */
void sent_init(void);
void sent_add(uint32_t serial, const char *name, uint32_t size);
bool sent_has(uint32_t serial, const char *name, uint32_t size);
