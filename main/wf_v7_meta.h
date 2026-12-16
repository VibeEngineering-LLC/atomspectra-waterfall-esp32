#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <math.h>

static inline int wf_v7_utf8_valid(const char *s) {
    const unsigned char *p = (const unsigned char *)s;
    while (*p != 0) {
        unsigned char c = *p;
        if (c <= 0x7F) {
            p++;
        } else if (c >= 0xC2 && c <= 0xDF) {
            if (p[1] < 0x80 || p[1] > 0xBF) return 0;
            p += 2;
        } else if (c == 0xE0) {
            if (p[1] < 0xA0 || p[1] > 0xBF) return 0;
            if (p[2] < 0x80 || p[2] > 0xBF) return 0;
            p += 3;
        } else if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
            if (p[1] < 0x80 || p[1] > 0xBF) return 0;
            if (p[2] < 0x80 || p[2] > 0xBF) return 0;
            p += 3;
        } else if (c == 0xED) {
            if (p[1] < 0x80 || p[1] > 0x9F) return 0;
            if (p[2] < 0x80 || p[2] > 0xBF) return 0;
            p += 3;
        } else if (c == 0xF0) {
            if (p[1] < 0x90 || p[1] > 0xBF) return 0;
            if (p[2] < 0x80 || p[2] > 0xBF) return 0;
            if (p[3] < 0x80 || p[3] > 0xBF) return 0;
            p += 4;
        } else if (c >= 0xF1 && c <= 0xF3) {
            if (p[1] < 0x80 || p[1] > 0xBF) return 0;
            if (p[2] < 0x80 || p[2] > 0xBF) return 0;
            if (p[3] < 0x80 || p[3] > 0xBF) return 0;
            p += 4;
        } else if (c == 0xF4) {
            if (p[1] < 0x80 || p[1] > 0x8F) return 0;
            if (p[2] < 0x80 || p[2] > 0xBF) return 0;
            if (p[3] < 0x80 || p[3] > 0xBF) return 0;
            p += 4;
        } else {
            return 0;
        }
    }
    return 1;
}

static inline int wf_v7_app_str(char *out, size_t cap, size_t *n, const char *s) {
    size_t len = strlen(s);
    if (*n + len + 1 > cap) return 0;
    memcpy(out + *n, s, len);
    *n += len;
    return 1;
}

static inline int wf_v7_app_num(char *out, size_t cap, size_t *n, double v) {
    char buf[32];
    int r;
    double val = (v == 0.0) ? 0.0 : v;
    r = snprintf(buf, sizeof(buf), "%.17g", val);
    if (r < 0) return 0;
    if ((size_t)r + *n + 1 > cap) return 0;
    memcpy(out + *n, buf, (size_t)r);
    *n += (size_t)r;
    return 1;
}

static inline size_t wf_v7_seg_json(char *out, size_t cap,
                                    const uint8_t record_id[16],
                                    const double *calibration, int calib_n,
                                    const char *serial) {
    size_t n = 0;
    int i;

    if (out == NULL || record_id == NULL || cap == 0) return 0;

    if (!wf_v7_app_str(out, cap, &n, "{\"kind\":\"segment\",\"source\":\"native\",\"record_id\":\""))
        return 0;

    {
        const char hx[] = "0123456789abcdef";
        for (i = 0; i < 16; i++) {
            if (n + 3 > cap) return 0;
            out[n] = hx[record_id[i] >> 4];
            out[n + 1] = hx[record_id[i] & 0x0F];
            n += 2;
        }
    }

    if (!wf_v7_app_str(out, cap, &n, "\"")) return 0;

    if (serial != NULL && serial[0] != 0 && wf_v7_utf8_valid(serial)) {
        const unsigned char *sp;
        if (!wf_v7_app_str(out, cap, &n, ",\"serial\":\"")) return 0;
        sp = (const unsigned char *)serial;
        while (*sp != 0) {
            unsigned char c = *sp;
            if (c == '"') {
                if (!wf_v7_app_str(out, cap, &n, "\\\"")) return 0;
            } else if (c == '\\') {
                if (!wf_v7_app_str(out, cap, &n, "\\\\")) return 0;
            } else if (c < 0x20) {
                char tmp[8];
                const char hx[] = "0123456789abcdef";
                tmp[0] = '\\';
                tmp[1] = 'u';
                tmp[2] = '0';
                tmp[3] = '0';
                tmp[4] = hx[(c >> 4) & 0x0F];
                tmp[5] = hx[c & 0x0F];
                tmp[6] = '\0';
                if (n + 7 > cap) return 0;
                memcpy(out + n, tmp, 6);
                n += 6;
            } else {
                if (n + 2 > cap) return 0;
                out[n] = (char)c;
                n += 1;
            }
            sp++;
        }
        if (!wf_v7_app_str(out, cap, &n, "\"")) return 0;
    }

    if (calibration != NULL && calib_n >= 1 && calib_n <= 33) {
        int all_finite = 1;
        for (i = 0; i < calib_n; i++) {
            if (!isfinite(calibration[i])) { all_finite = 0; break; }
        }
        if (all_finite) {
            if (!wf_v7_app_str(out, cap, &n, ",\"calibration\":[")) return 0;
            for (i = 0; i < calib_n; i++) {
                if (i > 0) {
                    if (!wf_v7_app_str(out, cap, &n, ",")) return 0;
                }
                if (!wf_v7_app_num(out, cap, &n, calibration[i])) return 0;
            }
            if (!wf_v7_app_str(out, cap, &n, "]")) return 0;
        }
    }

    if (!wf_v7_app_str(out, cap, &n, "}")) return 0;

    out[n] = '\0';
    return n;
}
