/*
 * Firmware version numbers: "1.2.3" or a release tag "v1.2.3". Pure C (host
 * tests: tests/host/test_fw_version.c).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Parse up to three numbers ("1", "1.2", "v1.2.3"; anything after the
 * numbers, like "-rc1", is ignored). false: no number at all. */
bool fw_version_parse(const char *s, unsigned v[3]);

/* <0, 0, >0 like strcmp. A string without a number counts as lowest. */
int fw_version_cmp(const char *a, const char *b);

/* Copy src into dst (size bytes incl. the 0) without cutting a UTF-8
 * character in two. */
void fw_copy_utf8(char *dst, size_t size, const char *src);
