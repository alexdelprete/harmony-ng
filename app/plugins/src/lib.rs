//! The plugin library of the Harmony-NG apps: the setup app on a computer and the phone app use
//! this crate, so both offer the same plugins, check them the same way and say the same things.
//! The spec is `docs/PLUGIN_LIBRARY.md` of the harmony-ng-apps repository.
//!
//! - [`api`]: the Hub's REST calls (`docs/PLUGINS.md`) and how to read their answers. Each app
//!   sends them with its own HTTP client; this crate has no network code.
//! - [`library`] / [`release_library`]: the Hub's marketplace (official signed catalog first for
//!   Matter and Apple TV), then what the Hub has that no catalog lists, merged by id.
//!   [`Entry::state`] says what can be done with each.
//! - [`fits`]: the free-space check before an install.
//! - [`text`]: every sentence the plugin screens show.
//!
//! A plugin runs as root, so the Hub installs none while its sign-in is off, and with it on only
//! for an admin session.

use std::cmp::Ordering;

use serde::Deserialize;

pub mod api;
pub mod devices;
pub mod matter;
pub mod pair;
pub mod resources;
pub mod text;

/// What the Hub keeps free on `/data` beyond a plugin's files (`PLUGIN_FLASH_RESERVE`).
pub const RESERVE: u64 = 256 * 1024;

/// The caller's standing on the Hub (`GET /api/auth/me`).
#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub struct Auth {
    pub auth_enabled: bool,
    pub authenticated: bool,
    #[serde(default)]
    pub username: Option<String>,
    #[serde(default)]
    pub role: Option<String>,
}

/// A plugin the Hub has (`GET /api/plugins`).
#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub struct Installed {
    pub id: String,
    pub name: String,
    pub version: String,
    #[serde(default)]
    pub description: Option<String>,
    #[serde(default)]
    pub enabled: bool,
    #[serde(default)]
    pub running: bool,
    /// `false`: built for another platform; the Hub does not start it.
    #[serde(default = "yes")]
    pub compatible: bool,
    /// What a Hub device of this plugin holds (copied from its manifest).
    #[serde(default)]
    pub device_definition: Option<pair::DeviceDefinition>,
    /// The parts of its manifest the apps read.
    #[serde(default)]
    pub manifest: Option<Manifest>,
}

/// Direction of control. Legacy catalogs and manifests describe devices.
/// A device plugin can have "remote" in its name (for example PS5 Remote Play).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Kind {
    #[default]
    Device,
    Remote,
}

/// The PS3 Blu-ray remote is an input even when a Hub omits its metadata.
pub const PS3_BD_REMOTE_ID: &str = "ps3-bd-remote";
/// The console itself, driven over the Hub's Bluetooth.
pub const PS3_OUTPUT_ID: &str = "ps3";

/// The parts of a plugin's manifest the apps read.
#[derive(Debug, Clone, Default, PartialEq, Eq, Deserialize)]
pub struct Manifest {
    /// Hub check of the recorded release URL for a fork pin. Older Hubs omit it.
    #[serde(default)]
    pub fork_source: Option<bool>,
    /// The same for the signed official catalog.
    #[serde(default)]
    pub official_source: Option<bool>,
    #[serde(default)]
    pub kind: Kind,
    #[serde(default)]
    pub pairing: Option<pair::PairSpec>,
    /// Where the plugin is published, which tells two plugins of one id apart.
    #[serde(default)]
    pub homepage: Option<String>,
    #[serde(default)]
    pub author: Option<String>,
    /// A device the Hub drives on its own Bluetooth, such as a PlayStation 3.
    #[serde(default)]
    pub output_definition: Option<Output>,
}

/// The part of an output plugin the apps read: how to pair the Hub with the device.
#[derive(Debug, Clone, Default, PartialEq, Eq, Deserialize)]
pub struct Output {
    #[serde(default)]
    pub pairing_hint: Option<String>,
}

impl Installed {
    /// How to pair the Hub with the device of an output plugin. It has no address or code to type.
    pub fn output_hint(&self) -> Option<&str> {
        let hint = self.manifest.as_ref()?.output_definition.as_ref()?;
        hint.pairing_hint
            .as_deref()
            .map(str::trim)
            .filter(|h| !h.is_empty() && h.len() <= 512 && !h.chars().any(char::is_control))
    }

    /// Its pairing, when it has one the apps can run.
    pub fn pairing(&self) -> Option<&pair::PairSpec> {
        self.manifest
            .as_ref()?
            .pairing
            .as_ref()
            .filter(|p| p.supported && p.kind != pair::PairKind::Unknown)
    }
}

pub(crate) fn yes() -> bool {
    true
}

/// The Hub's plugin storage.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
pub struct Storage {
    pub free_bytes: u64,
    pub total_bytes: u64,
}

/// What the Hub has.
#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub struct OnHub {
    /// Volatile planning data never participates in plugin identity or write plans.
    #[serde(skip)]
    pub resources: resources::Resources,
    /// Reported by fork firmware. Older Hubs do not advertise these capabilities.
    #[serde(default)]
    pub platform: Option<String>,
    #[serde(default)]
    pub ipv6_available: bool,
    #[serde(deserialize_with = "installed_plugins")]
    pub plugins: Vec<Installed>,
    /// Plugin ids an older firmware carries a copy of, including removed ones. Newer
    /// firmware ships no plugins and leaves this out: they come from the catalog.
    #[serde(default)]
    pub bundled: Vec<String>,
    #[serde(default)]
    pub storage: Option<Storage>,
}

