#include "version.h"
#include <stdbool.h>
#include <string.h>

/* "v1.2.3" plus an optional -suffix or +build. Returns the suffix, or NULL if this is not a semantic version. */
static const char *parse(const char *s, unsigned v[3])
{
    if (*s == 'v') s++;
    for (int i = 0; i < 3; i++) {
        if (i && *s++ != '.') return NULL;
        const char *start = s;
        for (v[i] = 0; *s >= '0' && *s <= '9'; s++) v[i] = v[i] * 10 + (*s - '0');
        if (s == start || s - start > 9 || (s - start > 1 && *start == '0')) return NULL;
    }
    return !*s || *s == '-' || *s == '+' ? s : NULL;
}

/* `git describe` output for a commit after a tag ("-5-g1a2b3c4") or a modified tree ("-dirty"). */
static bool is_dev(const char *suffix)
{
    size_t n = strlen(suffix);
    if (n >= 6 && !strcmp(suffix + n - 6, "-dirty")) return true;
    const char *p = strrchr(suffix, '-');
    if (!p || p[1] != 'g' || strlen(p + 2) < 4 || p[2 + strspn(p + 2, "0123456789abcdef")]) return false;
    const char *q = p;
    while (q > suffix && q[-1] >= '0' && q[-1] <= '9') q--;
    return q < p && q > suffix && q[-1] == '-';
}

upd_kind_t version_classify(const char *running, const char *release)
{
    unsigned r[3], n[3];
    const char *rs = parse(release, n);
    if (!rs || *rs == '-') return UPD_NONE;
    const char *cs = parse(running, r);
    if (!cs) return UPD_MANUAL;                     /* untagged development build: cannot be compared */
    bool dev = is_dev(cs);
    int cmp = 0;
    for (int i = 0; i < 3 && !cmp; i++) cmp = (n[i] > r[i]) - (n[i] < r[i]);
    if (!cmp && *cs == '-' && !dev) cmp = 1;        /* 1.2.0-rc.1 comes before 1.2.0 */
    if (cmp <= 0) return UPD_NONE;
    if (dev || n[0] != r[0] || (n[0] == 0 && n[1] != r[1])) return UPD_MANUAL;
    return UPD_AUTO;
}
