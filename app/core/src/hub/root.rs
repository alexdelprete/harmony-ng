//! `hng hub root`: opens a Hub on the stock firmware for the install, over USB.
//!
//! Ported from `tools/root_hub_usb.py` (its steps 4 to 7). Before anything is written, the Hub's
//! status is read: only the stock firmware on a Hub skin (never a remote) with an active Wi-Fi
//! connection and a usable IP address is rooted. Three writes to the Hub's USB file service follow,
//! each as the Python tool sends it:
//!
//! 1. `/sys/dropbear`: a self-extracting payload, the shell script `root_bootstrap.sh` followed
//!    by the static MIPS Dropbear of `tools/bin` (`tools/bin/README.md`). The stock firmware
//!    runs it at boot once the trigger is armed: it installs this computer's public key,
//!    unpacks Dropbear to `/data` and starts it on port 22, for key logins only.
//! 2. `/tde/enable`: `1` arms that boot trigger (`/etc/tdeenable` on the persistent overlay).
//! 3. `/sys/reboot`: the Hub restarts; it usually drops off USB before it answers.
//!
//! Then [`wait_for_ssh`] waits on the network for the old system to go (two consecutive missed
//! probes) and for TCP port 22 to accept a connection (up to 90 s, longer than the Python tool's
//! 60 s).
//!
//! ## Contract scope left for the caller / later PRs
//!
//! - **LAN reachability (`lan_check`, M2.5):** [`root`] checks Wi-Fi connectivity and a usable
//!   IP address over USB (retrying for up to 10 s when the Hub says `connected` without an address
//!   yet, and accepting [`RootOptions::hub_ip`] like `--hub-ip`), but verifying that this computer
//!   can reach that address on the LAN stays with the caller.
//! - **SSH verification & host key pinning:** [`SshWait::Up`] only means TCP port 22 accepted a
//!   connection at that address. Logging in with the Ed25519 key, checking uptime, and pinning
//!   the host key (`NewHostKey::RecordLater` / `record_host_key`) stay with the caller.
//! - **Logitech firmware update check:** omitted here, as this crate does not talk to Logitech's
//!   update server.
//! - **Packaging note:** `DROPBEAR` embeds `tools/bin/dropbearmulti_mips` from outside the crate
//!   folder (`cargo package` / `cargo vendor` would need that file staged).

use std::time::{Duration, Instant};

use serde::Serialize;

use super::ssh_key::PublicKey;
use super::status::{self, System, Wifi};
use crate::net::{self, Host, NetError};
use crate::output::Output;
use crate::usb::client::{Client, Transport, WriteOptions};
use crate::usb::device::{self, Model};
use crate::usb::UsbError;

/// The Hub's SSH server, MIPS32 big-endian, static (`tools/bin/README.md`).
pub const DROPBEAR: &[u8] = include_bytes!("../../../../tools/bin/dropbearmulti_mips");

/// Its SHA-256, as `tools/bin/README.md` records it.
pub const DROPBEAR_SHA256: &str =
    "65c53c9534be562c0335138489ddd5712782898f1c93e85608f393dc4f54604f";

/// The bootstrap script, byte for byte the template of `tools/root_hub_usb.py`.
const BOOTSTRAP: &str = include_str!("root_bootstrap.sh");

/// Known touchscreen remote skins (`docs/APP_TOOLS_CONTRACTS.md`, 7.2.4, and `REMOTE_SKINS` in
/// `tools/harmony_firmware.py`). USB id `046D:C132` is shared between Hubs and remotes, so the skin
/// decides.
const REMOTE_SKINS: &[u32] = &[99, 100, 102, 105, 108, 111, 112, 116];

/// How long to re-read `/sys/wifi/connect` when the Hub says `connected` without an address yet.
const WIFI_ADDRESS_WAIT: Duration = Duration::from_secs(10);
const WIFI_ADDRESS_POLL: Duration = Duration::from_secs(1);

/// The Hub's SSH port.
pub const SSH_PORT: u16 = 22;

