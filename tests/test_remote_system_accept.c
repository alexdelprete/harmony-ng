/* When remote_ui takes a system update over the radio (accept_system() in remote_system.c): the bundle
 * is held in RAM (/tmp), so there must be 12 MB besides it, room in /tmp, and room on flash for what is
 * unpacked. The files, the sizes and the kernel are stand-ins. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <unistd.h>

static unsigned long s_ram_kb, s_tmp_kb, s_flash_kb;
static const char *s_release = "6.18.65-harmony";
static int s_unconfirmed_file, s_power = 1;

static int fake_uname(struct utsname *u) { snprintf(u->release, sizeof(u->release), "%s", s_release); return 0; }
static int fake_access(const char *path, int mode) {
    (void)mode;
    return strstr(path, "/init") || (s_unconfirmed_file && strstr(path, "unconfirmed")) ? 0 : -1;
}
static int fake_statvfs(const char *path, struct statvfs *sv) {
    memset(sv, 0, sizeof(*sv));
    sv->f_frsize = 1024;
    sv->f_bavail = strcmp(path, "/tmp") == 0 ? s_tmp_kb : s_flash_kb;
    return 0;
}
static const char *s_kernel_name = "U-Boot-NG v2026.10 remote";
static FILE *fake_fopen(const char *path, const char *mode) {
    static char text[128];
    if (strncmp(path, "/sys/class/ubi/", 15) == 0) {   /* ubi0_0 is "rootfs", ubi0_1 "kernel" */
        snprintf(text, sizeof(text), "%s\n", strstr(path, "ubi0_1/") ? "kernel" : "rootfs");
        return strstr(path, "ubi0_0/") || strstr(path, "ubi0_1/") ? fmemopen(text, strlen(text), mode) : NULL;
    }
    if (strcmp(path, "/dev/ubi0_1") == 0) {
        memset(text, 0, sizeof(text));
        snprintf(text + 32, 32, "%s", s_kernel_name);
        return fmemopen(text, 64, mode);
    }
    snprintf(text, sizeof(text), "MemTotal: 60000 kB\nMemFree: 1000 kB\nMemAvailable: %lu kB\n", s_ram_kb);
    return fmemopen(text, strlen(text), mode);
}
#define uname(u) fake_uname(u)
#define access(p, m) fake_access(p, m)
#define statvfs(p, s) fake_statvfs(p, s)
#define fopen(p, m) fake_fopen(p, m)
#include "../payload/source/remote/remote_system.c"
#undef fopen
#undef statvfs

volatile uint64_t g_last_hub_frame_ms;
bool remote_on_external_power(void) { return s_power; }
void remote_blob_register(const remote_blob_kind_t *k) { (void)k; }
uint64_t get_monotonic_ms(void) { return 0; }

static uint32_t s_held;
uint32_t remote_blob_held(void) { return s_held; }

static int s_failures;
static void expect(const char *what, uint8_t want) {
    uint8_t got = s_kind.accept(RF_BLOB_FMT_TAR, 3u * 1024 * 1024, 1);
    printf("  [%s] %s (%u)\n", got == want ? "ok" : "FAIL", what, got);
    s_failures += got != want;
}

int main(void) {
    s_ram_kb = (3 + 12) * 1024;
    s_tmp_kb = 3 * 1024;
    s_flash_kb = (3 + 6) * 1024;
    expect("just enough of everything", RF_BLOB_OK);
    s_ram_kb--;
    expect("less than 12 MB of RAM besides the bundle", RF_BLOB_NO_SPACE);
    s_ram_kb++;
    s_tmp_kb--;
    expect("no room in /tmp", RF_BLOB_NO_SPACE);
    s_tmp_kb++;
    s_flash_kb--;
    expect("no room on flash", RF_BLOB_NO_SPACE);
    /* a resume with 2 of the 3 MB in /tmp */
    s_held = 2u * 1024 * 1024;
    s_ram_kb -= 2 * 1024;
    s_tmp_kb -= 2 * 1024;
    expect("a resume, no room on flash for the whole bundle", RF_BLOB_NO_SPACE);
    s_flash_kb++;
    expect("a resume, room for the rest", RF_BLOB_OK);
    s_tmp_kb--;
    expect("a resume, no room in /tmp for the rest", RF_BLOB_NO_SPACE);
    s_held = 0;
    s_ram_kb += 2 * 1024;
    s_tmp_kb += 2 * 1024 + 1;
    s_power = 0;
    expect("on battery", RF_BLOB_NO_POWER);
    s_power = 1;
    s_unconfirmed_file = 1;
    expect("the last update not confirmed yet", RF_BLOB_BUSY);
    s_unconfirmed_file = 0;
    s_kernel_name = "Linux-6.18.65-harmony";
    expect("a remote without U-Boot-NG", RF_BLOB_NO_UBOOTNG);
    s_release = "2.6.37";
    expect("the stock kernel", RF_BLOB_BAD_KIND);
    printf(s_failures ? "test_remote_system_accept: %d FAILED\n" : "test_remote_system_accept: OK\n", s_failures);
    return s_failures != 0;
}
