/*
 * Unit test for remote_ir_rx_available(): learning is offered on Linux 6.x with the capture device
 * and the receiver's clock in the device tree. The rx_format file does not matter.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/utsname.h>

#include "remote/remote_ir_rx.h"
#include "remote/remote_ir.h"

static const char *s_release;
static int s_device, s_clock, s_format;

int __wrap_uname(struct utsname *un) {
    memset(un, 0, sizeof(*un));
    snprintf(un->release, sizeof(un->release), "%s", s_release);
    return 0;
}

int __wrap_access(const char *path, int mode) {
    (void)mode;
    if (strcmp(path, REMOTE_IR_RX_DEVICE) == 0) return s_device ? 0 : -1;
    if (strcmp(path, REMOTE_IR_RX_CLOCK_NODE) == 0) return s_clock ? 0 : -1;
    if (strcmp(path, REMOTE_IR_RX_FORMAT_FILE) == 0) return s_format ? 0 : -1;
    return -1;
}

/* The capture code needs it, this test does not */
int ir_parse_harmony_raw(const char *str, uint32_t *carrier, int32_t *timings, size_t max) {
    (void)str; (void)carrier; (void)timings; (void)max;
    return -1;
}

int main(void) {
    static const struct { const char *name, *release; int device, clock, format, want; } cases[] = {
        { "6.18 without rx_format", "6.18.65-harmony", 1, 1, 0, 1 },
        { "6.18 with rx_format", "6.18.65-harmony", 1, 1, 1, 1 },
        { "no capture device", "6.18.65-harmony", 0, 1, 1, 0 },
        { "system of v4.0.1: no clock", "6.18.65-harmony", 1, 0, 1, 0 },
        { "stock kernel", "2.6.37", 1, 1, 1, 0 },
    };
    int fail = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        s_release = cases[i].release;
        s_device = cases[i].device;
        s_clock = cases[i].clock;
        s_format = cases[i].format;
        if (remote_ir_rx_available() != (cases[i].want != 0)) {
            printf("[-] IR learn, %s: offered is not %d\n", cases[i].name, cases[i].want);
            fail = 1;
        }
    }
    if (!fail) printf("[+] test_remote_ir_rx_available passed\n");
    return fail;
}
