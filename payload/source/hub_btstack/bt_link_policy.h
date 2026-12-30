#ifndef BT_LINK_POLICY_H
#define BT_LINK_POLICY_H

/* The link policy of the Classic Bluetooth links: whether they may enter Sniff mode
 * (bt_settings.json, docs/API.md 6.11). Runs on the BTstack thread. */

#include "bt_state.h"

/* Reads the settings; when: for the log */
void bt_link_policy_load(const char *when);
/* The controller (re)started: no link is left; reads the settings and sets the default policy */
void bt_link_policy_controller_started(void);
/* The settings changed: applies them to new links and to the connected hosts */
void bt_link_policy_reload(void);
/* Sends one waiting command when the controller takes one; called at every event */
void bt_link_policy_send_if_pending(void);
/* Host slot idx (g_hosts) connected, or its link ended */
void bt_link_policy_host_opened(int idx);
void bt_link_policy_host_closed(int idx);
/* The Classic HID input's remote connected: the setting is for hosts, so it may use Sniff mode */
void bt_link_policy_input_opened(hci_con_handle_t handle);
/* HCI_EVENT_MODE_CHANGE with status success; sniff: the link is in Sniff mode now */
void bt_link_policy_mode_changed(hci_con_handle_t handle, bool sniff);

#endif /* BT_LINK_POLICY_H */
