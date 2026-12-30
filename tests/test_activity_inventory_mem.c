/* load_activity_inventory() of the real config_store.c with as many activities as the Hub takes
 * (issue #1307): every step, device and input is there, freeing it leaves nothing (ASan), and an
 * allocation that fails fails the load. An activity without its steps would start as if all was
 * well. */
#include "config_store.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_dry_run = 0;
void state_watch_notify_config_changed(const char *what) { (void)what; }

#define STEPS MAX_ACTIVITY_STEPS

/* the allocation to fail, counted down; -1: none */
static int s_fail_at = -1;
void *__real_malloc(size_t n);
void *__real_calloc(size_t n, size_t s);
static int fails(void) { return s_fail_at >= 0 && s_fail_at-- == 0; }
void *__wrap_malloc(size_t n) { return fails() ? NULL : __real_malloc(n); }
void *__wrap_calloc(size_t n, size_t s) { return fails() ? NULL : __real_calloc(n, s); }

static int complete(const struct activity_inventory *inv) {
    if (inv->count != MAX_ACTIVITIES) return 0;
    for (int i = 0; i < inv->count; i++) {
        const struct activity_item *a = &inv->items[i];
        if (a->start_count != STEPS || a->stop_count != 2 || a->device_count != 2 || a->input_count != 1) return 0;
        if (strcmp(a->start_steps[STEPS - 1].command, "Last") != 0 || strcmp(a->device_ids[1], "2") != 0 ||
            strcmp(a->input_targets[0].name, "HDMI 1") != 0) return 0;
    }
    return 1;
}

int main(void) {
    FILE *f = fopen(HARMONY_ACTIVITIES_FILE, "w");
    if (!f) { perror(HARMONY_ACTIVITIES_FILE); return 1; }
    fputs("{\"activities\":[", f);
    for (int a = 0; a < MAX_ACTIVITIES + 1; a++) {
        fprintf(f, "%s{\"id\":\"%d\",\"name\":\"Act%d\",\"deviceIds\":[\"1\",\"2\"],\"inputTargets\":{\"1\":\"HDMI 1\"},"
                   "\"startSequence\":[", a ? "," : "", a + 1, a + 1);
        /* the first has six more than are sent: its first MAX_ACTIVITY_STEPS stay */
        for (int s = 0; s < (a ? STEPS : STEPS + 6); s++)
            fprintf(f, "%s{\"type\":\"IRCommand\",\"deviceId\":\"1\",\"command\":\"%s\"}", s ? "," : "", s == STEPS - 1 ? "Last" : "Up");
        fputs("],\"stopSequence\":[{\"type\":\"IRCommand\",\"deviceId\":\"1\",\"command\":\"Off\"},"
              "{\"type\":\"IRCommand\",\"deviceId\":\"2\",\"command\":\"Off\"}]}", f);
    }
    fputs("]}", f);
    fclose(f);
    config_store_init();

    struct activity_inventory inv;
    if (load_activity_inventory(&inv) != 0 || !complete(&inv)) {
        fprintf(stderr, "[-] FAIL: %d of %d activities, or one is not complete\n", inv.count, MAX_ACTIVITIES);
        return 1;
    }
    free_activity_inventory(&inv);
    free_activity_inventory(&inv); /* safe again, as on one never loaded */
    free_activity_inventory(NULL);
    printf("[+] %d activities of %d steps loaded and freed\n", MAX_ACTIVITIES, STEPS);

    int refused = 0;
    for (int n = 0;; n++) {
        s_fail_at = n;
        int rc = load_activity_inventory(&inv);
        int failed = s_fail_at < 0;
        s_fail_at = -1;
        if (!failed) { /* past the last allocation */
            free_activity_inventory(&inv);
            break;
        }
        if (rc == 0 || inv.count != 0 || inv.items) {
            fprintf(stderr, "[-] FAIL: allocation %d failed and the load answered %d with %d activities\n", n, rc, inv.count);
            return 1;
        }
        refused++;
    }
    /* items, two scratch buffers, and four lists of every activity */
    if (refused != 3 + 4 * MAX_ACTIVITIES) {
        fprintf(stderr, "[-] FAIL: %d allocations seen, want %d\n", refused, 3 + 4 * MAX_ACTIVITIES);
        return 1;
    }
    printf("[+] each of the %d allocations that fails fails the load\n", refused);
    return 0;
}
