/* Keeps the end of the console output in RTC memory, where it outlives a crash or restart (not a power cut), so that it can
 * be read over Wi-Fi. It still goes to the serial port as before. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
void netlog_start(void);                /* first thing in app_main: later tasks inherit stdout */
void netlog_mute(bool on);              /* for what is large or confidential: serial port only */
/* Copies what follows position *pos, moves *pos on, and returns the number of bytes; 0 at the end. */
size_t netlog_read(uint32_t *pos, char *out, size_t max);
