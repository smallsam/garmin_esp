/* GFDI framing: CRC16, COBS (Garmin variant), stream decoder, message builder.
 * Protocol details derived from Gadgetbridge (AGPL-3.0). */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#define GARMIN_EPOCH 631065600u

enum {
    GFDI_RESPONSE = 5000, GFDI_DOWNLOAD_REQUEST = 5002, GFDI_UPLOAD_REQUEST = 5003,
    GFDI_FILE_TRANSFER_DATA = 5004, GFDI_CREATE_FILE = 5005, GFDI_FILTER = 5007,
    GFDI_SET_FILE_FLAG = 5008, GFDI_FILE_AVAILABLE = 5009, GFDI_BATTERY_STATUS = 5023,
    GFDI_DEVICE_INFORMATION = 5024, GFDI_SYSTEM_EVENT = 5030, GFDI_SUPPORTED_FILE_TYPES = 5031,
    GFDI_NOTIFICATION_UPDATE = 5033, GFDI_NOTIFICATION_CONTROL = 5034, GFDI_NOTIFICATION_DATA = 5035,
    GFDI_NOTIFICATION_SUBSCRIPTION = 5036, GFDI_SYNCHRONIZATION = 5037, GFDI_PROTOBUF_REQUEST = 5043, GFDI_PROTOBUF_RESPONSE = 5044,
    GFDI_CONFIGURATION = 5050, GFDI_CURRENT_TIME_REQUEST = 5052,
};
enum { ST_ACK = 0, ST_NAK, ST_UNSUPPORTED, ST_DECODE_ERROR, ST_CRC_ERROR, ST_LENGTH_ERROR };
enum { SYSEV_SYNC_COMPLETE = 0, SYSEV_PAIR_COMPLETE = 4, SYSEV_SYNC_READY = 8 };

uint16_t gfdi_crc(uint16_t seed, const uint8_t *d, size_t n);

/* COBS (Garmin: leading and trailing 0x00). out must hold 2*n+3. Returns length. */
size_t gfdi_cobs_encode(const uint8_t *in, size_t n, uint8_t *out);

/* Streaming decoder: feed bytes, callback per decoded frame. */
typedef void (*gfdi_frame_cb)(const uint8_t *frame, size_t len, void *ctx);
typedef struct {
    uint8_t *buf; size_t cap, len; bool overflow;
    uint8_t *dec; /* scratch, same cap */
    gfdi_frame_cb cb; void *ctx;
} gfdi_decoder_t;
void gfdi_decoder_init(gfdi_decoder_t *d, uint8_t *buf, uint8_t *dec, size_t cap, gfdi_frame_cb cb, void *ctx);
void gfdi_decoder_reset(gfdi_decoder_t *d);
void gfdi_decoder_feed(gfdi_decoder_t *d, const uint8_t *data, size_t n);

/* Message builder */
typedef struct { uint8_t *buf; size_t cap, len; } gfdi_msg_t;
void gfdi_msg_begin(gfdi_msg_t *m, uint8_t *buf, size_t cap, uint16_t type);
void gfdi_put8(gfdi_msg_t *m, uint8_t v);
void gfdi_put16(gfdi_msg_t *m, uint16_t v);
void gfdi_put32(gfdi_msg_t *m, uint32_t v);
void gfdi_putstr(gfdi_msg_t *m, const char *s);
void gfdi_putbytes(gfdi_msg_t *m, const uint8_t *b, size_t n);
size_t gfdi_msg_finish(gfdi_msg_t *m); /* fills length + CRC, returns total length */

/* Frame validation: returns message type (compact form expanded) or -1. payload/plen set. */
int gfdi_parse(const uint8_t *frame, size_t len, const uint8_t **payload, size_t *plen);

/* little-endian readers */
static inline uint16_t rd16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
