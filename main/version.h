#pragma once
/* Semantic-version policy for OTA updates. Plain C so it can be tested on the host (tools/test_version.c). */
typedef enum {
    UPD_NONE,          /* the running firmware is the same or newer, or the release tag is not a plain X.Y.Z */
    UPD_AUTO,          /* newer and compatible: may be installed without asking */
    UPD_MANUAL,        /* newer but breaking, or we are running a development build: only on request */
} upd_kind_t;

/* Compatible means same major version; while major is 0, the minor version must match too. */
upd_kind_t version_classify(const char *running, const char *release);
