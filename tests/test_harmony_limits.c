/* Unit test for harmony_limits.h / harmony_limits.c:
 * - STORAGE_LARGE_THRESHOLD_BYTES boundary (1 GiB - 1, 1 GiB, 1 GiB + 1)
 * - RAM tier interaction on large (>1 GiB) storage (32 MB Hub vs 64 MB / Linux)
 * - Per-icon 16 KB hard ceiling (cannot be raised even on >1 GiB storage, can be lowered)
 * - Icon count/total clamping on <=1 GiB storage vs overrides on >1 GiB storage
 * - harmony_limits_to_json() warnings */
#define TEST_HARNESS 1
#include "harmony_limits.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_fail;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fprintf(stderr, "[-] FAIL: %s\n", msg); g_fail++; } \
} while (0)

static void set_storage(const char *bytes) {
    setenv("HARMONY_STORAGE_TOTAL_BYTES", bytes, 1);
}

int main(void) {
    setenv("HARMONY_PROC_CMDLINE", "/dev/null", 1);
    struct harmony_effective_limits lim;

    /* 1. Storage threshold boundary: strictly > 1 GiB (1073741824) */
    set_storage("1073741823");
    CHECK(platform_storage_large() == 0, "1 GiB - 1 is not large storage");
    set_storage("1073741824");
    CHECK(platform_storage_large() == 0, "exactly 1 GiB is not large storage");
    set_storage("1073741825");
    CHECK(platform_storage_large() == 1, "1 GiB + 1 is large storage");

    /* 2. Flash (<=1 GiB) defaults + clamping */
    set_storage("10485760"); /* 10 MB Hub flash */
    harmony_limits_compute(&lim, 65536, 1024, 16 * 1024 * 1024, 32);
    CHECK(!lim.storage_large, "10 MB flash: storage_large == 0");
    CHECK(lim.config_file_max_bytes == CONFIG_FILE_MAX_BYTES, "flash config_file_max_bytes");
    CHECK(lim.custom_icon_max_bytes == 16384, "flash icon bytes clamped to 16 KB");
    CHECK(lim.custom_icon_max_count == CUSTOM_ICONS_MAX_COUNT, "flash icon count clamped to 128");
    CHECK(lim.custom_icon_max_total == CUSTOM_ICONS_MAX_TOTAL, "flash icon total clamped to 512 KB");
    CHECK(MAX_ACTIVITIES == 32 && RF_MAX_ACTIVITIES == 32, "issue #1307 default 32 activities");

    /* Lowering icon size is allowed even on flash */
    harmony_limits_compute(&lim, 8192, 64, 256 * 1024, 32);
    CHECK(lim.custom_icon_max_bytes == 8192, "flash allows lowering icon bytes to 8 KB");
    CHECK(lim.custom_icon_max_count == 64, "flash allows lowering icon count to 64");
    CHECK(lim.custom_icon_max_total == 256 * 1024, "flash allows lowering icon total to 256 KB");

    /* 3. Large (>1 GiB) storage on 32 MB Hub (RAM-safe caps) */
    set_storage("16000000000"); /* 16 GB stick */
    harmony_limits_compute(&lim, 65536, 1024, 16 * 1024 * 1024, 32);
    CHECK(lim.storage_large == 1, "16 GB stick: storage_large == 1");
    CHECK(lim.config_file_max_bytes == CONFIG_FILE_MAX_BYTES, "32 MB + stick keeps the 1 MB config cap");
    CHECK(lim.custom_icon_max_bytes == 16384, "16 GB stick STILL hard-caps icon bytes at 16 KB");
    CHECK(lim.custom_icon_max_count == 1024, "16 GB stick honors icon count override");
    CHECK(lim.custom_icon_max_total == 16 * 1024 * 1024, "16 GB stick honors icon total override");

    /* 4. Large (>1 GiB) storage on 64 MB Hub / Linux */
    harmony_limits_compute(&lim, 0, 0, 0, 64);
    CHECK(lim.config_file_max_bytes == CONFIG_FILE_MAX_BYTES_LARGE, "64 MB + stick uses 4 MB config cap");
    CHECK(lim.custom_icon_max_count == CUSTOM_ICONS_MAX_COUNT_LARGE, "default large icon count 2048");
    CHECK(lim.custom_icon_max_total == CUSTOM_ICONS_MAX_TOTAL_LARGE, "default large icon total 32 MB");

    /* A stick of 1 GiB or less: the flash defaults, and the icon count and total up to the user */
    FILE *cl = fopen("test_limits_cmdline", "w");
    if (!cl) return 1;
    fputs("console=none harmony.usb=main\n", cl);
    fclose(cl);
    setenv("HARMONY_PROC_CMDLINE", "test_limits_cmdline", 1);
    set_storage("536870912");
    harmony_limits_compute(&lim, 0, 0, 0, 32);
    CHECK(lim.custom_icon_max_count == CUSTOM_ICONS_MAX_COUNT && lim.custom_icon_max_total == CUSTOM_ICONS_MAX_TOTAL,
          "small stick: the flash defaults");
    harmony_limits_compute(&lim, 0, 1024, 16 * 1024 * 1024, 32);
    CHECK(lim.custom_icon_max_count == 1024 && lim.custom_icon_max_total == 16 * 1024 * 1024,
          "small stick: count and total can be raised");
    unlink("test_limits_cmdline");
    setenv("HARMONY_PROC_CMDLINE", "/dev/null", 1);

    /* 5. JSON warnings */
    set_storage("10485760");
    harmony_limits_compute(&lim, 32768, 512, 4 * 1024 * 1024, 32);
    cJSON *j = harmony_limits_to_json(&lim, 32768, 512, 4 * 1024 * 1024);
    cJSON *w = j ? cJSON_GetObjectItemCaseSensitive(j, "warnings") : NULL;
    CHECK(cJSON_IsArray(w) && cJSON_GetArraySize(w) >= 3, "JSON includes clamping warnings");
    cJSON_Delete(j);

    if (g_fail) return 1;
    printf("[+] test_harmony_limits: all checks passed\n");
    return 0;
}
