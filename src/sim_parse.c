/*
   7mobile: the SIM's answers read before and around its PIN. See sim_parse.h.
*/
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "sim_parse.h"

static const char* find(const char* str, size_t len, const char* what)
{
    const size_t n = strlen(what);
    for (size_t i = 0; i + n <= len; ++i) {
        if (!memcmp(str + i, what, n)) {
            return str + i;
        }
    }
    return NULL;
}

sim_state_t sim_parse_state(const char* str, size_t len, char* name, size_t namelen)
{
    const char* p   = find(str, len, "+CPIN:");
    const char* end = str + len;
    size_t n;

    if (name && namelen) {
        name[0] = '\0';
    }
    if (!p) {
        return SIM_STATE_UNKNOWN;
    }
    p += 6;
    while (p < end && (*p == ' ' || *p == '"')) {
        p++;
    }
    n = (size_t)(end - p);
    while (n > 0 && (p[n - 1] == '\r' || p[n - 1] == '\n' || p[n - 1] == ' ' || p[n - 1] == '"' || p[n - 1] == '\0')) {
        n--;
    }
    if (name && namelen) {
        const size_t c = n < namelen - 1 ? n : namelen - 1;
        memcpy(name, p, c);
        name[c] = '\0';
    }
    if (n == 5 && !memcmp(p, "READY", 5)) {
        return SIM_STATE_READY;
    }
    if (n == 7 && !memcmp(p, "SIM PIN", 7)) {
        return SIM_STATE_PIN;
    }
    if (n == 7 && !memcmp(p, "SIM PUK", 7)) {
        return SIM_STATE_PUK;
    }
    return n ? SIM_STATE_OTHER : SIM_STATE_UNKNOWN;
}

int sim_parse_iccid(const char* str, char* out, size_t outlen)
{
    static const char* const prefixes[] = {"+QCCID:", "+CCID:", "+ICCID:", "^ICCID:", "+CRSM:"};
    char digits[32];
    size_t n      = 0;
    const char* p = NULL;
    int crsm      = 0;

    for (unsigned idx = 0; idx < sizeof(prefixes) / sizeof(prefixes[0]); idx++) {
        if (!strncmp(str, prefixes[idx], strlen(prefixes[idx]))) {
            p    = str + strlen(prefixes[idx]);
            crsm = idx == sizeof(prefixes) / sizeof(prefixes[0]) - 1;
            break;
        }
    }
    if (!p || outlen < 21) {
        return -1;
    }
    while (*p == ' ') {
        p++;
    }
    if (crsm) {
        /* +CRSM: <sw1>,<sw2>,"<response>": the read succeeded only with sw1 144 (0x90) */
        char* comma;
        const long sw1 = strtol(p, &comma, 10);
        const char* q;
        if (sw1 != 144 || *comma != ',') {
            return -1;
        }
        q = strchr(comma + 1, ',');
        if (!q) {
            return -1;
        }
        q++;
        if (*q == '"') {
            q++;
        }
        for (; isxdigit((unsigned char)q[0]) && isxdigit((unsigned char)q[1]) && n + 2 < sizeof(digits); q += 2) {
            digits[n++] = q[1];
            digits[n++] = q[0];
        }
    } else {
        if (*p == '"') {
            p++;
        }
        for (; isxdigit((unsigned char)*p) && n + 1 < sizeof(digits); p++) {
            digits[n++] = *p;
        }
    }
    while (n > 0 && (digits[n - 1] == 'F' || digits[n - 1] == 'f')) {
        n--;
    }
    if (n < 18 || n > 20) {
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (!isdigit((unsigned char)digits[i])) {
            return -1;
        }
    }
    memcpy(out, digits, n);
    out[n] = '\0';
    return 0;
}

int sim_parse_pin_tries(const char* str)
{
    const char* p;
    long n;
    char* end;

    if (!strncmp(str, "+QPINC:", 7)) {
        p = strchr(str, ',');
        if (!p || strncmp(str + 7, " \"SC\"", 5)) {
            return -1;
        }
        n = strtol(p + 1, &end, 10);
        return end != p + 1 && n >= 0 && n <= 10 ? (int)n : -1;
    }
    if (!strncmp(str, "^CPIN:", 6)) {
        /* the fourth field: PIN times */
        p = str + 6;
        for (int field = 0; field < 3; field++) {
            p = strchr(p, ',');
            if (!p) {
                return -1;
            }
            p++;
        }
        n = strtol(p, &end, 10);
        return end != p && n >= 0 && n <= 10 ? (int)n : -1;
    }
    return -1;
}

int sim_parse_clck(const char* str)
{
    const char* p;

    if (strncmp(str, "+CLCK:", 6)) {
        return -1;
    }
    p = str + 6;
    while (*p == ' ') {
        p++;
    }
    if ((*p == '0' || *p == '1') && (p[1] == '\0' || p[1] == ',' || p[1] == '\r' || p[1] == '\n' || p[1] == ' ')) {
        return *p - '0';
    }
    return -1;
}
