#include "bt_link_policy.h"

#include "../bt_settings.h"

static bt_settings_t s_settings;
/* bit i: g_hosts[i] */
static uint8_t s_write_pending;      /* its link policy is to be written */
static uint8_t s_exit_sniff_pending; /* it is to leave Sniff mode */
static uint8_t s_in_sniff;
/* the Classic HID input's link, while its policy is to be written */
static hci_con_handle_t s_input_pending = HCI_CON_HANDLE_INVALID;

void bt_link_policy_load(const char *when) {
    int rc = bt_settings_load(BT_SETTINGS_FILE, &s_settings);
    uint16_t policy = bt_settings_link_policy(&s_settings);
    char msg[160];
    if (rc < 0) {
        snprintf(msg, sizeof(msg), "Classic GAP: invalid %s (%s), using defaults (sniff enabled, policy 0x%04x)",
                 BT_SETTINGS_FILE, when, policy);
    } else {
        snprintf(msg, sizeof(msg), "Classic GAP: %s: disable_sniff=%s (link policy 0x%04x)",
                 when, s_settings.disable_sniff ? "true" : "false", policy);
    }
    log_msg(msg);
}

static bool host_linked(int i) {
    return g_hosts[i].connected && g_hosts[i].acl_handle != HCI_CON_HANDLE_INVALID;
}

static uint8_t host_bit(int idx) {
    return idx >= 0 && idx < MAX_HOST_CONNS ? (uint8_t)(1u << idx) : 0;
}

static void write_policy(hci_con_handle_t handle, uint16_t policy, const char *who) {
    uint8_t rc = hci_send_cmd(&hci_write_link_policy_settings, handle, policy);
    char msg[160];
    snprintf(msg, sizeof(msg), "Classic GAP: write link policy 0x%04x for %s handle=0x%04x (rc=0x%02x)",
             policy, who, handle, rc);
    log_msg(msg);
}

void bt_link_policy_send_if_pending(void) {
    if (!s_write_pending && !s_exit_sniff_pending && s_input_pending == HCI_CON_HANDLE_INVALID) return;
    if (!g_hci_inited || hci_get_state() != HCI_STATE_WORKING) return;
    if (!hci_can_send_command_packet_now()) return;

    /* Out of Sniff mode first: controllers may refuse the policy write (COMMAND_DISALLOWED)
     * while a link is in it */
    for (int i = 0; i < MAX_HOST_CONNS; i++) {
        uint8_t bit = host_bit(i);
        if (!(s_exit_sniff_pending & bit)) continue;
        s_exit_sniff_pending &= (uint8_t)~bit;
        if (!host_linked(i) || !(s_in_sniff & bit)) continue;
        uint8_t rc = gap_sniff_mode_exit(g_hosts[i].acl_handle);
        char msg[160];
        snprintf(msg, sizeof(msg), "Classic GAP: exit sniff mode for %s handle=0x%04x (rc=0x%02x)",
                 bd_addr_to_str(g_hosts[i].addr), g_hosts[i].acl_handle, rc);
        log_msg(msg);
        return;
    }
    for (int i = 0; i < MAX_HOST_CONNS; i++) {
        uint8_t bit = host_bit(i);
        if (!(s_write_pending & bit)) continue;
        s_write_pending &= (uint8_t)~bit;
        if (!host_linked(i)) continue;
        write_policy(g_hosts[i].acl_handle, bt_settings_link_policy(&s_settings), bd_addr_to_str(g_hosts[i].addr));
        return;
    }
    if (s_input_pending != HCI_CON_HANDLE_INVALID) {
        hci_con_handle_t handle = s_input_pending;
        s_input_pending = HCI_CON_HANDLE_INVALID;
        write_policy(handle, bt_settings_link_policy(NULL), "the Classic HID input");
    }
}

void bt_link_policy_controller_started(void) {
    s_write_pending = 0;
    s_exit_sniff_pending = 0;
    s_in_sniff = 0;
    s_input_pending = HCI_CON_HANDLE_INVALID;
    bt_link_policy_load("hci_working");
    gap_set_default_link_policy_settings(bt_settings_link_policy(&s_settings));
}

void bt_link_policy_reload(void) {
    bt_link_policy_load("reload");
    if (!g_hci_inited || hci_get_state() != HCI_STATE_WORKING) return;
    gap_set_default_link_policy_settings(bt_settings_link_policy(&s_settings));
    s_exit_sniff_pending = s_settings.disable_sniff ? s_in_sniff : 0;
    for (int i = 0; i < MAX_HOST_CONNS; i++) {
        if (host_linked(i)) s_write_pending |= host_bit(i);
    }
    bt_link_policy_send_if_pending();
}

void bt_link_policy_host_opened(int idx) {
    /* a new link has the default policy; with Sniff mode off it is written again, for a link set up
     * just before the setting changed. With Sniff mode on nothing is sent. */
    if (!s_settings.disable_sniff) return;
    s_write_pending |= host_bit(idx);
    s_exit_sniff_pending |= s_in_sniff & host_bit(idx);
    bt_link_policy_send_if_pending();
}

void bt_link_policy_host_closed(int idx) {
    uint8_t keep = (uint8_t)~host_bit(idx);
    s_write_pending &= keep;
    s_exit_sniff_pending &= keep;
    s_in_sniff &= keep;
}

void bt_link_policy_input_opened(hci_con_handle_t handle) {
    if (!s_settings.disable_sniff) return; /* it has the normal policy */
    s_input_pending = handle;
    bt_link_policy_send_if_pending();
}

void bt_link_policy_mode_changed(hci_con_handle_t handle, bool sniff) {
    if (handle == HCI_CON_HANDLE_INVALID) return;
    for (int i = 0; i < MAX_HOST_CONNS; i++) {
        if (g_hosts[i].acl_handle != handle) continue;
        uint8_t bit = host_bit(i);
        bool was_sniff = (s_in_sniff & bit) != 0;
        if (sniff) s_in_sniff |= bit;
        else s_in_sniff &= (uint8_t)~bit;
        if (!s_settings.disable_sniff || !g_hosts[i].connected) return;
        /* a host may ask for Sniff mode just before the policy is written: out again, then the
         * policy without it, which the controller may have refused before */
        if (sniff) s_exit_sniff_pending |= bit;
        else if (was_sniff) s_write_pending |= bit;
        bt_link_policy_send_if_pending();
        return;
    }
}
