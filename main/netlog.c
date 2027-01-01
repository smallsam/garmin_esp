#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "netlog.h"
#include "esp_attr.h"
#include "esp_vfs.h"
#include "freertos/FreeRTOS.h"

#define SIZE 7168                       /* of the 8 KB of RTC slow memory */
#define MAGIC 0x6e6c6f67
static RTC_NOINIT_ATTR struct { uint32_t magic, pos, check; char d[SIZE]; } mem;     /* pos: bytes written so far, ever */
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool muted;
static int serial = -1;

static void keep(const char *d, size_t n)
{
    while (n) {
        size_t c = n < 64 ? n : 64;     /* interrupts are off meanwhile */
        portENTER_CRITICAL(&mux);
        for (size_t i = 0; i < c; i++) mem.d[(mem.pos + i) % SIZE] = d[i];
        mem.pos += c; mem.check = ~mem.pos;
        portEXIT_CRITICAL(&mux);
        d += c; n -= c;
    }
}

size_t netlog_read(uint32_t *pos, char *out, size_t max)
{
    size_t n = 0;
    portENTER_CRITICAL(&mux);
    uint32_t end = mem.pos, first = end > SIZE ? end - SIZE : 0;
    if (*pos < first || *pos > end) *pos = first;       /* overwritten since, or from before a power cut */
    while (n < max && n < 128 && *pos < end) out[n++] = mem.d[(*pos)++ % SIZE];
    portEXIT_CRITICAL(&mux);
    return n;
}

void netlog_mute(bool on) { fflush(stdout); muted = on; }

static int v_open(const char *path, int flags, int mode) { return 0; }
static int v_close(int fd) { return 0; }
static int v_fstat(int fd, struct stat *st) { memset(st, 0, sizeof *st); st->st_mode = S_IFCHR; return 0; }
static ssize_t v_write(int fd, const void *d, size_t n)
{
    if (!muted) keep(d, n);
    if (serial >= 0) write(serial, d, n);
    return n;
}

void netlog_start(void)
{
    if (mem.magic != MAGIC || mem.check != ~mem.pos || mem.pos > 0xf0000000) { mem.pos = 0; mem.check = ~0u; mem.magic = MAGIC; }
    static const esp_vfs_t vfs = { .flags = ESP_VFS_FLAG_DEFAULT, .open = v_open, .close = v_close, .fstat = v_fstat, .write = v_write };
    if (esp_vfs_register("/netlog", &vfs, NULL) != ESP_OK) { printf("NETLOG off\n"); return; }
    static char buf[256];
    fflush(stdout);
    FILE *f = freopen("/netlog/out", "w", stdout);
    /* Only now, and not before freopen: all users of /dev/console, stderr too, share one descriptor, which each open replaces
     * and each close closes. freopen closes it. Left like that, its number goes to the next file that is opened, and what
     * is meant for the console is written into that file. */
    serial = open("/dev/console", O_RDWR);
    if (!f) return;
    setvbuf(stdout, buf, _IOLBF, sizeof buf);
}