/// Options for [`root_over_usb`] and [`root`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RootOptions<'a> {
    /// Restart the Hub after arming the boot trigger (`false` for `--no-reboot`).
    pub restart: bool,
    /// Fallback IP address (like `--hub-ip`) used only when the Hub reports `connected` over USB
    /// without providing a usable address of its own.
    pub hub_ip: Option<&'a str>,
}

impl Default for RootOptions<'_> {
    fn default() -> Self {
        Self {
            restart: true,
            hub_ip: None,
        }
    }
}

/// The self-extracting payload for a key: the script, with the key and the offset of the
/// Dropbear binary in it, then the binary.
pub fn payload(key: &PublicKey) -> Vec<u8> {
    let script = BOOTSTRAP.replace("%PUBKEY%", key.line().trim());
    // the offset is eight digits, so the script's length does not depend on its value
    let length = script.replace("%OFFSET%", "00000000").len();
    let script = script.replace("%OFFSET%", &format!("{length:08}"));
    debug_assert_eq!(script.len(), length);
    let mut payload = script.into_bytes();
    payload.extend_from_slice(DROPBEAR);
    payload
}

/// Where the root is, for a progress display.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Stage {
    /// The payload is being written: bytes sent of the total.
    Staging { sent: usize, total: usize },
    /// The boot trigger is being armed.
    Arming,
    /// The restart was asked for.
    Restarting,
}

/// The result of `hng hub root`.
#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
pub struct Rooted {
    /// The model, by its USB product id.
    pub model: Model,
    /// The stock firmware version, as the Hub reported it.
    pub firmware: Option<String>,
    /// The Hub's usable Wi-Fi address (from USB or [`RootOptions::hub_ip`]), where SSH will be.
    pub address: String,
    /// The size of the payload written.
    pub payload_bytes: usize,
    /// Whether the restart was sent (it is not with `--no-reboot`).
    pub restarted: bool,
    /// How the wait for SSH ended, when it was waited for.
    #[serde(skip_serializing_if = "Option::is_none")]
    pub ssh: Option<SshWait>,
}

impl Output for Rooted {
    fn render_text(&self) -> String {
        let firmware = self.firmware.as_deref().unwrap_or("version unknown");
        let mut text = format!(
            "Rooted the {} (stock {firmware}): Dropbear staged ({} bytes) and the boot trigger \
             armed.",
            self.model.name(),
            self.payload_bytes
        );
        let login = format!("ssh -i <your private key> root@{}", self.address);
        if !self.restarted {
            text.push_str(
                "\nNot restarted: SSH starts at the Hub's next restart, as the stock system \
                 allows.",
            );
            return text;
        }
        match self.ssh {
            Some(SshWait::Up) => text.push_str(&format!(
                "\nTCP port {SSH_PORT} is accepting connections. Log in with: {login}"
            )),
            Some(SshWait::NeverWentDown) => text.push_str(&format!(
                "\nPort {SSH_PORT} stayed open, so the Hub did not appear to restart. Unplug \
                 and reconnect power to finish starting SSH, then try: {login}"
            )),
            Some(SshWait::NotUp) => text.push_str(&format!(
                "\nTCP port {SSH_PORT} at {} did not open in time. If the Hub did not restart, \
                 unplug it and plug it back in; else check its address in your router.",
                self.address
            )),
            None => text.push_str(&format!(
                "\nRestarting; in about a minute log in with: {login}"
            )),
        }
        text
    }
}

