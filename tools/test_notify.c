/* Host test for main/notify.c. It plays the watch.
 *   cc -Wall -fsanitize=address,undefined -I main tools/test_notify.c main/notify.c main/gfdi.c -o /tmp/test_notify && /tmp/test_notify */
#include "../main/gfdi.h"
#include "../main/notify.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static struct { int type; uint8_t p[700]; size_t n; } out[200];
static int sent, answers; static char answer[16]; static uint32_t answer_id;

static void on_send(const uint8_t *f, size_t n)
{
    const uint8_t *p; size_t pn; int type = gfdi_parse(f, n, &p, &pn);   /* checks length and CRC */
    assert(type > 0 && sent < 200);
    out[sent].type = type; out[sent].n = pn; memcpy(out[sent++].p, p, pn);
}
static void on_answer(const notify_t *n, const char *a) { answers++; answer_id = n->id; strcpy(answer, a); assert(!strcmp(n->reply, "https://x/y")); }

enum { A = 1000001, B = 4000000002u };
static notify_t make(uint32_t id) { notify_t n = { .watch = A, .id = id, .title = "Feed the chickens", .body = "Have you done this?", .yes = "Done", .no = "Not yet", .reply = "https://x/y", .when = "20261231T094500" }; return n; }
static void subscribe(void) { notify_set_watch(A); notify_on_subscription((uint8_t[]){1, 0}, 2); }
static size_t with_id(uint8_t *b, uint8_t cmd, uint32_t id) { b[0] = cmd; for (int i = 0; i < 4; i++) b[1 + i] = id >> (8 * i); return 5; }
static void act(uint8_t cmd, uint32_t id, uint8_t action) { uint8_t b[8]; size_t n = with_id(b, cmd, id); b[n++] = action; notify_on_control(b, n); }

/* Takes all chunks as the watch would, and returns the whole. */
static size_t collect(uint8_t *all, int first)
{
    size_t got = 0, total = 0; uint16_t crc = 0;
    for (int i = first; i < sent; i++) {
        assert(out[i].type == GFDI_NOTIFICATION_DATA);
        total = rd16(out[i].p); assert(rd16(out[i].p + 4) == got);
        memcpy(all + got, out[i].p + 6, out[i].n - 6);
        crc = gfdi_crc(crc, out[i].p + 6, out[i].n - 6); assert(crc == rd16(out[i].p + 2));
        got += out[i].n - 6;
        if (got < total) notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2);
    }
    assert(got == total);
    return got;
}
static const uint8_t *attribute(const uint8_t *all, size_t n, uint8_t code, size_t *len)
{
    for (size_t i = 5; i + 3 <= n; i += 3 + rd16(all + i + 1)) if (all[i] == code) { *len = rd16(all + i + 1); return all + i + 3; }
    return NULL;
}

static size_t words(uint8_t *b, uint32_t id, bool list)
{
    size_t n = with_id(b, 0, id);
    b[n++] = 1; b[n++] = 64; b[n++] = 0; b[n++] = 3; b[n++] = 200; b[n++] = 0;
    if (list) { b[n++] = 127; b[n++] = 0; b[n++] = 0; b[n++] = 0; } else { b[n++] = 6; b[n++] = 7; }
    return n;
}

/* A watch that lists named buttons: it is never offered anything else. */
static void named_watch(void)
{
    uint8_t b[64], all[1000]; size_t len;
    notify_init(on_send, on_answer); subscribe(); assert(!strcmp(notify_style(), "unknown"));
    notify_t one = make(1); notify_add(&one);
    sent = 0; notify_on_control(b, words(b, 1, true)); size_t n = collect(all, 1); int before = sent;
    assert(attribute(all, n, 127, &len)); notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2);
    assert(sent == before && !strcmp(notify_style(), "named"));
    answers = 0; act(128, 1, 2); assert(answers == 1 && !strcmp(answer, "no"));
}