// Catalog merging coalesces offers by ID. Reject ambiguous *installed*
// identities before a row, removal or update plan can be produced.
fn installed_plugins<'de, D: serde::Deserializer<'de>>(
    input: D,
) -> Result<Vec<Installed>, D::Error> {
    let plugins = Vec::<Installed>::deserialize(input)?;
    let mut ids = std::collections::HashSet::with_capacity(plugins.len());
    for plugin in &plugins {
        if plugin.id.trim().is_empty() || !ids.insert(plugin.id.as_str()) {
            return Err(serde::de::Error::custom(
                "Missing or duplicate installed plugin ID",
            ));
        }
    }
    Ok(plugins)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum BundledAction {
    /// Put back the copy in an older firmware.
    Restore,
    /// Turn on the copy already installed, wherever it came from.
    Enable,
}

impl OnHub {
    pub fn bundled_action(&self, id: &str) -> Option<BundledAction> {
        let bundled = self.bundled.iter().any(|s| s == id);
        match self.plugins.iter().find(|p| p.id == id) {
            None if bundled => Some(BundledAction::Restore),
            // A catalog install can be stopped too, on firmware without a copy of its own.
            Some(p)
                if (bundled || id == PS3_BD_REMOTE_ID)
                    && p.compatible
                    && (!p.enabled || !p.running) =>
            {
                Some(BundledAction::Enable)
            }
            _ => None,
        }
    }

    pub fn active(&self, id: &str) -> bool {
        self.plugins
            .iter()
            .any(|p| p.id == id && p.enabled && p.running && p.compatible)
    }
}

/// How a plugin pairs with something outside the Hub, for the help shown after its install.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum Pairing {
    /// A Matter bridge: Apple Home, Google Home ([`matter`]: its codes, the QR code, the homes).
    Matter,
}

/// Where an offer comes from.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Source {
    /// The Hub's marketplace (a non-official repository).
    #[default]
    Hub,
    /// The official catalog, its signature checked by the Hub.
    Official,
}

/// A plugin that can be installed.
#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
pub struct Offer {
    pub id: String,
    #[serde(default)]
    pub kind: Kind,
    pub name: String,
    pub version: String,
    #[serde(default)]
    pub description: String,
    pub download_url: String,
    pub sha256: String,
    /// The Hub can run it (its platform and version); the marketplace says.
    #[serde(default = "yes")]
    pub compatible: bool,
    #[serde(default)]
    pub incompatible_reason: Option<String>,
    /// The files' size once unpacked, for [`fits`].
    #[serde(default)]
    pub unpacked_bytes: Option<u64>,
    #[serde(default)]
    pub pairing: Option<Pairing>,
    /// Where it is published (the catalog entry's `homepage`), compared with the installed
    /// plugin's manifest by [`same_source`].
    #[serde(default)]
    pub homepage: Option<String>,
    #[serde(default)]
    pub author: Option<String>,
    #[serde(skip)]
    pub source: Source,
}

/// Plugins that may only be installed or updated from the signed official catalog.
const RESERVED_OFFICIAL: [&str; 2] = [matter::MATTER_ID, "apple-tv"];

/// Compares two versions part by part (`0.10.0` after `0.9.1`); a part that is not a number
/// compares as text.
pub fn compare_versions(a: &str, b: &str) -> Ordering {
    let mut left = a.trim_start_matches('v').split(['.', '-', '+']);
    let mut right = b.trim_start_matches('v').split(['.', '-', '+']);
    loop {
        match (left.next(), right.next()) {
            (None, None) => return Ordering::Equal,
            (Some(_), None) => return Ordering::Greater,
            (None, Some(_)) => return Ordering::Less,
            (Some(x), Some(y)) => {
                let order = match (x.parse::<u64>(), y.parse::<u64>()) {
                    (Ok(x), Ok(y)) => x.cmp(&y),
                    _ => x.cmp(y),
                };
                if order != Ordering::Equal {
                    return order;
                }
            }
        }
    }
}

/// A plugin of the library: what can be installed, what the Hub has, or both.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Entry {
    pub offer: Option<Offer>,
    pub installed: Option<Installed>,
}

/// What can be done with an entry.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum State {
    /// Not on the Hub.
    Available,
    /// On the Hub at the offered version or later.
    Current,
    /// On the Hub, older than offered.
    UpdateAvailable { installed: String },
    /// On the Hub, offered nowhere: it can only be removed.
    InstalledOnly,
    /// On the Hub, but another plugin than the one offered under its id (another repository,
    /// or another author): never updated from this offer.
    OtherSource { installed: String },
}

// The released 1.1.0 manifest retained the upstream homepage. Only these exact
// two paths describe the transition to the fork, never our private Companion app.
const APPLE_TV_ORIGINAL: &str = "https://github.com/iranl/harmony-ng-plugins/tree/main/apple-tv";
const APPLE_TV_FORK: &str = "https://github.com/avias8/harmony-ng-plugins/tree/main/apple-tv";

/// Where the original project publishes it now, from its signed catalog.
const APPLE_TV_OFFICIAL: &str =
    "https://github.com/Harmony-NG/harmony-ng-plugins/tree/main/apple-tv";
const APPLE_TV_PAGES: [&str; 3] = [APPLE_TV_ORIGINAL, APPLE_TV_FORK, APPLE_TV_OFFICIAL];

fn apple_tv_transition(id: &str, a: &str, b: &str) -> bool {
    id == "apple-tv" && APPLE_TV_PAGES.contains(&a) && APPLE_TV_PAGES.contains(&b)
}

/// The repositories whose plugins the official catalog now carries: the original project's
/// former and present one, and the fork's.
const OFFICIAL_LINEAGE: [&str; 4] = [
    "github.com/harmony-ng/harmony-ng-plugins",
    "github.com/iranl/harmony-ng-plugins",
    "github.com/avias8/harmony-ng-plugins",
    "github.com/avias8/harmony-matter",
];

fn repo_of(url: &str) -> String {
    let url = url.trim().to_ascii_lowercase();
    let url = url.split("://").nth(1).unwrap_or(&url).to_owned();
    let url = url.strip_prefix("www.").unwrap_or(&url);
    let parts: Vec<&str> = url
        .split(['/', '?', '#'])
        .filter(|p| !p.is_empty())
        .take(3)
        .collect();
    parts.join("/").trim_end_matches(".git").to_owned()
}

fn is_known_apple_tv(installed: &Installed) -> bool {
    let Some(m) = installed.manifest.as_ref() else {
        return false;
    };
    if m.official_source == Some(true) {
        return true;
    }
    if let Some(known) = m.fork_source {
        if !known {
            return false;
        }
        if m.homepage.as_deref().is_none() {
            return true;
        }
    }
    let Some(a) = m.homepage.as_deref().filter(|s| !s.trim().is_empty()) else {
        return false;
    };
    let url = a.to_ascii_lowercase();
    let root = url.trim_end_matches('/').trim_end_matches(".git");
    let root = root.strip_prefix("https://").unwrap_or(root);
    let root = root.strip_prefix("www.").unwrap_or(root);
    APPLE_TV_PAGES.contains(&a) || APPLE_TV_PAGES.iter().any(|&p| root == repo_of(p))
}