#[derive(Debug, thiserror::Error)]
pub enum RootError {
    /// Rooting is for the stock firmware.
    #[error("this Hub runs Harmony-NG: it was rooted already")]
    HarmonyNg,
    /// Neither system was recognised.
    #[error("the Hub's system was not recognised; only the stock firmware is rooted")]
    Unknown,
    /// A touchscreen remote skin was reported on the shared USB id.
    #[error("this device reports remote skin {skin}; only a stock Harmony Hub is rooted here")]
    WrongModel { skin: u32 },
    /// The Hub is not connected to Wi-Fi with a usable address.
    #[error(
        "the Hub is not connected to Wi-Fi with a usable IP address; connect it to Wi-Fi first \
         (or pass --hub-ip if it reports connected without an address) so SSH is reachable after \
         rooting"
    )]
    NoWifi,
    /// The Hub said no to the payload or the boot trigger.
    #[error("the Hub refused {what} ({source}); nothing after it was sent")]
    Refused {
        what: &'static str,
        source: UsbError,
    },
    /// The payload and trigger are already written, so the Hub only needs a manual restart.
    #[error(
        "the Hub refused the restart ({source}), but Dropbear is staged and the boot trigger is \
         already armed; restart the Hub manually (for example by unplugging it) so SSH starts on \
         the next boot"
    )]
    RestartRefused { source: UsbError },
    #[error(transparent)]
    Usb(#[from] UsbError),
}

fn usable_address(addr: Option<&str>) -> Option<String> {
    addr.map(str::trim)
        .filter(|s| !s.is_empty() && *s != "0.0.0.0")
        .map(str::to_owned)
}

fn is_wifi_connected(wifi: &Wifi) -> bool {
    wifi.state.eq_ignore_ascii_case("connected")
}

/// Opens the first Hub on USB and roots it.
pub fn root_over_usb(
    key: &PublicKey,
    options: RootOptions<'_>,
    progress: &mut dyn FnMut(Stage),
) -> Result<Rooted, RootError> {
    let opened = device::open_hub()?;
    root(
        opened.model,
        &mut Client::new(opened.transport),
        key,
        options,
        progress,
    )
}

/// Roots a Hub through a client: checks stock Hub + Wi-Fi, then stages, arms and restarts.
pub fn root<T: Transport>(
    model: Model,
    client: &mut Client<T>,
    key: &PublicKey,
    options: RootOptions<'_>,
    progress: &mut dyn FnMut(Stage),
) -> Result<Rooted, RootError> {
    root_with_wifi_wait(
        model,
        client,
        key,
        options,
        WIFI_ADDRESS_WAIT,
        WIFI_ADDRESS_POLL,
        progress,
    )
}

fn root_with_wifi_wait<T: Transport>(
    model: Model,
    client: &mut Client<T>,
    key: &PublicKey,
    options: RootOptions<'_>,
    wifi_wait: Duration,
    wifi_poll: Duration,
    progress: &mut dyn FnMut(Stage),
) -> Result<Rooted, RootError> {
    let mut before = status::read(model, client)?;
    let firmware = match before.system {
        System::Stock { version, skin } => {
            if let Some(skin) = skin.filter(|s| REMOTE_SKINS.contains(s)) {
                return Err(RootError::WrongModel { skin });
            }
            version
        }
        System::HarmonyNg => return Err(RootError::HarmonyNg),
        System::Unknown => return Err(RootError::Unknown),
    };

    let deadline = Instant::now() + wifi_wait;
    while before
        .wifi
        .as_ref()
        .is_some_and(|w| is_wifi_connected(w) && usable_address(w.address.as_deref()).is_none())
        && Instant::now() < deadline
    {
        if !wifi_poll.is_zero() {
            std::thread::sleep(wifi_poll);
        }
        let next = status::read(model, client)?;
        if next.wifi.is_some() {
            before.wifi = next.wifi;
        }
    }

    let address = match before.wifi.as_ref() {
        Some(wifi) if is_wifi_connected(wifi) => usable_address(wifi.address.as_deref())
            .or_else(|| usable_address(options.hub_ip))
            .ok_or(RootError::NoWifi)?,
        _ => return Err(RootError::NoWifi),
    };

    let refused = |what| {
        move |error| match error {
            source @ UsbError::Refused { .. } => RootError::Refused { what, source },
            other => RootError::Usb(other),
        }
    };

    let payload = payload(key);
    client
        .write_file_with_progress(
            "/sys/dropbear",
            &payload,
            WriteOptions::default(),
            &mut |sent, total| progress(Stage::Staging { sent, total }),
        )
        .map_err(refused("the Dropbear payload"))?;

    progress(Stage::Arming);
    client
        .write_file("/tde/enable", b"1", WriteOptions::default())
        .map_err(refused("the boot trigger"))?;

    if options.restart {
        progress(Stage::Restarting);
        match client.write_file("/sys/reboot", b"reboot", WriteOptions::default()) {
            // the Hub restarts at once and often drops off USB before it answers
            Ok(()) => {}
            Err(source @ UsbError::Refused { .. }) => {
                return Err(RootError::RestartRefused { source })
            }
            Err(_) => {}
        }
    }
    Ok(Rooted {
        model,
        firmware,
        address,
        payload_bytes: payload.len(),
        restarted: options.restart,
        ssh: None,
    })
}