/* An older one, that only knows accept and decline: it shows so by never asking for the list. */
static void accept_watch(void)
{
    uint8_t b[64], all[1000]; size_t len; const uint8_t *a;
    notify_init(on_send, on_answer); subscribe();
    notify_t one = make(1); notify_add(&one);
    sent = 0; notify_on_control(b, words(b, 1, false)); size_t n = collect(all, 1); int before = sent;
    a = attribute(all, n, 6, &len); assert(len == 4 && !memcmp(a, "Done", 4));
    a = attribute(all, n, 7, &len); assert(len == 7 && !memcmp(a, "Not yet", 7));
    assert(sent == before);                               /* not before the words have arrived */
    notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2);
    assert(sent == before + 1 && out[before].type == GFDI_NOTIFICATION_UPDATE);
    assert(out[before].p[0] == 1 && out[before].p[1] == 0x1a && rd32(out[before].p + 4) == 1 && out[before].p[8] == 0x03);
    sent = 0; notify_on_control(b, words(b, 1, false)); collect(all, 1); before = sent;
    notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2); assert(sent == before);          /* once is enough */
    answers = 0; act(2, 1, 1); assert(answers == 1 && !strcmp(answer, "no"));          /* decline is a no, not a swipe */
    sent = 0; one = make(2); notify_add(&one); assert(out[0].p[8] == 0x03);            /* the next one is right at once */
    act(2, 2, 0); assert(!strcmp(answer, "yes"));
    notify_link_down(); subscribe(); assert(!strcmp(notify_style(), "unknown"));       /* it can be another watch */
}

/* One that asks for the list only when the message is opened: both styles are on offer by then, and named wins. */
static void late_watch(void)
{
    uint8_t b[64], all[1000]; size_t len;
    notify_init(on_send, on_answer); subscribe();
    notify_t one = make(1); notify_add(&one);
    sent = 0; notify_on_control(b, words(b, 1, false)); collect(all, 1); notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2);
    sent = 0; notify_on_control(b, words(b, 1, true)); size_t n = collect(all, 1);
    assert(attribute(all, n, 127, &len) && !strcmp(notify_style(), "named"));
    act(128, 1, 1); assert(!strcmp(answer, "yes"));
}

/* No buttons say nothing about the style. And no packet is larger than the watch takes. */
static void small_packets(void)
{
    uint8_t b[64], all[1000];
    notify_init(on_send, on_answer); subscribe();
    notify_t one = make(1); one.yes[0] = one.no[0] = 0; memset(one.body, 'x', 199); one.body[199] = 0; notify_add(&one);
    notify_set_max_packet(100);
    sent = 0; notify_on_control(b, words(b, 1, false)); collect(all, 1);
    for (int i = 1; i < sent; i++) assert(out[i].n + 6 <= 100);
    assert(sent >= 4); notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2); assert(!strcmp(notify_style(), "unknown"));
    for (int m = 0; m < 700; m += 7) { notify_set_max_packet(m); sent = 0; notify_on_control(b, words(b, 1, false)); collect(all, 1); }
}

/* Everything is for one watch only, also across a change of watch. */
static void two_watches(void)
{
    uint8_t b[64]; notify_init(on_send, on_answer); subscribe(); sent = answers = 0;
    notify_t x = make(1), y = make(1); y.watch = B; strcpy(y.title, "For B");
    notify_add(&y); assert(sent == 0);                     /* B is not here */
    notify_add(&x); assert(sent == 1 && out[0].p[3] == 1); /* and does not count */
    sent = 0; notify_remove(B, 2); notify_remove(A, 2); assert(sent == 0);
    notify_link_down(); notify_set_watch(B); sent = 0; notify_on_subscription((uint8_t[]){1, 0}, 2);
    assert(sent == 2 && rd32(out[1].p + 4) == 1);          /* only its own */
    uint8_t all[1000]; size_t len; sent = 0; notify_on_control(b, words(b, 1, true)); size_t n = collect(all, 1);
    const uint8_t *t = attribute(all, n, 1, &len); assert(len == 5 && !memcmp(t, "For B", 5));
    sent = 0; notify_remove(A, 1); assert(sent == 0);      /* gone without a word to B */
    act(128, 1, 1); assert(answers == 1);
    notify_link_down(); subscribe(); assert(sent == 3);    /* the answer, B's removal, the subscription; nothing is left for A */
    sent = 0; x.watch = 0; notify_add(&x); assert(sent == 0);
}

