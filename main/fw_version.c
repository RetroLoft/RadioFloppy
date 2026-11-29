/*
 * Firmware version numbers. See fw_version.h.
 */
#include <stdlib.h>
#include <string.h>

#include "fw_version.h"

bool fw_version_parse(const char *s, unsigned v[3])
{
    v[0] = v[1] = v[2] = 0;
    if (!s) {
        return false;
    }
    if (*s == 'v' || *s == 'V') {
        s++;
    }
    if (*s < '0' || *s > '9') {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        char *end;
        unsigned long n = strtoul(s, &end, 10);
        if (end == s) {
            break;
        }
        v[i] = n > 65535 ? 65535 : (unsigned)n;
        if (*end != '.' || end[1] < '0' || end[1] > '9') {
            break;
        }
        s = end + 1;
    }
    return true;
}

int fw_version_cmp(const char *a, const char *b)
{
    unsigned va[3], vb[3];
    bool oa = fw_version_parse(a, va), ob = fw_version_parse(b, vb);

    if (oa != ob) {
        return oa ? 1 : -1;
    }
    for (int i = 0; i < 3; i++) {
        if (va[i] != vb[i]) {
            return va[i] > vb[i] ? 1 : -1;
        }
    }
    return 0;
}

void fw_copy_utf8(char *dst, size_t size, const char *src)
{
    size_t n = src ? strlen(src) : 0;

    if (size == 0) {
        return;
    }
    if (n >= size) {
        n = size - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) {
            n--;            /* src[n] continues a character: cut before it starts */
        }
    }
    if (n) {
        memcpy(dst, src, n);
    }
    dst[n] = 0;
}
