/* Hub-wide Classic Bluetooth settings (bt_settings.h) and reload_settings IPC hook (bt_cmd.c). */
#include "bt_fake_btstack.h"
#include "../payload/source/bt_settings.h"
#include "../payload/source/hub_btstack/bt_state.c"
#include "../payload/source/hub_btstack/bt_paths.c"
#include "../payload/source/hub_btstack/bt_instance.c"
#include "../payload/source/bt_adapters.c"
#include "../payload/source/hub_btstack/bt_hid.c"
#include "../payload/source/hub_btstack/bt_hid_queue.c"
#include "../payload/source/hub_btstack/bt_cmd.c"
#include "../payload/source/hub_btstack/bt_reply.c"
#include "../payload/source/hub_btstack/bt_pairing.c"

static int s_fail;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("[-] FAIL: " __VA_ARGS__); printf("\n"); s_fail = 1; } \
    else { printf("  ok  " __VA_ARGS__); printf("\n"); } \
} while (0)

static int s_reload_calls;
static void on_reload_settings(void) { s_reload_calls++; }

static void write_raw(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    if (f) {
        fputs(text, f);
        fclose(f);
    }
}

int main(void) {
    mkdir(TEST_DIR, 0755);
    const char *path = TEST_DIR "/bt_settings.json";
    unlink(path);

    bt_settings_t s;
    CHECK(bt_settings_load(path, &s) == 1 && !s.disable_sniff,
          "missing file returns 1 and defaults disable_sniff=false");
    CHECK(bt_settings_link_policy(&s) == (BT_LINK_POLICY_ROLE_SWITCH | BT_LINK_POLICY_SNIFF_MODE),
          "default link policy enables role switch and sniff mode (0x0005)");
    CHECK(bt_settings_link_policy(NULL) == (BT_LINK_POLICY_ROLE_SWITCH | BT_LINK_POLICY_SNIFF_MODE),
          "NULL settings uses default link policy");

    s.disable_sniff = true;
    CHECK(bt_settings_link_policy(&s) == BT_LINK_POLICY_ROLE_SWITCH,
          "disable_sniff=true link policy keeps role switch only (0x0001)");
    CHECK(bt_settings_save(path, &s) == 0, "atomic save of disable_sniff=true succeeds");

    bt_settings_t loaded;
    CHECK(bt_settings_load(path, &loaded) == 0 && loaded.disable_sniff,
          "load reads back disable_sniff=true");

    s.disable_sniff = false;
    CHECK(bt_settings_save(path, &s) == 0, "atomic save of disable_sniff=false succeeds");
    CHECK(bt_settings_load(path, &loaded) == 0 && !loaded.disable_sniff,
          "load reads back disable_sniff=false");

    write_raw(path, "{}\n");
    CHECK(bt_settings_load(path, &loaded) == 0 && !loaded.disable_sniff,
          "empty JSON object defaults disable_sniff=false");

    write_raw(path, "{\"disable_sniff\": \"yes\"}\n");
    CHECK(bt_settings_load(path, &loaded) == -1 && !loaded.disable_sniff,
          "non-boolean disable_sniff returns -1 and keeps default false");

    write_raw(path, "not-json\n");
    CHECK(bt_settings_load(path, &loaded) == -1 && !loaded.disable_sniff,
          "invalid JSON returns -1 and keeps default false");

    /* IPC hook in bt_cmd.c */
    bt_cmd_reload_settings = NULL;
    s_reload_calls = 0;
    execute_btstack_cmd("reload_settings");
    CHECK(s_reload_calls == 0, "reload_settings with NULL callback is a safe no-op");

    bt_cmd_reload_settings = on_reload_settings;
    execute_btstack_cmd("reload_settings\n");
    CHECK(s_reload_calls == 1, "reload_settings dispatches to bt_cmd_reload_settings");

    execute_btstack_cmd("RELOAD_SETTINGS");
    CHECK(s_reload_calls == 2, "reload_settings is case-insensitive");

    unlink(path);
    return s_fail ? 1 : 0;
}
