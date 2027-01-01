#include "notify.h"
#include "gfdi.h"
#include <stdio.h>
#include <string.h>

#define KEEP 8
#define CHUNK 300
enum { OP_ADD = 0, OP_MODIFY, OP_REMOVE };
enum { CMD_ATTRIBUTES = 0, CMD_APP = 1, CMD_LEGACY_ACTION = 2, CMD_ACTION = 128 };
enum { AT_APP = 0, AT_TITLE, AT_SUBTITLE, AT_MESSAGE, AT_MESSAGE_SIZE, AT_DATE, AT_POSITIVE, AT_NEGATIVE, AT_ACTIONS = 127, AT_ATTACHMENTS = 128 };
enum { ACT_CUSTOM_1 = 1, ACT_CUSTOM_2 = 2, ACT_DISMISS = 98 };
#define APP_ID "garmin_esp"
#define APP_NAME "Reminder"
#define HEADER 12        /* of a data message: size, type, total, crc, offset, and the crc at the end */

static notify_t list[KEEP];
static int count;
static uint32_t who;                 /* the watch that is connected, 0 = none or not known yet */
static bool enabled, legacy;         /* legacy: set by hand */
static enum { UNKNOWN, NAMED, ACCEPT } style;   /* what this watch turned out to know */
static size_t chunk = CHUNK;
static notify_send_fn send_frame;
static notify_answer_fn on_answer;
static uint32_t again; static bool have_again;   /* to offer once more, when the words have arrived */
static struct { uint8_t d[900]; size_t len, off; uint16_t crc; bool active; } up;

void notify_init(notify_send_fn send, notify_answer_fn answer) { send_frame = send; on_answer = answer; count = 0; notify_link_down(); }
void notify_set_watch(uint32_t serial) { who = serial; }
void notify_link_down(void) { who = 0; enabled = false; up.active = have_again = false; style = UNKNOWN; chunk = CHUNK; }
bool notify_enabled(void) { return enabled; }
void notify_set_legacy(bool on) { legacy = on; }
void notify_set_max_packet(uint16_t n)
{
    size_t room = n > HEADER ? n - HEADER : 0;
    chunk = room >= 32 && room < CHUNK ? room : CHUNK;
}
static bool accept_style(void) { return legacy || style == ACCEPT; }
const char *notify_style(void) { return accept_style() ? "accept" : style == NAMED ? "named" : "unknown"; }

static notify_t *find_for(uint32_t watch, uint32_t id)
{
    for (int i = 0; i < count; i++) if (list[i].watch == watch && list[i].id == id) return &list[i];
    return NULL;
}
static notify_t *find(uint32_t id) { return who ? find_for(who, id) : NULL; }      /* as the connected watch means it */
static void drop(notify_t *n) { memmove(n, n + 1, (&list[count] - (n + 1)) * sizeof *n); count--; }

static void send_update(uint8_t op, uint32_t id, const notify_t *n)
{
    if (!enabled) return;
    int mine = 0; for (int i = 0; i < count; i++) mine += list[i].watch == who;
    bool buttons = n && (n->yes[0] || n->no[0]);
    uint8_t flags = 0x02 | 0x10;                        /* foreground, can be dismissed */
    if (buttons && accept_style() && n->yes[0]) flags |= 0x08;  /* can be accepted */
    uint8_t b[32]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_NOTIFICATION_UPDATE);
    gfdi_put8(&m, op); gfdi_put8(&m, flags); gfdi_put8(&m, 0 /* other */); gfdi_put8(&m, mine);
    gfdi_put32(&m, id); gfdi_put8(&m, !buttons ? 0 : accept_style() ? 0x03 : 0x02);   /* 1: accept/decline, 2: named */
    send_frame(b, gfdi_msg_finish(&m));
}

