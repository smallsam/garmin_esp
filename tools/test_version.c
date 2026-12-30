/* Host test: cc -Imain tools/test_version.c main/version.c -o /tmp/test_version && /tmp/test_version */
#include "version.h"
#include <stdio.h>

int main(void)
{
    static const struct { const char *run, *rel; upd_kind_t want; } t[] = {
        { "v0.4.0", "v0.4.0", UPD_NONE },   { "v0.4.0", "v0.4.1", UPD_AUTO },    { "0.4.0", "v0.4.1", UPD_AUTO },
        { "v0.4.9", "v0.4.10", UPD_AUTO },  { "v0.4.1", "v0.4.0", UPD_NONE },    { "v0.4.0", "v0.5.0", UPD_MANUAL },
        { "v0.9.0", "v1.0.0", UPD_MANUAL }, { "v1.2.3", "v1.2.4", UPD_AUTO },    { "v1.2.3", "v1.3.0", UPD_AUTO },
        { "v1.9.9", "v2.0.0", UPD_MANUAL }, { "v2.0.0", "v1.9.9", UPD_NONE },
        /* prereleases: never offered, but a device running one moves to the final release */
        { "v0.4.0", "v0.4.1-rc.1", UPD_NONE }, { "v0.4.1-rc.1", "v0.4.1", UPD_AUTO }, { "v0.4.1-rc.1", "v0.4.0", UPD_NONE },
        { "v1.0.0-rc.1", "v1.0.0", UPD_AUTO }, { "v1.0.0+build5", "v1.0.0", UPD_NONE }, { "v1.0.0", "v1.0.0+build5", UPD_NONE },
        /* development builds: never replaced automatically */
        { "v0.4.0-3-g1a2b3c4", "v0.4.0", UPD_NONE }, { "v0.4.0-3-g1a2b3c4", "v0.4.1", UPD_MANUAL },
        { "v0.4.0-dirty", "v0.4.0", UPD_NONE }, { "v0.4.0-dirty", "v0.4.1", UPD_MANUAL },
        { "5a738ef", "v0.4.0", UPD_MANUAL }, { "5a738ef-dirty", "v0.4.0", UPD_MANUAL }, { "1", "v0.4.0", UPD_MANUAL },
        /* tags that are not semantic versions */
        { "v0.4.0", "nightly", UPD_NONE }, { "v0.4.0", "v0.5", UPD_NONE }, { "v0.4.0", "v0.04.1", UPD_NONE },
        { "v0.4.0", "v0.5.0.1", UPD_NONE }, { "v0.4.0", "", UPD_NONE }, { "v0.4.0", "v99999999999.0.0", UPD_NONE },
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
        upd_kind_t k = version_classify(t[i].run, t[i].rel);
        if (k != t[i].want) { printf("FAIL %s -> %s: got %d want %d\n", t[i].run, t[i].rel, k, t[i].want); bad++; }
    }
    printf("%s\n", bad ? "FAILED" : "all version tests passed");
    return bad != 0;
}