/* Two watches at the same time, each on its own link and with its own state. */
static void both_connected(void)
{
    uint8_t b[64], all[1000]; size_t len; notify_init(on_send, on_answer); answers = 0;
    notify_select(1); notify_set_watch(B); notify_on_subscription((uint8_t[]){1, 0}, 2);
    notify_select(0); notify_set_watch(A); assert(notify_enabled_on(1) && !notify_enabled_on(0) && !notify_enabled());
    notify_on_subscription((uint8_t[]){1, 0}, 2);
    notify_t x = make(7), y = make(7); y.watch = B; strcpy(y.title, "For B"); strcpy(y.body, "b");
    sent = 0; notify_add(&x); notify_select(1); notify_add(&y); assert(sent == 2);
    /* both fetch their words, a piece of one between pieces of the other */
    notify_set_max_packet(50); notify_select(0); notify_set_max_packet(50);
    sent = 0; notify_on_control(b, words(b, 7, true)); notify_select(1); notify_on_control(b, words(b, 7, true)); assert(sent == 4);
    size_t of[2] = { rd16(out[1].p), rd16(out[3].p) }, got[2] = { 0 }; uint8_t txt[2][600]; int i[2] = { 1, 3 };
    for (int go = 1; go;) { go = 0; for (int k = 0; k < 2; k++) { if (got[k] >= of[k]) continue; memcpy(txt[k] + got[k], out[i[k]].p + 6, out[i[k]].n - 6); got[k] += out[i[k]].n - 6; notify_select(k); i[k] = sent; if (got[k] < of[k]) { notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2); go = 1; } } }
    const uint8_t *t = attribute(txt[0], of[0], 1, &len); assert(len == 17 && !memcmp(t, "Feed the chickens", 17));
    t = attribute(txt[1], of[1], 1, &len); assert(len == 5 && !memcmp(t, "For B", 5)); (void)all;
    notify_select(1); act(128, 7, 2); assert(answers == 1 && !strcmp(answer, "no"));
    notify_select(0); act(128, 7, 1); assert(answers == 2 && !strcmp(answer, "yes"));      /* the same id on the other one is still there */
    notify_select(1); notify_link_down(); assert(!notify_enabled_on(1) && notify_enabled_on(0)); notify_select(0);
    for (uint32_t k = 50; k < 70; k++) { x = make(k); notify_add(&x); }                     /* many for A push out only those of A */
    notify_select(1); notify_set_watch(B); y = make(9); y.watch = B; notify_add(&y); notify_select(0); for (uint32_t k = 70; k < 90; k++) { x = make(k); notify_add(&x); }
    notify_select(1); sent = 0; notify_on_subscription((uint8_t[]){1, 0}, 2); assert(sent == 2 && rd32(out[1].p + 4) == 9);
    notify_link_down(); notify_select(0);
}