/// Whether an installed plugin and an offer of the same id are one plugin: their homepages'
/// repositories (`github.com/owner/repo`, whatever the path after it), else their authors.
/// Without source metadata the Apple TV entry is protected from replacement.
/// Newer Hubs also check the recorded source without disclosing the URL.
pub fn same_source(installed: &Installed, offer: &Offer) -> bool {
    fn person(name: &str) -> String {
        name.trim().to_ascii_lowercase()
    }
    fn given(s: Option<&String>) -> Option<&str> {
        s.map(String::as_str).filter(|s| !s.trim().is_empty())
    }
    let manifest = installed.manifest.as_ref();
    if RESERVED_OFFICIAL.contains(&installed.id.as_str()) {
        let official = manifest.and_then(|m| m.official_source) == Some(true);
        let fork = manifest.and_then(|m| m.fork_source);
        // Official catalog updates replace previous official or verified-lineage installs,
        // never with an older version.
        if installed.id == offer.id && offer.source == Source::Official {
            if official {
                return true;
            }
            if let Some(known) = fork {
                if !known {
                    return false;
                }
                if manifest.and_then(|m| m.homepage.as_deref()).is_none() {
                    return true;
                }
            }
        } else if fork == Some(false) {
            return false;
        }
    }
    if let (Some(a), Some(b)) = (
        given(manifest.and_then(|m| m.homepage.as_ref())),
        given(offer.homepage.as_ref()),
    ) {
        if installed.id == "apple-tv" {
            // Older manifests linked the repository root. A different package
            // path in that monorepo cannot vouch for the pairing format.
            let url = a.to_ascii_lowercase();
            let root = url.trim_end_matches('/').trim_end_matches(".git");
            let root = root.strip_prefix("https://").unwrap_or(root);
            let root = root.strip_prefix("www.").unwrap_or(root);
            return (APPLE_TV_PAGES.contains(&b) && (a == b || root == repo_of(b)))
                || apple_tv_transition(&installed.id, a, b);
        }
        return repo_of(a) == repo_of(b)
            || (offer.source == Source::Official
                && OFFICIAL_LINEAGE.contains(&repo_of(a).as_str()));
    }
    // A private Companion plugin can share the public id. An author alone is
    // insufficient to identify which pairing format is already on the Hub.
    if installed.id == "apple-tv" {
        return false;
    }
    if let (Some(a), Some(b)) = (
        given(manifest.and_then(|m| m.author.as_ref())),
        given(offer.author.as_ref()),
    ) {
        return person(a) == person(b);
    }
    true
}

/// Published clients take plugins only from the Hub's catalog, with Matter and Apple TV accepted
/// solely from the signed official catalog.
pub fn release_library(market: Vec<Offer>, hub: &OnHub) -> Vec<Entry> {
    library(market, hub)
}

/// Fresh installs must be enabled. Only an update with an explicit before
/// and after state may confirm that it preserved an owner's stop or disable.
pub fn verified_install(offer: &Offer, hub: &OnHub) -> bool {
    verified_package(offer, hub, false)
}

impl OnHub {
    pub fn verified_after(&self, offer: &Offer, before: &OnHub) -> bool {
        if before.update_pending(&offer.id) || self.update_pending(&offer.id) {
            return false;
        }
        let mut installed = before.plugins.iter().filter(|p| p.id == offer.id);
        let Some(old) = installed.next() else {
            return verified_install(offer, self);
        };
        if installed.next().is_some() {
            return false;
        }
        let Some(new) = self.plugins.iter().find(|p| p.id == offer.id) else {
            return false;
        };
        let paused = before.intentionally_stopped(&offer.id);
        same_source(old, offer)
            && same_source(new, offer)
            && compare_versions(&old.version, &offer.version).is_lt()
            && paused == self.intentionally_stopped(&offer.id)
            && (!old.running || new.running)
            && (!paused || (old.enabled == new.enabled && !new.running))
            && verified_package(offer, self, paused)
    }
}

fn verified_package(offer: &Offer, hub: &OnHub, paused: bool) -> bool {
    let mut matching = hub.plugins.iter().filter(|p| p.id == offer.id);
    let Some(p) = matching.next() else {
        return false;
    };
    if matching.next().is_some()
        || p.version != offer.version
        || !p.compatible
        || hub.update_pending(&offer.id)
        || paused != hub.intentionally_stopped(&offer.id)
        || (!paused && !p.enabled)
    {
        return false;
    }
    offer.id != "apple-tv"
        || ((paused || p.running)
            && same_source(p, offer)
            && p.manifest.as_ref().is_some_and(|m| m.kind == Kind::Device)
            && p.pairing()
                .is_some_and(|s| s.kind == pair::PairKind::PinDisplay && s.pin_length == Some(4))
            && p.device_definition
                .as_ref()
                .is_some_and(|d| d.host_field().is_some() && !d.default_commands.is_empty()))
}

impl Entry {
    pub fn protected_apple_tv(&self) -> bool {
        self.id() == "apple-tv"
            && self.installed.as_ref().is_some_and(|p| match &self.offer {
                Some(o) => !same_source(p, o),
                None => !is_known_apple_tv(p),
            })
    }

    /// Matter has its own smart-home flow. Accept input metadata from either
    /// side of a merge, but never use an unrelated offer to label a local plugin.
    pub fn kind(&self) -> Option<Kind> {
        match self.id() {
            matter::MATTER_ID => None,
            PS3_BD_REMOTE_ID => Some(Kind::Remote),
            _ => {
                let manifest = self.installed.as_ref().and_then(|i| i.manifest.as_ref());
                let remote = manifest.is_some_and(|m| m.kind == Kind::Remote)
                    || (self.offer.as_ref().is_some_and(|o| o.kind == Kind::Remote)
                        && !matches!(self.state(), State::OtherSource { .. }));
                Some(if remote { Kind::Remote } else { Kind::Device })
            }
        }
    }

    /// Only a controlled device can be added through the device setup form.
    pub fn device_setup(&self) -> Option<(&Installed, &pair::DeviceDefinition)> {
        let installed = self.installed.as_ref()?;
        let definition = installed.device_definition.as_ref()?;
        if self.protected_apple_tv()
            || (installed.id == "apple-tv"
                && (!installed.pairing().is_some_and(|spec| {
                    spec.kind == pair::PairKind::PinDisplay && spec.pin_length == Some(4)
                }) || definition.host_field().is_none()
                    || definition.default_commands.is_empty()))
        {
            return None;
        }
        (self.kind() == Some(Kind::Device)).then_some((installed, definition))
    }

