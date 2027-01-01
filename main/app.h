/* Interface between the BLE/GFDI core (main.c) and the network side (wifi_mgr.c, webui.c). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "notify.h"

typedef struct {
    int watches, connected, ready;      /* how many are paired (or to be), connected, and done with saying hello */
    bool sync_running, need_pin;
    int stat_ok, stat_fail, stat_skip;
    char cur_file[40];
    uint32_t cur_off, cur_size;
    uint32_t last_sync_unix;
    bool cfg_legacy, cfg_archive, cfg_all_types, cfg_auto_dump, cfg_auto_update, cfg_health, cfg_net_debug;
    bool time_set;
    uint32_t unix_now, tz_offset;
} app_status_t;

/* A watch that is paired, or to be */
typedef struct {
    char addr[18]; uint8_t raw[6];
    uint32_t serial;                    /* 0 until it has said, in this connection */
    bool connected, ready, need_pin, syncing;
    bool notifications, can_alert;      /* it takes them; it can be made to ring */
    const char *buttons;                /* which it turned out to know: unknown | named | accept */
} app_link_t;
#define APP_LINKS 4

typedef struct { char addr[18]; char name[24]; int rssi; uint32_t age_s; bool garmin; } app_near_t;

void app_get_status(app_status_t *s);
int  app_links(app_link_t *out, int max);
void app_command(const char *cmd);              /* same text commands as the serial console, run on the GFDI task */
bool app_console(const char *line);               /* any console command, in a task of its own */
void app_enter_pin(uint32_t pin);
void app_disconnect(const char *addr);          /* "" for all; they connect again */
bool app_forget(const char *addr);              /* removes the pairing */
void app_unbond(void);
void app_set_config(const char *key, bool value);   /* archive | alltypes | autodump | autoupdate | legacy | health | netdebug */
const char *app_set_target(const char *addr);   /* pair with "aa:bb:cc:dd:ee:ff" too, or "" to stop trying; NULL, or what is wrong */
int  app_nearby(app_near_t *out, int max);
/* The last answer from a watch: its id, or false if there was none since the start. */
bool app_notify_answer(uint32_t watch, uint32_t *id, char answer[12]);
const char *app_notify(const notify_t *n);   /* NULL, or why the watch it is for cannot show it */
void app_notify_remove(uint32_t watch, uint32_t id);
void app_set_time(uint32_t unix_utc, int32_t tz_offset_s, bool set_tz);