void notify_add(const notify_t *n)
{
    if (!n->watch) return;
    notify_t *old = find_for(n->watch, n->id);
    if (old) { *old = *n; if (n->watch == who) send_update(OP_MODIFY, n->id, old); return; }
    if (count == KEEP) { uint32_t w = list[0].watch, oldest = list[0].id; drop(&list[0]); if (w == who) send_update(OP_REMOVE, oldest, NULL); }
    list[count++] = *n;
    if (n->watch == who) send_update(OP_ADD, n->id, &list[count - 1]);
}
void notify_remove(uint32_t watch, uint32_t id)
{
    notify_t *n = find_for(watch, id);
    if (!n) return;
    drop(n);
    if (watch == who) send_update(OP_REMOVE, id, NULL);
}

void notify_on_subscription(const uint8_t *p, size_t n)
{
    bool on = n > 0 && p[0] == 1, was = enabled;
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_NOTIFICATION_SUBSCRIPTION); gfdi_put8(&m, ST_ACK); gfdi_put8(&m, 0 /* enabled */);
    gfdi_put8(&m, on); gfdi_put8(&m, n > 1 ? p[1] : 0);
    send_frame(b, gfdi_msg_finish(&m));
    enabled = on;
    if (on && !was) for (int i = 0; i < count; i++) if (list[i].watch == who) send_update(OP_ADD, list[i].id, &list[i]);
}

/* ---- What the watch asks about a notification ---- */
static void put(const void *d, size_t n) { if (up.len + n <= sizeof up.d) { memcpy(up.d + up.len, d, n); up.len += n; } }
static void put_text(uint8_t code, const char *s, size_t max)
{
    size_t n = strlen(s);
    if (max && n > max) { n = max; while (n && ((uint8_t)s[n] & 0xC0) == 0x80) n--; }   /* never half a letter */
    uint8_t h[3] = { code, n & 0xff, n >> 8 };
    if (up.len + 3 + n > sizeof up.d) return;
    put(h, 3); put(s, n);
}
static size_t button(uint8_t *out, uint8_t code, const char *label)
{
    size_t n = strlen(label);
    out[0] = code; out[1] = 0; out[2] = n; memcpy(out + 3, label, n);
    return n + 3;
}
static void put_attribute(const notify_t *n, uint8_t code, size_t max)
{
    char num[12];
    switch (code) {
    case AT_APP: put_text(code, APP_ID, max); break;
    case AT_TITLE: put_text(code, n->title, max); break;
    case AT_MESSAGE: put_text(code, n->body, max); break;
    case AT_MESSAGE_SIZE: snprintf(num, sizeof num, "%u", (unsigned)strlen(n->body)); put_text(code, num, 0); break;
    case AT_DATE: put_text(code, n->when, 0); break;
    case AT_POSITIVE: put_text(code, n->yes, 0); break;
    case AT_NEGATIVE: put_text(code, n->no, 0); break;
    case AT_ATTACHMENTS: put_text(code, "0", 0); break;
    case AT_ACTIONS: {
        uint8_t d[48] = {0}; size_t len = 1;
        if (n->yes[0]) { len += button(d + len, ACT_CUSTOM_1, n->yes); d[0]++; }
        if (n->no[0]) { len += button(d + len, ACT_CUSTOM_2, n->no); d[0]++; }
        if (!d[0]) len = 4;
        uint8_t h[3] = { code, len & 0xff, len >> 8 };
        put(h, 3); put(d, len);
        break;
    }
    default: put_text(code, "", 0); break;
    }
}

static void next_chunk(void)
{
    size_t n = up.len - up.off < chunk ? up.len - up.off : chunk;
    static uint8_t b[CHUNK + 16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_NOTIFICATION_DATA);
    up.crc = gfdi_crc(up.crc, up.d + up.off, n);
    gfdi_put16(&m, up.len); gfdi_put16(&m, up.crc); gfdi_put16(&m, up.off); gfdi_putbytes(&m, up.d + up.off, n);
    up.off += n;
    send_frame(b, gfdi_msg_finish(&m));
}
static void start_upload(void) { up.off = 0; up.crc = 0; up.active = true; next_chunk(); }