int main(void)
{
    both_connected();
    two_watches();
    named_watch(); accept_watch(); late_watch(); small_packets();
    uint8_t b[64], all[1000]; size_t n, len; const uint8_t *a;
    notify_init(on_send, on_answer); sent = answers = 0;

    /* before the watch asks, nothing goes out; then everything that waits does */
    notify_t one = make(0x123456); notify_add(&one); assert(sent == 0 && !notify_enabled());
    subscribe();
    assert(out[0].type == GFDI_RESPONSE && rd16(out[0].p) == GFDI_NOTIFICATION_SUBSCRIPTION && out[0].p[3] == 0 && out[0].p[4] == 1);
    assert(sent == 2 && out[1].type == GFDI_NOTIFICATION_UPDATE && out[1].n == 9);
    assert(out[1].p[0] == 0 && out[1].p[1] == 0x12 && rd32(out[1].p + 4) == 0x123456 && out[1].p[8] == 0x02);
    subscribe(); assert(sent == 3);                       /* it asks again and again; no repeats */

    /* the watch fetches the words and the buttons */
    n = with_id(b, 0, 0x123456);
    b[n++] = 0; b[n++] = 1; b[n++] = 10; b[n++] = 0; b[n++] = 4; b[n++] = 3; b[n++] = 200; b[n++] = 0; b[n++] = 5; b[n++] = 127; b[n++] = 0; b[n++] = 0; b[n++] = 0;
    sent = 0; notify_on_control(b, n);
    assert(out[0].type == GFDI_RESPONSE && rd16(out[0].p) == GFDI_NOTIFICATION_CONTROL);
    n = collect(all, 1);
    assert(all[0] == 0 && rd32(all + 1) == 0x123456);
    a = attribute(all, n, 1, &len); assert(len == 10 && !memcmp(a, "Feed the c", 10));
    a = attribute(all, n, 3, &len); assert(len == 19 && !memcmp(a, "Have you done this?", 19));
    a = attribute(all, n, 5, &len); assert(len == 15);
    a = attribute(all, n, 127, &len); assert(len == 1 + 7 + 10 && a[0] == 2 && a[1] == 1 && a[3] == 4 && !memcmp(a + 4, "Done", 4) && a[8] == 2 && !memcmp(a + 11, "Not yet", 7));
    a = attribute(all, n, 4, &len); assert(a + len == all + n && !memcmp(a, "19", 2));   /* the size goes last */

    /* yes, once */
    sent = 0; act(128, 0x123456, 1); assert(answers == 1 && !strcmp(answer, "yes") && answer_id == 0x123456);
    assert(out[1].type == GFDI_NOTIFICATION_UPDATE && out[1].p[0] == 2);                 /* and it goes from the watch */
    act(128, 0x123456, 1); assert(answers == 1);
    one = make(2); notify_add(&one); act(128, 2, 2); assert(!strcmp(answer, "no"));
    one = make(3); notify_add(&one); act(128, 3, 98); assert(!strcmp(answer, "dismissed"));
    one = make(4); notify_add(&one); act(2, 4, 1); assert(!strcmp(answer, "dismissed"));
    one = make(5); one.yes[0] = 0; notify_add(&one); answers = 0; act(128, 5, 1); assert(answers == 0);   /* there was no yes */
    notify_remove(A, 5);

    /* accept and decline, for older watches */
    notify_set_legacy(true); sent = 0; one = make(6); notify_add(&one);
    assert(out[0].p[1] == 0x1a && out[0].p[8] == 0x03);
    act(2, 6, 0); assert(!strcmp(answer, "yes"));
    one = make(7); notify_add(&one); act(2, 7, 1); assert(!strcmp(answer, "no"));
    notify_set_legacy(false);

    /* long words go in chunks, and never end in half a letter */
    one = make(8); memset(one.body, 'x', 199); one.body[199] = 0; memset(one.title, 'y', 63); strcpy(one.title, "Bob\xe2\x80\x99s");
    notify_add(&one); n = with_id(b, 0, 8);
    for (int i = 0; i < 2; i++) { b[n++] = 3; b[n++] = 200; b[n++] = 0; }
    b[n++] = 1; b[n++] = 5; b[n++] = 0;
    sent = 0; notify_on_control(b, n); assert(sent == 2); n = collect(all, 1); assert(sent == 3 && n == 5 + 2 * 202 + 3 + 3);
    a = attribute(all, n, 1, &len); assert(len == 3 && !memcmp(a, "Bob", 3));
    notify_on_data_status((uint8_t[]){ST_ACK, 0}, 2); assert(sent == 3);                 /* it is over */

    /* the link breaks and comes back */
    notify_link_down(); assert(!notify_enabled()); sent = 0; one = make(9); notify_add(&one); assert(sent == 0);
    subscribe(); assert(sent == 3);

    /* more than fit: the oldest goes */
    for (uint32_t i = 20; i < 40; i++) { sent = 0; one = make(i); notify_add(&one); }
    assert(sent == 2 && out[0].p[0] == 2 && out[1].p[3] == 12);

    /* an app name, and nonsense of every length */
    sent = 0; notify_on_control((uint8_t[]){1, 'a', 0, 0}, 4); n = collect(all, 1); assert(!memcmp(all + 6, "Reminder", 8));
    for (int c = 0; c < 256; c++) for (size_t l = 0; l < 12; l++) { uint8_t x[12]; memset(x, c, 12); sent = 0; notify_on_control(x, l); notify_on_subscription(x, l); notify_on_data_status(x, l); }
    printf("notify ok\n");
    return 0;
}