    pub fn id(&self) -> &str {
        self.offer
            .as_ref()
            .map(|o| o.id.as_str())
            .or(self.installed.as_ref().map(|i| i.id.as_str()))
            .unwrap_or_default()
    }

    pub fn name(&self) -> &str {
        self.installed
            .as_ref()
            .map(|i| i.name.as_str())
            .or(self.offer.as_ref().map(|o| o.name.as_str()))
            .unwrap_or_default()
    }

    pub fn description(&self) -> &str {
        // the offer describes another plugin
        if matches!(self.state(), State::OtherSource { .. }) {
            return self
                .installed
                .as_ref()
                .and_then(|i| i.description.as_deref())
                .unwrap_or_default();
        }
        self.offer
            .as_ref()
            .map(|o| o.description.as_str())
            .filter(|d| !d.is_empty())
            .or(self
                .installed
                .as_ref()
                .and_then(|i| i.description.as_deref()))
            .unwrap_or_default()
    }

    pub fn state(&self) -> State {
        match (&self.offer, &self.installed) {
            (_, None) => State::Available,
            (None, Some(_)) => State::InstalledOnly,
            (Some(offer), Some(installed)) if !same_source(installed, offer) => {
                State::OtherSource {
                    installed: installed.version.clone(),
                }
            }
            (Some(offer), Some(installed)) => {
                if compare_versions(&installed.version, &offer.version) == Ordering::Less {
                    State::UpdateAvailable {
                        installed: installed.version.clone(),
                    }
                } else {
                    State::Current
                }
            }
        }
    }

    /// Install or Update can be pressed: offered, not current, and the Hub can run it.
    pub fn can_install(&self) -> bool {
        matches!(
            self.state(),
            State::Available | State::UpdateAvailable { .. }
        ) && self.offer.as_ref().is_some_and(|o| o.compatible)
    }
}

/// Merges marketplace offers with installed plugins on the Hub.
/// Matter and Apple TV are accepted only from the signed official catalog (`Source::Official`),
/// with the Matter bridge ordered first when offered. Other plugins prefer the signed official
/// catalog over any other repository.
pub fn library(market: Vec<Offer>, on_hub: &OnHub) -> Vec<Entry> {
    let mut entries: Vec<Entry> = Vec::new();
    let filtered = market
        .into_iter()
        .filter(|o| o.source == Source::Official || !RESERVED_OFFICIAL.contains(&o.id.as_str()))
        .filter(|o| o.id != PS3_BD_REMOTE_ID || !on_hub.bundled.contains(&o.id));
    let mut offers: Vec<Offer> = Vec::new();
    for mut offer in filtered {
        if offer.id == matter::MATTER_ID && offer.source == Source::Official {
            offer.pairing = Some(Pairing::Matter);
        } else {
            offer.pairing = None;
        }
        match offers.iter().position(|o| o.id == offer.id) {
            None => offers.push(offer),
            Some(i) if supersedes(&offer, &offers[i]) => offers[i] = offer,
            Some(_) => {}
        }
    }
    if let Some(pos) = offers.iter().position(|o| o.id == matter::MATTER_ID) {
        if pos > 0 {
            let matter = offers.remove(pos);
            offers.insert(0, matter);
        }
    }
    for mut offer in offers {
        // Firmware that still carries its own PS3 remote cannot run output plugins.
        if offer.id == PS3_OUTPUT_ID && on_hub.bundled.iter().any(|id| id == PS3_BD_REMOTE_ID) {
            offer.compatible = false;
            offer.incompatible_reason =
                Some("This plugin needs newer Hub firmware. Check for a Hub update first".into());
        }
        let installed = on_hub.plugins.iter().find(|p| p.id == offer.id).cloned();
        entries.push(Entry {
            offer: Some(offer),
            installed,
        });
    }
    for plugin in &on_hub.plugins {
        if !entries.iter().any(|e| e.id() == plugin.id) {
            entries.push(Entry {
                offer: None,
                installed: Some(plugin.clone()),
            });
        }
    }
    entries
}

fn supersedes(offer: &Offer, listed: &Offer) -> bool {
    offer.source == Source::Official
        && offer.compatible
        && (listed.source != Source::Official
            || !listed.compatible
            || compare_versions(&offer.version, &listed.version) == Ordering::Greater)
}

/// Official featured offers the Hub does not have yet: what an app offers unasked (the phone
/// app's "Add Matter support"). Offers the Hub cannot run are left out.
pub fn missing(entries: &[Entry]) -> Vec<&Entry> {
    entries
        .iter()
        .filter(|e| e.installed.is_none())
        .filter(|e| {
            e.offer.as_ref().is_some_and(|o| {
                o.compatible
                    && o.source == Source::Official
                    && RESERVED_OFFICIAL.contains(&o.id.as_str())
            })
        })
        .collect()
}

/// Not enough room on the Hub for an install.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct NoRoom {
    /// The files and [`RESERVE`].
    pub need: u64,
    pub free: u64,
}

/// Whether `offer` fits in `storage`. An offer of unknown size passes: the Hub checks again.
/// A conservative full-copy check. Use [`OnHub::check_space`] with a fresh inventory for updates.
pub fn fits(offer: &Offer, storage: Option<Storage>) -> Result<(), NoRoom> {
    let (Some(size), Some(storage)) = (offer.unpacked_bytes, storage) else {
        return Ok(());
    };
    let need = size.saturating_add(RESERVE);
    if size.checked_add(RESERVE).is_none() || need > storage.free_bytes {
        Err(NoRoom {
            need,
            free: storage.free_bytes,
        })
    } else {
        Ok(())
    }
}