/// How the wait for TCP port 22 after the restart ended.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize)]
#[serde(rename_all = "snake_case")]
pub enum SshWait {
    /// The old system went and TCP port 22 accepted a connection (key login and host key check
    /// are done separately by the caller).
    Up,
    /// The port stayed open: the Hub did not restart.
    NeverWentDown,
    /// The port did not open in time.
    NotUp,
}

/// Waits for a restarting Hub's TCP port 22: first for the old system to go (two consecutive
/// missed probes; one lost probe is not a restart), then up to 90 s for the port to open
/// (longer than the Python tool's 60 s).
pub fn wait_for_ssh(host: &Host) -> Result<SshWait, NetError> {
    let mut probe = || match net::port_open(host, SSH_PORT, Duration::from_secs(1)) {
        Ok(open) => Ok(open),
        // treat a transient name-lookup failure during reboot as a missed probe
        Err(NetError::Resolve { .. }) => Ok(false),
        Err(other) => Err(other),
    };
    wait_with(
        &mut probe,
        Duration::from_secs(20),
        Duration::from_secs(90),
        Duration::from_secs(1),
    )
}

fn wait_with(
    probe: &mut dyn FnMut() -> Result<bool, NetError>,
    down_within: Duration,
    up_within: Duration,
    poll: Duration,
) -> Result<SshWait, NetError> {
    let down_by = Instant::now() + down_within;
    let mut misses = 0;
    while misses < 2 {
        if Instant::now() >= down_by {
            return Ok(SshWait::NeverWentDown);
        }
        misses = if probe()? { 0 } else { misses + 1 };
        if misses < 2 && !poll.is_zero() {
            std::thread::sleep(poll);
        }
    }
    let up_by = Instant::now() + up_within;
    while Instant::now() < up_by {
        if probe()? {
            return Ok(SshWait::Up);
        }
        if !poll.is_zero() {
            std::thread::sleep(poll);
        }
    }
    Ok(SshWait::NotUp)
}

