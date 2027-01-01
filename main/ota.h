#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "version.h"

typedef enum { OTA_IDLE, OTA_CHECKING, OTA_DOWNLOADING, OTA_RESTARTING } ota_state_t;
typedef struct {
    ota_state_t state;
    char latest[32];            /* newest published release tag, "" until a check has succeeded */
    upd_kind_t kind;            /* what `latest` means for the running firmware */
    bool rolled_back;           /* `latest` was tried on this device and did not come up; not retried automatically */
    int percent;
    char error[80];             /* why the last check or install failed, "" if it did not */
    int32_t checked_age_s;      /* -1 if never checked */
} ota_info_t;

const char *ota_running_version(void);
void ota_start(void);
void ota_info(ota_info_t *out);
/* Look for a new release, and install it if `install`. False if an update is already in progress. */
bool ota_request(bool install);
/* Installs the release with this tag, newer or not, prereleases too: for test builds. */
bool ota_install_tag(const char *tag);