/// Sizes as people read them: "1.8 MB", "640 KB".
pub fn shown_size(bytes: u64) -> String {
    if bytes >= 1024 * 1024 {
        format!("{:.1} MB", bytes as f64 / (1024.0 * 1024.0))
    } else {
        format!("{} KB", bytes.div_ceil(1024))
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    pub fn offer(id: &str, version: &str) -> Offer {
        Offer {
            id: id.to_owned(),
            kind: Kind::Device,
            name: id.to_owned(),
            version: version.to_owned(),
            description: String::new(),
            download_url: format!("https://example.invalid/{id}.tar.gz"),
            sha256: "0".repeat(64),
            compatible: true,
            incompatible_reason: None,
            unpacked_bytes: None,
            pairing: None,
            homepage: None,
            author: None,
            source: Source::Hub,
        }
    }

    pub fn installed(id: &str, version: &str) -> Installed {
        Installed {
            id: id.to_owned(),
            name: format!("{id} on the Hub"),
            version: version.to_owned(),
            description: None,
            enabled: true,
            running: true,
            compatible: true,
            device_definition: None,
            manifest: None,
        }
    }

    fn official_offer(id: &str, version: &str) -> Offer {
        let mut o = offer(id, version);
        o.source = Source::Official;
        o.homepage = Some(format!(
            "https://github.com/Harmony-NG/harmony-ng-plugins/tree/main/{id}"
        ));
        o.download_url = format!(
            "https://github.com/Harmony-NG/harmony-ng-plugins/releases/download/{id}-v{version}/{id}-plugin.tar.gz"
        );
        if id == matter::MATTER_ID {
            o.pairing = Some(Pairing::Matter);
        }
        o
    }

    #[test]
    fn input_plugins_are_identified_by_catalog_or_manifest_not_by_name() {
        use serde_json::json;
        let body = json!({"marketplace": [
            {"id":"ps5-remote","name":"Remote Play","version":"1","download_url":"https://example.invalid/device","sha256":"a".repeat(64)},
            {"id":"handset","name":"Handset","version":"2","kind":"remote","pairing":"matter",
             "download_url":"https://example.invalid/input","sha256":"b".repeat(64)},
            {"id":PS3_BD_REMOTE_ID,"name":"PS3","version":"1","kind":"remote","download_url":"","sha256":"c".repeat(64)}
        ]});
        let market = api::read_marketplace(200, body.to_string().as_bytes()).unwrap();
        assert_eq!(market.len(), 2);
        assert_eq!(market[0].kind, Kind::Device);
        assert_eq!(market[1].kind, Kind::Remote);
        assert_eq!(market[1].pairing, None);
        let hub: OnHub = serde_json::from_value(json!({"plugins": [
            {"id":"ps5-remote","name":"Console","version":"1","manifest":{"pairing":{"type":"listen"}},"device_definition":{}},
            {"id":"handset","name":"Handset","version":"1","manifest":{},"device_definition":{}},
            {"id":"keys","name":"Keys","version":"1","manifest":{"kind":"remote"},"device_definition":{}},
            {"id":PS3_BD_REMOTE_ID,"name":"PS3","version":"1"},
            {"id":"legacy","name":"Legacy","version":"1"}
        ]})).unwrap();
        let entries = library(market, &hub);
        assert_eq!(entries[0].kind(), Some(Kind::Device));
        assert!(entries[0].device_setup().is_some());
        assert!(entries[1].can_install(), "a community input update");
        for entry in &entries[1..4] {
            assert_eq!(entry.kind(), Some(Kind::Remote), "{}", entry.id());
            assert!(entry.device_setup().is_none());
        }
        assert_eq!(entries[3].state(), State::InstalledOnly);
        assert_eq!(entries[4].kind(), Some(Kind::Device));
    }

    #[test]
    fn bundled_support_is_advertised_by_the_hub_and_distinct_from_a_download() {
        let id = PS3_BD_REMOTE_ID;
        let mut hub: OnHub = serde_json::from_str(r#"{"plugins":[]}"#).unwrap();
        assert_eq!(hub.bundled_action(id), None);
        hub.bundled.push(id.into());
        assert_eq!(hub.bundled_action(id), Some(BundledAction::Restore));
        assert!(library(vec![offer(id, "99")], &hub).is_empty());
        hub.plugins.push(installed(id, "1"));
        hub.plugins[0].running = false;
        assert_eq!(hub.bundled_action(id), Some(BundledAction::Enable));
        assert!(!hub.active(id));
        hub.plugins[0].enabled = true;
        hub.plugins[0].running = true;
        assert_eq!(hub.bundled_action(id), None);
        assert!(hub.active(id));
        hub.plugins[0].compatible = false;
        assert!(!hub.active(id));
        assert_eq!(hub.bundled_action(id), None);
    }

    #[test]
    fn ps3_plugins_install_from_the_catalog_once_the_firmware_ships_none() {
        use serde_json::json;
        let row = |id: &str, version: &str, kind: &str| {
            json!({"id":id,"name":id,"version":version,"kind":kind,"platform":"any","compatible":true,
                "verified":true,"repository":api::OFFICIAL_CATALOG,"sha256":"a".repeat(64),
                "homepage":format!("https://github.com/Harmony-NG/harmony-ng-plugins/tree/main/{id}"),
                "download_url":format!("https://github.com/Harmony-NG/harmony-ng-plugins/releases/download/{id}-v{version}/{id}-plugin.tar.gz")})
        };
        let body = json!({"marketplace":[
            row(PS3_BD_REMOTE_ID, "1.2.0", "remote"), row("ps3", "1.0.0", "device")
        ]})
        .to_string();
        let market = api::read_marketplace(200, body.as_bytes()).unwrap();
        let find = |hub: &OnHub, id: &str| {
            release_library(market.clone(), hub)
                .into_iter()
                .find(|e| e.id() == id)
        };
        let mut hub: OnHub = serde_json::from_value(json!({"plugins":[]})).unwrap();
        let input = find(&hub, PS3_BD_REMOTE_ID).unwrap();
        assert!(input.can_install());
        assert_eq!(input.kind(), Some(Kind::Remote));
        assert_eq!(hub.bundled_action(PS3_BD_REMOTE_ID), None);
        let console = find(&hub, "ps3").unwrap();
        assert!(console.can_install());
        assert_eq!(console.kind(), Some(Kind::Device));
        // The copy an older firmware installed takes the catalog's update.
        let mut old = installed(PS3_BD_REMOTE_ID, "1.0.0");
        hub.plugins.push(old.clone());
        assert!(matches!(
            find(&hub, PS3_BD_REMOTE_ID).unwrap().state(),
            State::UpdateAvailable { .. }
        ));
        old.running = false;
        hub.plugins = vec![old];
        assert_eq!(
            hub.bundled_action(PS3_BD_REMOTE_ID),
            Some(BundledAction::Enable)
        );
        // Firmware with its own copy restores that one: it refuses the catalog's.
        hub.plugins.clear();
        hub.bundled.push(PS3_BD_REMOTE_ID.into());
        assert!(find(&hub, PS3_BD_REMOTE_ID).is_none());
        assert_eq!(
            hub.bundled_action(PS3_BD_REMOTE_ID),
            Some(BundledAction::Restore)
        );
        let console = find(&hub, PS3_OUTPUT_ID).unwrap();
        assert!(!console.can_install());
        assert!(console.offer.unwrap().incompatible_reason.is_some());
    }

    #[test]
    fn an_output_plugin_says_how_to_pair_and_needs_no_address() {
        let hub: OnHub = serde_json::from_value(serde_json::json!({"plugins":[{
            "id":"ps3","name":"PlayStation 3","version":"1.0.0","enabled":true,"running":true,
            "manifest":{"kind":"device","output_definition":{"transport":"bluetooth-bd-v1","pairing_hint":"On the PS3: register the Hub."}},
            "device_definition":{"device_type":"ps3","display_name":"PlayStation 3","default_commands":[{"name":"Play","keyCode":"PS3:32"}]}
        }]}))
        .unwrap();
        let entries = library(vec![], &hub);
        let (plugin, definition) = entries[0].device_setup().unwrap();
        assert_eq!(plugin.output_hint(), Some("On the PS3: register the Hub."));
        assert!(pair::required(definition, plugin.pairing()).is_empty());
        assert_eq!(installed("roku-ecp", "1").output_hint(), None);
    }

    #[test]
    fn apple_tv_official_upgrade_keeps_public_lineage_and_protects_private_pairing() {
        let mut hub: OnHub = serde_json::from_value(serde_json::json!({
            "plugins":[{
                "id":"apple-tv", "name":"Apple TV", "version":"1.1.0",
                "manifest":{"homepage":APPLE_TV_ORIGINAL}
            }]
        }))
        .unwrap();
        let catalog = serde_json::json!({"marketplace":[{
            "id":"apple-tv","name":"Apple TV","version":"1.1.4","homepage":APPLE_TV_OFFICIAL,
            "repository":api::OFFICIAL_CATALOG,"verified":true,"kind":"device","compatible":true,
            "unpacked_bytes":59000,"sha256":"a".repeat(64),
            "download_url":"https://github.com/Harmony-NG/harmony-ng-plugins/releases/download/apple-tv-v1.1.4/apple-tv-plugin.tar.gz"
        }]});
        let offers = api::read_marketplace(200, catalog.to_string().as_bytes()).unwrap();
        let entry = |h: &OnHub| {
            release_library(offers.clone(), h)
                .into_iter()
                .find(|e| e.id() == "apple-tv")
                .unwrap()
        };
        let e = entry(&hub);
        assert_eq!(e.kind(), Some(Kind::Device));
        assert_eq!(
            e.offer.unwrap().homepage.as_deref(),
            Some(APPLE_TV_OFFICIAL)
        );
        // 1.1.0 named the original project's page and still updates to the official release.
        assert!(entry(&hub).can_install());
        hub.plugins[0].device_definition = Some(pair::DeviceDefinition::default());
        assert!(entry(&hub).device_setup().is_none());
        hub.plugins[0].device_definition = Some(
            serde_json::from_value(serde_json::json!({
                "config_fields":[{"key":"host"}],"default_commands":[{"name":"Play"}]
            }))
            .unwrap(),
        );
        hub.plugins[0].manifest.as_mut().unwrap().pairing = Some(
            serde_json::from_value(serde_json::json!({"type":"pin_display","pin_length":4}))
                .unwrap(),
        );
        assert!(entry(&hub).device_setup().is_some());
        // Offline checks still allow setup for known official/lineage Apple TV installs.
        let offline_known = release_library(vec![], &hub);
        assert!(!offline_known[0].protected_apple_tv());
        assert!(offline_known[0].device_setup().is_some());
        hub.plugins[0].version = "0.2.0".into();
        for origin in [
            Some("https://github.com/avias8/apple-tv-companion"),
            Some("https://github.com/iranl/harmony-ng-plugins/tree/main/private"),
            None,
        ] {
            hub.plugins[0].manifest.as_mut().unwrap().homepage = origin.map(String::from);
            assert!(!entry(&hub).can_install());
            assert!(entry(&hub).device_setup().is_none());
            // Also protected when the marketplace is unavailable.
            let offline_private = release_library(vec![], &hub);
            assert!(offline_private[0].protected_apple_tv());
            assert!(offline_private[0].device_setup().is_none());
        }
        hub.plugins[0].manifest.as_mut().unwrap().homepage = Some(APPLE_TV_OFFICIAL.into());
        hub.plugins[0].version = "1.1.4".into();
        let offline = release_library(vec![], &hub);
        assert_eq!(offline[0].state(), State::InstalledOnly);
        assert!(!offline[0].protected_apple_tv());
    }

    #[test]
    fn only_the_signed_official_catalog_can_offer_matter_and_apple_tv() {
        let hub: OnHub = serde_json::from_str(r#"{"plugins":[]}"#).unwrap();
        let mut market = vec![offer(matter::MATTER_ID, "9"), offer("apple-tv", "9")];
        for row in &mut market {
            row.kind = Kind::Remote;
        }
        market.push(offer("roku-ecp", "1"));
        let entries = release_library(market, &hub);
        assert_eq!(entries.len(), 1);
        assert_eq!(entries[0].id(), "roku-ecp");
        assert!(entries[0].can_install());
    }

    #[test]
    fn hub_source_check_takes_precedence_over_the_manifest_homepage() {
        for id in RESERVED_OFFICIAL {
            let official = official_offer(id, "2.0.0");
            let mut plugin = installed(id, "0.0.1");
            plugin.manifest = Some(Manifest {
                homepage: official.homepage.clone(),
                fork_source: Some(false),
                ..Default::default()
            });
            assert!(!same_source(&plugin, &official));
            plugin.manifest.as_mut().unwrap().fork_source = Some(true);
            assert!(same_source(&plugin, &official));
            plugin.manifest.as_mut().unwrap().homepage =
                Some("https://example.invalid/other".into());
            assert!(!same_source(&plugin, &official));
            plugin.manifest.as_mut().unwrap().official_source = Some(true);
            assert!(same_source(&plugin, &official));
        }
    }

    #[test]
    fn the_signed_official_catalog_drives_matter_apple_tv_and_supersedes_other_repos() {
        use serde_json::{json, Value};
        let row = |id: &str, version: &str| {
            json!({"id":id,"name":"From upstream","version":version,"verified":true,"compatible":true,
                "repository":api::OFFICIAL_CATALOG,"sha256":"d".repeat(64),
                "homepage":format!("https://github.com/Harmony-NG/harmony-ng-plugins/tree/main/{id}"),
                "download_url":format!("https://github.com/Harmony-NG/harmony-ng-plugins/releases/download/{id}-v{version}/{id}.tar.gz")})
        };
        let find = |rows: &[Value], hub: &Value, id: &str| {
            let body = json!({ "marketplace": rows }).to_string();
            let market = api::read_marketplace(200, body.as_bytes()).unwrap();
            let hub: OnHub = serde_json::from_value(hub.clone()).unwrap();
            let entry = release_library(market, &hub)
                .into_iter()
                .find(|e| e.id() == id);
            if let Some(ref e) = entry {
                let again = release_library(e.offer.clone().into_iter().collect(), &hub);
                assert!(again.contains(e));
            }
            entry
        };
        let on_hub = |id: &str, version: &str, manifest: Value| json!({"id":id,"name":id,"version":version,"manifest":manifest});
        let fork_page = "https://github.com/avias8/harmony-matter";

        // Official firmware reports neither its platform nor IPv6; the Hub chooses compatibility.
        for hub in [
            json!({"plugins":[]}),
            json!({"platform":"v4-time64","ipv6_available":true,"plugins":[]}),
        ] {
            let entry = find(&[row(matter::MATTER_ID, "0.4.0")], &hub, matter::MATTER_ID).unwrap();
            assert!(entry.can_install());
            let offer = entry.offer.unwrap();
            assert_eq!((offer.source, &*offer.version), (Source::Official, "0.4.0"));
            assert_eq!(offer.pairing, Some(Pairing::Matter));
            assert!(offer.download_url.contains("/Harmony-NG/"));
        }

        // Previous fork installs migrate cleanly to the official signed release.
        let hub = |manifest: Value, version: &str| {
            json!({"platform":"v4-time64","ipv6_available":true,
                "plugins":[on_hub(matter::MATTER_ID, version, manifest)]})
        };
        let official = [row(matter::MATTER_ID, "0.4.0")];
        let known = json!({"homepage":fork_page,"fork_source":true,"official_source":false});
        assert!(
            find(&official, &hub(known.clone(), "0.3.1"), matter::MATTER_ID)
                .unwrap()
                .can_install()
        );
        assert_eq!(
            find(&official, &hub(known, "0.5.0"), matter::MATTER_ID)
                .unwrap()
                .state(),
            State::Current
        );
        let unknown = json!({"homepage":fork_page,"fork_source":false,"official_source":false});
        assert!(!find(&official, &hub(unknown, "0.3.1"), matter::MATTER_ID)
            .unwrap()
            .can_install());
        let moved = json!({"homepage":"https://github.com/Harmony-NG/harmony-ng-plugins/tree/main/harmony-matter",
            "fork_source":false,"official_source":true});
        assert_eq!(
            find(&official, &hub(moved, "0.4.0"), matter::MATTER_ID)
                .unwrap()
                .state(),
            State::Current
        );

        // An unsigned or non-official entry for Matter or Apple TV is rejected.
        let empty = json!({"plugins":[]});
        for (key, value) in [
            ("verified", json!(false)),
            (
                "repository",
                json!("https://example.invalid/repository.json"),
            ),
        ] {
            let mut other = row(matter::MATTER_ID, "0.4.0");
            other[key] = value;
            assert!(find(&[other], &empty, matter::MATTER_ID).is_none(), "{key}");
        }
        // Incompatible official entry is shown as not installable.
        let mut incompat = row(matter::MATTER_ID, "0.4.0");
        incompat["compatible"] = json!(false);
        assert!(!find(&[incompat], &empty, matter::MATTER_ID)
            .unwrap()
            .can_install());

        let private = json!({"plugins":[on_hub("apple-tv", "0.2.0",
            json!({"homepage":"https://github.com/avias8/apple-tv-companion"}))]});
        assert!(!find(&[row("apple-tv", "1.1.4")], &private, "apple-tv")
            .unwrap()
            .can_install());

        // Any other plugin: the official catalog supersedes a non-official repo.
        let mut third_party = row("denon-avr", "1.1.0");
        third_party["repository"] = json!("https://example.invalid/repository.json");
        third_party["verified"] = json!(false);
        let page = "https://github.com/avias8/harmony-ng-plugins/tree/main/denon-avr";
        third_party["homepage"] = json!(page);
        let pick = |version: &str, other: &Value, hub: &Value| {
            find(
                &[other.clone(), row("denon-avr", version)],
                hub,
                "denon-avr",
            )
            .unwrap()
        };
        let source = |e: &Entry| e.offer.as_ref().unwrap().source;
        assert_eq!(
            source(&pick("1.2.0", &third_party, &empty)),
            Source::Official
        );
        assert_eq!(
            source(&pick("1.1.0", &third_party, &empty)),
            Source::Official
        );
        let had = json!({"plugins":[on_hub("denon-avr", "1.0.0", json!({"homepage":page}))]});
        assert!(pick("1.2.0", &third_party, &had).can_install());
        third_party["compatible"] = json!(false);
        assert_eq!(
            source(&pick("1.0.0", &third_party, &empty)),
            Source::Official
        );
    }

    #[test]
    fn versions_compare_by_number() {
        assert_eq!(compare_versions("0.10.0", "0.9.1"), Ordering::Greater);
        assert_eq!(compare_versions("v1.2", "1.2.0"), Ordering::Less);
        assert_eq!(compare_versions("1.2.0", "1.2.0"), Ordering::Equal);
        assert_eq!(compare_versions("0.3.0", "0.3.1"), Ordering::Less);
    }

    #[test]
    fn the_library_orders_official_matter_first_and_merges_installed() {
        let on_hub = OnHub {
            resources: Default::default(),
            platform: Some("v4-time64".into()),
            ipv6_available: true,
            bundled: vec![],
            plugins: vec![
                installed("harmony-matter", "0.3.1"),
                installed("local-only", "1.0.0"),
            ],
            storage: None,
        };
        let entries = library(
            vec![
                offer("hue", "2.0.0"),
                official_offer("harmony-matter", "0.4.0"),
            ],
            &on_hub,
        );
        let ids: Vec<&str> = entries.iter().map(Entry::id).collect();
        assert_eq!(ids, ["harmony-matter", "hue", "local-only"]);
        assert_eq!(
            entries[0].state(),
            State::UpdateAvailable {
                installed: "0.3.1".to_owned()
            }
        );
        assert_eq!(
            entries[0].offer.as_ref().unwrap().pairing,
            Some(Pairing::Matter)
        );
        assert_eq!(entries[1].state(), State::Available);
        assert_eq!(entries[2].state(), State::InstalledOnly);
        assert_eq!(entries[2].name(), "local-only on the Hub");
    }

    #[test]
    fn a_plugin_of_another_source_is_never_updated_from_an_offer_of_its_id() {
        let manifest = |homepage: Option<&str>, author: Option<&str>| Manifest {
            homepage: homepage.map(str::to_owned),
            author: author.map(str::to_owned),
            ..Manifest::default()
        };
        let mut ours = installed("apple-tv", "0.2.0");
        ours.description = Some("Ours".to_owned());
        ours.manifest = Some(manifest(
            Some("https://github.com/avias8/apple-tv-companion"),
            Some("harmony-ng contributors"),
        ));
        let mut upstream = official_offer("apple-tv", "1.1.4");
        upstream.description = "Upstream's".to_owned();
        upstream.author = Some("Harmony-NG Community".to_owned());
        let entry = Entry {
            offer: Some(upstream.clone()),
            installed: Some(ours.clone()),
        };
        assert_eq!(
            entry.state(),
            State::OtherSource {
                installed: "0.2.0".to_owned()
            }
        );
        assert!(!entry.can_install());
        assert_eq!(entry.description(), "Ours");
        // the same repository, another path or form: one plugin
        ours.manifest = Some(manifest(
            Some("HTTPS://www.github.com/Harmony-NG/harmony-ng-plugins.git"),
            None,
        ));
        assert!(same_source(&ours, &upstream));
        // An author alone cannot identify which Apple TV plugin was installed.
        ours.manifest = Some(manifest(None, Some("harmony-ng contributors")));
        assert!(!same_source(&ours, &upstream));
        ours.manifest = Some(manifest(None, Some(" harmony-ng community")));
        assert!(!same_source(&ours, &upstream));
        ours.manifest = None;
        assert!(!same_source(&ours, &upstream));
        // Other plugins still fall back to comparing authors.
        ours.id = "other".into();
        upstream.id = ours.id.clone();
        ours.manifest = Some(manifest(None, Some(" harmony-ng community")));
        assert!(same_source(&ours, &upstream));
        ours.manifest = Some(manifest(None, Some("other author")));
        assert!(!same_source(&ours, &upstream));
    }

    #[test]
    fn a_newer_install_is_current() {
        let entry = Entry {
            offer: Some(offer("x", "1.0.0")),
            installed: Some(installed("x", "1.1.0")),
        };
        assert_eq!(entry.state(), State::Current);
        assert!(!entry.can_install());
    }

    #[test]
    fn missing_is_the_official_featured_offers_the_hub_lacks() {
        let on_hub = OnHub {
            resources: Default::default(),
            platform: Some("v4-time64".into()),
            ipv6_available: true,
            bundled: vec![],
            plugins: vec![installed("hue", "1.0.0")],
            storage: None,
        };
        let entries = library(
            vec![
                official_offer(matter::MATTER_ID, "0.4.0"),
                official_offer("apple-tv", "1.1.4"),
                offer("hue", "2.0.0"),
                offer("x", "1"),
            ],
            &on_hub,
        );
        let ids: Vec<&str> = missing(&entries).into_iter().map(Entry::id).collect();
        assert_eq!(ids, ["harmony-matter", "apple-tv"]);
        let has_matter = OnHub {
            resources: Default::default(),
            platform: Some("v4-time64".into()),
            ipv6_available: true,
            bundled: vec![],
            plugins: vec![installed("harmony-matter", "0.4.0")],
            storage: None,
        };
        assert_eq!(
            missing(&library(
                vec![
                    official_offer(matter::MATTER_ID, "0.4.0"),
                    official_offer("apple-tv", "1.1.4"),
                ],
                &has_matter,
            ))[0]
                .id(),
            "apple-tv"
        );
    }

    #[test]
    fn room_counts_the_reserve() {
        let mut o = offer("x", "1");
        let storage = Some(Storage {
            free_bytes: 2_000_000,
            total_bytes: 8_000_000,
        });
        assert_eq!(fits(&o, storage), Ok(()), "unknown size: the Hub decides");
        o.unpacked_bytes = Some(2_000_000 - RESERVE);
        assert_eq!(fits(&o, storage), Ok(()));
        o.unpacked_bytes = Some(2_000_000);
        assert_eq!(
            fits(&o, storage),
            Err(NoRoom {
                need: 2_000_000 + RESERVE,
                free: 2_000_000
            })
        );
        assert_eq!(fits(&o, None), Ok(()));
    }

    #[test]
    fn sizes_read_as_people_say_them() {
        assert_eq!(shown_size(3_400_000), "3.2 MB");
        assert_eq!(shown_size(640 * 1024), "640 KB");
        assert_eq!(shown_size(1), "1 KB");
    }

    #[test]
    fn the_hub_lists_parse() {
        let on: OnHub = serde_json::from_str(
            r#"{"ok":true,"plugins":[{"id":"harmony-matter","name":"Matter","version":"0.4.0",
                "enabled":true,"running":true,"stopped":false,"restarts":0,"compatible":true}],
                "storage":{"total_bytes":8388608,"free_bytes":1900000,"used_bytes":1,
                "total_formatted":"8 MB","free_formatted":"1.8 MB","used_formatted":"x"}}"#,
        )
        .unwrap();
        assert_eq!(on.plugins[0].version, "0.4.0");
        assert_eq!(on.storage.unwrap().free_bytes, 1_900_000);
    }
}