#[cfg(test)]
fn dropbear_sha256() -> String {
    use sha2::{Digest as _, Sha256};
    Sha256::digest(DROPBEAR)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::usb::client::fake::FakeHub;
    use crate::usb::client::Timeouts;

    const KEY: &str = "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIJr3EJv7cOgxZ+2D/HY7dUPctdxEq8MHt8E9mWNCqJ6K harmony-hub-owner";

    fn key() -> PublicKey {
        PublicKey::parse(KEY).unwrap()
    }

    #[test]
    fn the_bootstrap_is_the_python_tools_template() {
        let python = std::fs::read_to_string(concat!(
            env!("CARGO_MANIFEST_DIR"),
            "/../../tools/root_hub_usb.py"
        ))
        .unwrap()
        .replace("\r\n", "\n");
        let start = python
            .find("BOOTSTRAP_SCRIPT_TEMPLATE = b\"\"\"")
            .expect("the template in root_hub_usb.py")
            + "BOOTSTRAP_SCRIPT_TEMPLATE = b\"\"\"".len();
        let end = start + python[start..].find("\"\"\"").unwrap();
        assert_eq!(BOOTSTRAP, &python[start..end]);
        assert!(
            !BOOTSTRAP.contains('\r'),
            "a CR would break the script on the Hub"
        );
    }

    #[test]
    fn the_bundled_dropbear_is_the_one_recorded() {
        assert_eq!(dropbear_sha256(), DROPBEAR_SHA256);
        assert_eq!(DROPBEAR.len(), 303_628);
        let readme = std::fs::read_to_string(concat!(
            env!("CARGO_MANIFEST_DIR"),
            "/../../tools/bin/README.md"
        ))
        .unwrap();
        assert!(readme.contains(DROPBEAR_SHA256));
    }

    #[test]
    fn the_payload_has_the_key_and_the_binary_at_its_offset() {
        let payload = payload(&key());
        let script_len = payload.len() - DROPBEAR.len();
        assert_eq!(&payload[script_len..], DROPBEAR);
        let script = std::str::from_utf8(&payload[..script_len]).unwrap();
        assert!(script.starts_with("#!/bin/sh\n"));
        assert!(script.contains(&format!("\n{KEY}\nEOF\n")));
        assert!(script.contains(&format!("f:seek(\"set\",{script_len:08})")));
        assert!(!script.contains('%'), "no placeholder is left");
    }

    fn stock_hub() -> FakeHub {
        let mut hub = FakeHub::with_file(
            "/sys/wifi/connect",
            b"ssid,Home\nconnect_status,connected\nip_address,192.168.1.21\n",
        );
        hub.files.insert(
            "/sys/sysinfo".into(),
            b"fw_ver,4.15.330\0skin,106\0\0".to_vec(),
        );
        hub
    }

    fn quick() -> Timeouts {
        Timeouts {
            open_and_read: Duration::from_millis(50),
            close: Duration::from_millis(50),
            drain: Duration::from_millis(5),
        }
    }

    #[test]
    fn a_stock_hub_gets_the_payload_the_trigger_and_the_restart() {
        let mut client = Client::with_timeouts(stock_hub(), quick());
        let mut stages = Vec::new();
        let rooted = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |s| stages.push(s),
        )
        .unwrap();
        let hub = client.transport_ref();
        assert_eq!(hub.written.get("/sys/dropbear"), Some(&payload(&key())));
        assert_eq!(
            hub.written.get("/tde/enable").map(Vec::as_slice),
            Some(&b"1"[..])
        );
        assert_eq!(
            hub.written.get("/sys/reboot").map(Vec::as_slice),
            Some(&b"reboot"[..])
        );
        // every burst count as a word, as the Python tool sends them
        assert!(hub.count_types.iter().all(|&t| t == 0x02));
        assert!(rooted.restarted);
        assert_eq!(rooted.firmware.as_deref(), Some("4.15.330"));
        assert_eq!(rooted.address, "192.168.1.21");
        assert_eq!(rooted.payload_bytes, payload(&key()).len());
        assert!(matches!(stages.first(), Some(Stage::Staging { .. })));
        assert_eq!(
            stages.last(),
            Some(&Stage::Restarting),
            "staging, arming, then the restart"
        );
        assert!(stages.contains(&Stage::Arming));
    }

    #[test]
    fn without_restart_nothing_is_sent_to_sys_reboot() {
        let mut client = Client::with_timeouts(stock_hub(), quick());
        let rooted = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions {
                restart: false,
                hub_ip: None,
            },
            &mut |_| {},
        )
        .unwrap();
        assert!(!rooted.restarted);
        assert!(!client.transport_ref().written.contains_key("/sys/reboot"));
    }

    #[test]
    fn a_harmony_ng_hub_is_not_touched() {
        let hub = FakeHub::with_file("/sys/wifi/connect", b"firmware,harmony-ng\n");
        let mut client = Client::with_timeouts(hub, quick());
        let err = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(err, RootError::HarmonyNg));
        assert_eq!(crate::error::Error::from(err).exit_code(), 9);
        assert!(client.transport_ref().written.is_empty());
    }

    #[test]
    fn an_unrecognised_system_is_not_touched() {
        let hub = FakeHub::default();
        let mut client = Client::with_timeouts(hub, quick());
        let err = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(err, RootError::Unknown));
        assert!(client.transport_ref().written.is_empty());
    }

    #[test]
    fn a_remote_skin_is_refused_before_any_write() {
        for skin in [99u32, 100, 102, 105, 108, 111, 112, 116] {
            let mut hub = stock_hub();
            hub.files.insert(
                "/sys/sysinfo".into(),
                format!("fw_ver,4.15.330\0skin,{skin}\0\0").into_bytes(),
            );
            let mut client = Client::with_timeouts(hub, quick());
            let err = root(
                Model::HubPro,
                &mut client,
                &key(),
                RootOptions::default(),
                &mut |_| {},
            )
            .unwrap_err();
            assert!(
                matches!(err, RootError::WrongModel { skin: s } if s == skin),
                "expected WrongModel for skin {skin}, got {err:?}"
            );
            assert!(
                client.transport_ref().written.is_empty(),
                "skin {skin} must not receive any writes"
            );
        }

        for skin_text in ["97", "106", "115", "0x61", "0x6a", "0x73"] {
            let mut hub = stock_hub();
            hub.files.insert(
                "/sys/sysinfo".into(),
                format!("fw_ver,4.15.330\0skin,{skin_text}\0\0").into_bytes(),
            );
            let mut client = Client::with_timeouts(hub, quick());
            let rooted = root(
                Model::Hub,
                &mut client,
                &key(),
                RootOptions {
                    restart: false,
                    hub_ip: None,
                },
                &mut |_| {},
            )
            .expect("Hub skin must be accepted");
            assert_eq!(rooted.address, "192.168.1.21");
        }
    }

    #[test]
    fn a_hub_without_wifi_is_not_rooted() {
        for wifi in [
            Some(&b"ssid,Home\nconnect_status,disconnected\nip_address,192.168.1.21\n"[..]),
            Some(&b"ssid,Home\nconnect_status,connected\nip_address,0.0.0.0\n"[..]),
            None,
        ] {
            let mut hub = FakeHub::with_file("/sys/sysinfo", b"fw_ver,4.15.330\0skin,106\0\0");
            if let Some(bytes) = wifi {
                hub.files.insert("/sys/wifi/connect".into(), bytes.to_vec());
            }
            let mut client = Client::with_timeouts(hub, quick());
            let err = root_with_wifi_wait(
                Model::Hub,
                &mut client,
                &key(),
                RootOptions::default(),
                Duration::ZERO,
                Duration::ZERO,
                &mut |_| {},
            )
            .unwrap_err();
            assert!(matches!(err, RootError::NoWifi));
            assert!(client.transport_ref().written.is_empty());
        }
    }

    #[test]
    fn a_connected_hub_gets_retries_for_its_address_and_accepts_hub_ip() {
        // Delayed IP arrives on the second read of /sys/wifi/connect.
        let mut hub = FakeHub::with_file(
            "/sys/wifi/connect",
            b"ssid,Home\nconnect_status,connected\nip_address,0.0.0.0\n",
        );
        hub.files.insert(
            "/sys/sysinfo".into(),
            b"fw_ver,4.15.330\0skin,106\0\0".to_vec(),
        );
        let mut reads = 0usize;
        hub.on_read = Some(Box::new(move |path, files| {
            if path == "/sys/wifi/connect" {
                reads += 1;
                if reads >= 2 {
                    files.insert(
                        "/sys/wifi/connect".into(),
                        b"ssid,Home\nconnect_status,connected\nip_address,192.168.1.44\n".to_vec(),
                    );
                }
            }
        }));
        let mut client = Client::with_timeouts(hub, quick());
        let rooted = root_with_wifi_wait(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            Duration::from_millis(200),
            Duration::from_millis(1),
            &mut |_| {},
        )
        .unwrap();
        assert_eq!(rooted.address, "192.168.1.44");

        // Connected without IP accepts --hub-ip fallback.
        let mut hub = stock_hub();
        hub.files.insert(
            "/sys/wifi/connect".into(),
            b"ssid,Home\nconnect_status,connected\nip_address,0.0.0.0\n".to_vec(),
        );
        let mut client = Client::with_timeouts(hub, quick());
        let rooted = root_with_wifi_wait(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions {
                restart: false,
                hub_ip: Some("192.168.1.50"),
            },
            Duration::ZERO,
            Duration::ZERO,
            &mut |_| {},
        )
        .unwrap();
        assert_eq!(rooted.address, "192.168.1.50");

        // Disconnected still refuses even if --hub-ip was given.
        let mut hub = stock_hub();
        hub.files.insert(
            "/sys/wifi/connect".into(),
            b"ssid,Home\nconnect_status,disconnected\n".to_vec(),
        );
        let mut client = Client::with_timeouts(hub, quick());
        let err = root_with_wifi_wait(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions {
                restart: false,
                hub_ip: Some("192.168.1.50"),
            },
            Duration::ZERO,
            Duration::ZERO,
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(err, RootError::NoWifi));
        assert!(client.transport_ref().written.is_empty());
    }

    #[test]
    fn a_refused_payload_stops_before_the_trigger_and_the_restart() {
        let mut hub = stock_hub();
        hub.refuse.insert(0x03, 0x09);
        let mut client = Client::with_timeouts(hub, quick());
        let error = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(
            error,
            RootError::Refused {
                what: "the Dropbear payload",
                ..
            }
        ));
        let hub = client.transport_ref();
        assert!(!hub.written.contains_key("/tde/enable"));
        assert!(!hub.written.contains_key("/sys/reboot"));
    }

    #[test]
    fn a_cut_payload_stops_before_the_trigger_and_the_restart() {
        let mut hub = stock_hub();
        hub.ack_bursts = Some(1);
        let mut client = Client::with_timeouts(hub, quick());
        let err = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(err, RootError::Usb(_)));
        let hub = client.transport_ref();
        assert!(!hub.written.contains_key("/tde/enable"));
        assert!(!hub.written.contains_key("/sys/reboot"));
    }

    #[test]
    fn a_refused_trigger_stops_before_the_restart() {
        // Refuse OPEN (command 0x01) once the Dropbear payload has been written.
        struct RefuseAfterPayload {
            inner: FakeHub,
        }
        impl Transport for RefuseAfterPayload {
            fn write_report(&mut self, report: &crate::usb::frame::Report) -> Result<(), UsbError> {
                if self.inner.written.contains_key("/sys/dropbear") {
                    self.inner.refuse.insert(0x01, 0x09);
                }
                self.inner.write_report(report)
            }
            fn read_report(
                &mut self,
                timeout: Duration,
            ) -> Result<Option<crate::usb::frame::Report>, UsbError> {
                self.inner.read_report(timeout)
            }
        }
        let mut client = Client::with_timeouts(RefuseAfterPayload { inner: stock_hub() }, quick());
        let err = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(
            err,
            RootError::Refused {
                what: "the boot trigger",
                ..
            }
        ));
        let inner = &client.transport_ref().inner;
        assert!(inner.written.contains_key("/sys/dropbear"));
        assert!(!inner.written.contains_key("/tde/enable"));
        assert!(!inner.written.contains_key("/sys/reboot"));
    }

    #[test]
    fn a_refused_restart_reports_that_the_hub_is_already_armed() {
        struct RefuseRestart {
            inner: FakeHub,
        }
        impl Transport for RefuseRestart {
            fn write_report(&mut self, report: &crate::usb::frame::Report) -> Result<(), UsbError> {
                if self.inner.written.contains_key("/tde/enable") {
                    self.inner.refuse.insert(0x03, 0x09);
                }
                self.inner.write_report(report)
            }
            fn read_report(
                &mut self,
                timeout: Duration,
            ) -> Result<Option<crate::usb::frame::Report>, UsbError> {
                self.inner.read_report(timeout)
            }
        }
        let mut client = Client::with_timeouts(RefuseRestart { inner: stock_hub() }, quick());
        let err = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(matches!(err, RootError::RestartRefused { .. }));
        let msg = err.to_string();
        assert!(msg.contains("already armed"), "got: {msg}");
        assert!(msg.contains("manually"), "got: {msg}");
        let inner = &client.transport_ref().inner;
        assert!(inner.written.contains_key("/sys/dropbear"));
        assert!(inner.written.contains_key("/tde/enable"));
    }

    #[test]
    fn a_silent_restart_still_succeeds() {
        struct SilentRestart {
            inner: FakeHub,
        }
        impl Transport for SilentRestart {
            fn write_report(&mut self, report: &crate::usb::frame::Report) -> Result<(), UsbError> {
                if self.inner.written.contains_key("/tde/enable") {
                    return Ok(());
                }
                self.inner.write_report(report)
            }
            fn read_report(
                &mut self,
                timeout: Duration,
            ) -> Result<Option<crate::usb::frame::Report>, UsbError> {
                if self.inner.written.contains_key("/tde/enable") {
                    return Ok(None);
                }
                self.inner.read_report(timeout)
            }
        }
        let mut client = Client::with_timeouts(SilentRestart { inner: stock_hub() }, quick());
        let rooted = root(
            Model::Hub,
            &mut client,
            &key(),
            RootOptions::default(),
            &mut |_| {},
        )
        .unwrap();
        assert!(rooted.restarted);
        assert_eq!(rooted.address, "192.168.1.21");
    }

    #[test]
    fn the_wait_needs_two_misses_then_an_open_port() {
        let ms = Duration::from_millis;
        // open, open, closed, closed (down), closed, open (up)
        let mut answers = vec![true, true, false, false, false, true].into_iter();
        let mut probe = || Ok(answers.next().unwrap_or(true));
        assert_eq!(
            wait_with(&mut probe, ms(500), ms(500), ms(0)).unwrap(),
            SshWait::Up
        );

        let mut probe = || Ok(true);
        assert_eq!(
            wait_with(&mut probe, ms(20), ms(20), ms(1)).unwrap(),
            SshWait::NeverWentDown
        );

        let mut probe = || Ok(false);
        assert_eq!(
            wait_with(&mut probe, ms(20), ms(20), ms(1)).unwrap(),
            SshWait::NotUp
        );
    }

    #[test]
    fn a_single_missed_probe_does_not_count_as_a_reboot() {
        let ms = Duration::from_millis;
        let mut answers = vec![true, false, true, true, true].into_iter();
        let mut probe = || Ok(answers.next().unwrap_or(true));
        assert_eq!(
            wait_with(&mut probe, ms(20), ms(200), ms(1)).unwrap(),
            SshWait::NeverWentDown
        );
    }

    #[test]
    fn render_text_reports_failed_ssh_waits_honestly() {
        let base = |restarted, ssh| Rooted {
            model: Model::Hub,
            firmware: Some("4.15.330".into()),
            address: "192.168.1.21".into(),
            payload_bytes: 304_000,
            restarted,
            ssh,
        };
        assert!(base(true, Some(SshWait::Up))
            .render_text()
            .contains("accepting connections"));
        let never = base(true, Some(SshWait::NeverWentDown)).render_text();
        assert!(never.contains("did not appear to restart"));
        assert!(!never.contains("in about a minute"));
        let not_up = base(true, Some(SshWait::NotUp)).render_text();
        assert!(not_up.contains("did not open in time"));
        assert!(!not_up.contains("The Hub restarted"));
        assert!(not_up.contains("If the Hub did not restart"));
        assert!(!not_up.contains("in about a minute"));
        assert!(base(true, None).render_text().contains("in about a minute"));
        assert!(base(false, None).render_text().contains("Not restarted"));
    }
}
