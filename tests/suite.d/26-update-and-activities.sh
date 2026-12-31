# Update, reboot and USB stick scripts, co-simulation, activities with Bluetooth links, boot scripts, time zones and stock icons
# (split from 26-unit-tests-b.sh; the suite sources this file)

# 4d. safe_reboot.sh in a host sandbox (supervisor loops stopped before reboot -f)
python3 "$SCRIPT_DIR/test_safe_reboot.py"
# update.sh apply in a host sandbox (a failed copy changes no installed file and no version)
python3 "$SCRIPT_DIR/test_update_apply.py"
# cut at each copy and each rename: the Hub starts with all old or all new programs (finish_install.sh)
python3 "$SCRIPT_DIR/test_update_switch.py"
python3 "$SCRIPT_DIR/test_update_kernel6.py"
# usb_boot.sh (the systems on a USB stick U-Boot-NG boots) and /api/usb-boot in a host sandbox
python3 "$SCRIPT_DIR/test_usb_boot.py"
# usb_root.sh's factory reset of a stick system, again after a cut at each step
python3 "$SCRIPT_DIR/test_usb_root_reset.py"
# update.sh stick-convert: the old data-on-stick mode made a U-Boot-NG stick system
python3 "$SCRIPT_DIR/test_stick_convert.py"
# tools/install_usb_boot.py against a fake Hub: install, --update, --replace, names, bundle layout
python3 "$SCRIPT_DIR/test_install_usb_boot.py"
python3 "$SCRIPT_DIR/test_update_platform_guard.py"
python3 "$SCRIPT_DIR/test_update_time64_crossing.py"

# 5. Run Hub & Remote Full Co-Simulation
python3 "$SCRIPT_DIR/test_bt_connect_commands.py"
echo "[-] Launching Full Hub & Remote Co-Simulation..."
python3 "$SCRIPT_DIR/test_config_unreadable.py"
python3 "$SCRIPT_DIR/test_co_simulation.py"


# 5a. Bluetooth links around activity power on and off (orchestrator, daemon in --dry-run)
python3 "$SCRIPT_DIR/test_activity_test_sequence.py"
python3 "$SCRIPT_DIR/test_bt_power_link.py"
# A sequence step that holds its key ("hold"), released before the next step
python3 "$SCRIPT_DIR/test_step_hold.py"
python3 "$SCRIPT_DIR/test_activity_queue.py"
# Every switch the daemon begins is counted for hub_rf (a remote's key layer ends with it)
python3 "$SCRIPT_DIR/test_activity_switches.py"
python3 "$SCRIPT_DIR/test_activity_restore.py"
python3 "$SCRIPT_DIR/test_activity_switch_timing.py"
python3 "$SCRIPT_DIR/test_activity_save_match.py"
python3 "$SCRIPT_DIR/test_config_cache_race.py"
python3 "$SCRIPT_DIR/test_config_safe_writes.py"
python3 "$SCRIPT_DIR/test_update_repo_setting.py"

# Hub boot scripts in a host sandbox (reboot counter, emergency recovery mode)
python3 "$SCRIPT_DIR/test_hub_boot_counter.py"
python3 "$SCRIPT_DIR/test_harmony_i2s_dma_uaf.py"

# Time zones: IANA name to POSIX text and the remote's prefix; stock icon ids in a device list frame
build_test -Wall -O2 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_timezone_db" "$SCRIPT_DIR/test_timezone_db.c" && "$BUILD_DIR/test_timezone_db"
build_test -Wall -O2 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_device_icons" "$SCRIPT_DIR/test_device_icons.c" "$REPO_ROOT/payload/source/remote_stock_icons.c" && "$BUILD_DIR/test_device_icons"
# The front light's night window: HH:MM and windows over midnight (hub_led.h)
build_test -Wall -Wextra -O2 -I"$REPO_ROOT/payload/source" -o "$BUILD_DIR/test_hub_led_night" "$SCRIPT_DIR/test_hub_led_night.c" && "$BUILD_DIR/test_hub_led_night"
