/* The link policy of the Classic Bluetooth links (bt_link_policy.c): what is sent to the controller,
 * and in which order, when the setting changes, a host connects or a link changes its mode. */
#include "bt_fake_btstack.h"
#include <stdarg.h>

typedef struct { uint16_t opcode; } hci_cmd_t;
const hci_cmd_t hci_write_link_policy_settings = { 0x080d };
static char s_sent[1024];
static bool s_busy;
static int s_default_policy = -1;
static void sent(const char *fmt, ...) {
    size_t n = strlen(s_sent);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(s_sent + n, sizeof(s_sent) - n, fmt, ap);
    va_end(ap);
}
bool hci_can_send_command_packet_now(void) { return !s_busy; }
void gap_set_default_link_policy_settings(uint16_t policy) { s_default_policy = policy; }
uint8_t gap_sniff_mode_exit(hci_con_handle_t handle) { sent("exit %02x; ", handle); return 0; }
uint8_t hci_send_cmd(const hci_cmd_t *cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    int handle = va_arg(ap, int), policy = va_arg(ap, int);
    va_end(ap);
    sent("write %02x=%04x; ", handle, policy);
    return 0;
}

#define BT_SETTINGS_FILE TEST_DIR "/bt_link_policy.json"
#include "../payload/source/hub_btstack/bt_state.c"
#include "../payload/source/hub_btstack/bt_paths.c"
#include "../payload/source/hub_btstack/bt_instance.c"
#include "../payload/source/bt_adapters.c"
#include "../payload/source/hub_btstack/bt_hid.c"
#include "../payload/source/hub_btstack/bt_hid_queue.c"
#include "../payload/source/hub_btstack/bt_cmd.c"
#include "../payload/source/hub_btstack/bt_reply.c"
#include "../payload/source/hub_btstack/bt_pairing.c"
#include "../payload/source/hub_btstack/bt_link_policy.c"

static int s_fail;

/* What was sent, with every waiting command let through */
static void expect(const char *want, const char *what) {
    for (int i = 0; i < 10; i++) bt_link_policy_send_if_pending();
    if (strcmp(s_sent, want) != 0) { printf("[-] FAIL: %s: sent \"%s\", want \"%s\"\n", what, s_sent, want); s_fail = 1; }
    else printf("  ok  %s\n", what);
    s_sent[0] = '\0';
}

static void setting(bool disable) {
    bt_settings_t s = { .disable_sniff = disable };
    if (bt_settings_save(BT_SETTINGS_FILE, &s) != 0) { printf("[-] FAIL: settings not saved\n"); s_fail = 1; }
}

static void host(int i, hci_con_handle_t handle) {
    g_hosts[i].connected = true;
    g_hosts[i].acl_handle = handle;
    bt_link_policy_host_opened(i);
}

int main(void) {
    mkdir(TEST_DIR, 0755);
    unlink(BT_SETTINGS_FILE);
    g_hci_inited = true;
    for (int i = 0; i < MAX_HOST_CONNS; i++) g_hosts[i].acl_handle = HCI_CON_HANDLE_INVALID;
    bt_cmd_reload_settings = bt_link_policy_reload;

    bt_link_policy_controller_started();
    if (s_default_policy != 0x0005) { printf("[-] FAIL: default policy 0x%04x\n", s_default_policy); s_fail = 1; }
    host(0, 0x40);
    host(1, 0x41);
    bt_link_policy_input_opened(0x50);
    expect("", "never set: nothing is sent when a host or the Classic input connects");
    bt_link_policy_mode_changed(0x41, true);
    expect("", "never set: Sniff mode is let be");

    setting(true);
    execute_btstack_cmd("reload_settings");
    if (s_default_policy != 0x0001) { printf("[-] FAIL: default policy 0x%04x\n", s_default_policy); s_fail = 1; }
    expect("exit 41; write 40=0001; write 41=0001; ", "turned on: out of Sniff mode first, then each host's policy");
    bt_link_policy_mode_changed(0x41, false);
    expect("write 41=0001; ", "out of Sniff mode: the policy again, the controller may have refused it");

    bt_link_policy_mode_changed(0x40, true);
    expect("exit 40; ", "a host that enters Sniff mode after all is taken out again");
    bt_link_policy_mode_changed(0x40, false);
    expect("write 40=0001; ", "and gets the policy");

    host(2, 0x42);
    expect("write 42=0001; ", "a new host gets the policy");
    bt_link_policy_input_opened(0x50);
    expect("write 50=0005; ", "the Classic input's remote may use Sniff mode");

    s_busy = true;
    bt_link_policy_reload();
    expect("", "a busy controller gets nothing");
    bt_link_policy_host_closed(1);
    g_hosts[1].connected = false;
    g_hosts[1].acl_handle = HCI_CON_HANDLE_INVALID;
    s_busy = false;
    expect("write 40=0001; write 42=0001; ", "the rest once it is free, without the host that left");

    setting(false);
    execute_btstack_cmd("reload_settings");
    if (s_default_policy != 0x0005) { printf("[-] FAIL: default policy 0x%04x\n", s_default_policy); s_fail = 1; }
    expect("write 40=0005; write 42=0005; ", "turned off: each host may use Sniff mode again");

    unlink(BT_SETTINGS_FILE);
    return s_fail;
}
