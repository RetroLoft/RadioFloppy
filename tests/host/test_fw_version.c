/* Host test: firmware version numbers (main/fw_version.c). */
#include <stdio.h>
#include <string.h>

#include "fw_version.h"

static int failures;

#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failures++; } } while (0)

int main(void)
{
    unsigned v[3];

    CHECK(fw_version_parse("v1.2.3", v) && v[0] == 1 && v[1] == 2 && v[2] == 3);
    CHECK(fw_version_parse("10.0", v) && v[0] == 10 && v[1] == 0 && v[2] == 0);
    CHECK(fw_version_parse("2.1.0-rc1", v) && v[0] == 2 && v[1] == 1 && v[2] == 0);
    CHECK(!fw_version_parse("latest", v));
    CHECK(!fw_version_parse("", v));

    CHECK(fw_version_cmp("v1.0.1", "1.0.0") > 0);
    CHECK(fw_version_cmp("1.0.0", "v1.0.0") == 0);
    CHECK(fw_version_cmp("1.10.0", "1.9.9") > 0);
    CHECK(fw_version_cmp("1.0", "1.0.0") == 0);
    CHECK(fw_version_cmp("0.9.9", "1.0.0") < 0);
    CHECK(fw_version_cmp("v2", "1.99.99") > 0);
    CHECK(fw_version_cmp("nightly", "1.0.0") < 0);

    char buf[6];
    fw_copy_utf8(buf, sizeof(buf), "abc\xc3\xa9xyz");    /* "abcé" fits exactly */
    CHECK(strcmp(buf, "abc\xc3\xa9") == 0);
    fw_copy_utf8(buf, sizeof(buf), "abcd\xc3\xa9");      /* é would be cut: dropped */
    CHECK(strcmp(buf, "abcd") == 0);
    fw_copy_utf8(buf, sizeof(buf), "ab");
    CHECK(strcmp(buf, "ab") == 0);
    fw_copy_utf8(buf, sizeof(buf), NULL);
    CHECK(buf[0] == 0);

    printf(failures ? "%d FAILED\n" : "firmware versions OK\n", failures);
    return failures != 0;
}
