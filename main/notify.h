/* Notifications with buttons, sent to the watch the way a phone does it (GFDI 5033-5036).
 *
 * There are two styles of buttons, and no capability flag says which one a watch knows:
 *   named     the watch asks for the list of actions (attribute 127) and shows their labels
 *   accept    only accept and decline, as for a call (attributes 6 and 7 are the labels)
 * So the watch shows it itself. A message goes out with named buttons. If the watch fetches its words without asking
 * for the list, it is offered once more with accept and decline as well, and that is remembered until the link breaks.
 * The Forerunner 935 and 55 take the same path; nothing here depends on the model.
 *
 * No ESP-IDF in here, so tools/test_notify.c runs it on a computer. All calls come from the GFDI task.
 * Protocol details derived from Gadgetbridge (AGPL-3.0). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef struct {
    uint32_t watch;         /* serial number; no other watch gets to see it */
    uint32_t id;
    char title[64], body[200];
    char yes[16], no[16];   /* labels of the buttons; empty for none */
    char reply[200];        /* where the answer goes */
    char when[16];          /* 20261231T094500, local time */
    bool alert;             /* ring the watch as well; main.c does that */
} notify_t;

typedef void (*notify_send_fn)(const uint8_t *frame, size_t n);
typedef void (*notify_answer_fn)(const notify_t *n, const char *answer);   /* yes | no | dismissed */

void notify_init(notify_send_fn send, notify_answer_fn answer);
/* Several watches can be connected, each on a link of its own. All functions below are about the link selected last. */
#define NOTIFY_LINKS 3
void notify_select(int link);
void notify_set_watch(uint32_t serial);      /* who is on it, before it subscribes */
void notify_link_down(void);                 /* the watch is gone; what is open is sent again when it is back */
bool notify_enabled(void);                   /* the watch asked for notifications */
bool notify_enabled_on(int link);            /* these two without selecting, for other tasks */
const char *notify_style_on(int link);
void notify_set_legacy(bool on);             /* accept/decline from the start, without waiting for the watch to show it */
void notify_set_max_packet(uint16_t n);      /* as the watch says in its device information; 0 if unknown */
const char *notify_style(void);              /* unknown | named | accept, for the status page */
void notify_add(const notify_t *n);          /* the same id for the same watch replaces what is there */
void notify_remove(uint32_t watch, uint32_t id);
/* Incoming messages; p is the payload after the message type */
void notify_on_subscription(const uint8_t *p, size_t n);
void notify_on_control(const uint8_t *p, size_t n);
void notify_on_data_status(const uint8_t *q, size_t n);   /* the status part of the RESPONSE to 5035 */
