#pragma once
#include <stdint.h>
#include <stddef.h>
/* Handle a complete Smart protobuf request from the watch. If it is an HTTP service request it is executed
 * asynchronously and answered through gfdi_send_pb_response(); everything else is ignored. */
void pbhttp_handle(uint32_t watch, uint16_t req, const uint8_t *smart, size_t len);
/* Posts {"id":…,"watch":…,"answer":"…"} in a task of its own, and tries again a few times. */
void pbhttp_answer(const char *url, uint32_t watch, uint32_t id, const char *answer);
void pbhttp_load(void);
/* One outgoing request at a time: there is no memory for two TLS sessions. */
#include <stdbool.h>
/* For a TLS session: waits for its turn, and until there is enough memory. False if that takes longer than timeout_ms. */
bool pbhttp_net_lock(uint32_t timeout_ms);
void pbhttp_net_unlock(void);
void pbhttp_selftest(const char *url, bool post);
/* implemented in main.c; takes ownership of buf (malloc'ed) */
void gfdi_send_pb_response(uint32_t watch, uint16_t req, uint8_t *buf, size_t len);

typedef struct { uint32_t uptime_s; char url[100]; int status, http, ms; uint32_t bytes; } pbh_log_t;
int  pbhttp_get_log(pbh_log_t *out, int max);               /* newest first */

/* Connect IQ OAuth (makeOAuthRequest): the app asks the "phone" to run a browser login and hand back result keys. */
typedef struct { bool pending; char app[48]; char url[900]; char keys[80]; uint32_t age_s; } pbh_oauth_t;
bool pbhttp_oauth_get(pbh_oauth_t *out);
/* pasted: the address the browser ended up on (https://.../callback?code=XYZ) or just the value of the first key */
bool pbhttp_oauth_submit(const char *pasted, char *err, size_t errlen);