void notify_on_data_status(const uint8_t *q, size_t n)
{
    if (!up.active) return;
    if (n < 2 || q[0] != ST_ACK || q[1] != 0 || up.off >= up.len) {
        up.active = false;
        const notify_t *x = have_again ? find(again) : NULL;
        have_again = false;
        if (x && style == ACCEPT) send_update(OP_MODIFY, x->id, x);
        return;
    }
    next_chunk();
}

static void control_ack(bool ok)
{
    uint8_t b[16]; gfdi_msg_t m; gfdi_msg_begin(&m, b, sizeof b, GFDI_RESPONSE);
    gfdi_put16(&m, GFDI_NOTIFICATION_CONTROL); gfdi_put8(&m, ST_ACK); gfdi_put8(&m, ok ? 0 : 1); gfdi_put8(&m, ok ? 0 : 160);
    send_frame(b, gfdi_msg_finish(&m));
}
static void answered(uint32_t id, const char *answer)
{
    notify_t *n = find(id);
    if (!n) return;
    notify_t copy = *n;
    notify_remove(copy.watch, id);
    on_answer(&copy, answer);
}

void notify_on_control(const uint8_t *p, size_t n)
{
    uint8_t cmd = n ? p[0] : 255;
    if (cmd == CMD_ATTRIBUTES && n >= 5) {
        uint32_t id = rd32(p + 1);
        const notify_t *x = find(id);
        control_ack(true);
        if (!x) return;
        up.len = 0; up.active = false;
        put(p, 5);                                       /* the command and the id come back first */
        bool size_asked = false, words_asked = false, list_asked = false;
        for (size_t i = 5; i < n;) {
            uint8_t code = p[i++]; size_t max = 0;
            if (code == AT_TITLE || code == AT_SUBTITLE || code == AT_MESSAGE) { if (i + 2 > n) break; max = rd16(p + i); i += 2; }
            else if (code == AT_ACTIONS) { if (i + 3 > n) break; i += 3; }
            words_asked |= code == AT_TITLE || code == AT_MESSAGE;
            list_asked |= code == AT_ACTIONS;
            if (code == AT_MESSAGE_SIZE) size_asked = true;   /* that one goes last */
            else put_attribute(x, code, max);
        }
        if (size_asked) put_attribute(x, AT_MESSAGE_SIZE, 0);
        start_upload();
        if (list_asked) style = NAMED;                   /* also if it only asks when somebody opens the message */
        else if (words_asked && style == UNKNOWN && (x->yes[0] || x->no[0])) { style = ACCEPT; again = id; have_again = !legacy; }
    } else if (cmd == CMD_APP) {
        size_t end = 1; while (end < n && p[end]) end++;
        control_ack(end < n);
        if (end >= n) return;
        up.len = 0; up.active = false;
        put(p, end + 1);
        for (size_t i = end + 1; i < n; i++) put_text(p[i], p[i] == 0 ? APP_NAME : "", 0);
        start_upload();
    } else if (cmd == CMD_LEGACY_ACTION && n >= 6) {
        control_ack(true);
        const notify_t *x = find(rd32(p + 1));
        answered(rd32(p + 1), p[5] == 0 ? "yes" : x && accept_style() && x->no[0] ? "no" : "dismissed");
    } else if (cmd == CMD_ACTION && n >= 6) {
        control_ack(true);
        const notify_t *x = find(rd32(p + 1));
        if (p[5] == ACT_CUSTOM_1 && x && x->yes[0]) answered(rd32(p + 1), "yes");
        else if (p[5] == ACT_CUSTOM_2) answered(rd32(p + 1), "no");
        else if (p[5] == ACT_DISMISS) answered(rd32(p + 1), "dismissed");
    } else control_ack(false);
}
