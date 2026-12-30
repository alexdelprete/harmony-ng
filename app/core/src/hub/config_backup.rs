//! Configuration backup of a Harmony-NG Hub over SSH: port of `tools/backup_hub.py`
//! (`docs/APP_TOOLS_CONTRACTS.md` §7.3.3 `config_backup`).
//!
//! Two kinds of tar archive in the backup folder, named after the Hub's Wi-Fi MAC (its id; the
//! sanitized address when it cannot be read), so several Hubs can share one folder:
//!
//! - `golden_hub_backup_<mac>.tar`: the first backup taken while the stock Logitech files are in
//!   `/data/resources`, never replaced. A `golden_hub_backup.tar` from before backups were named
//!   per Hub stands for it.
//! - `hub_backup_<mac>_<date>.tar`: one per run, of Harmony-NG's setup and the system files it
//!   changes. The newest [`KEEP_RECENT`] are kept, and the newest of each of the [`KEEP_WEEKS`]
//!   calendar weeks before them.
//!
//! Each archive streams into a private, exclusively created `.part` file (`0o600` on Unix) and
//! is published only when every entry reads back, the two zero end-of-archive blocks are intact
//! with no trailing garbage, and its SHA-256 is computed. Dates and rotation weeks are UTC.

use std::fs::{self, File, OpenOptions};
use std::io::{self, BufReader, BufWriter, Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde::Serialize;
use sha2::{Digest, Sha256};
use thiserror::Error;

use crate::hub::stock_export::{Remote, SshError};
use crate::output::Output;
use crate::ssh::Limits;

/// What the golden backup holds: the stock state's files.
pub const GOLDEN_PATHS: &str =
    "/data/resources /etc/passwd /etc/network /etc/TZ /etc/wpa_supplicant.conf /etc/dropbear";

/// What each rolling backup holds.
pub const ROLLING_PATHS: &str = "/data/harmony /data/resources /data/stock_backup /etc/passwd \
                                 /etc/network /etc/TZ /etc/wpa_supplicant.conf /etc/dropbear";

/// Every entry under `/data/resources` except directories, as `<size> <md5> <path>`
/// (`0 link <path>` for a symlink), or `LINK` when `/data/resources` itself is a symlink.
/// Stock BusyBox 1.13.4 has no `find`, `du`, `wc` or `ls -R`: the shell walks the tree.
pub const STOCK_FILES_CMD: &str = r#"walk() { for f in "$1"/* "$1"/.[!.]* "$1"/..?*; do if [ -L "$f" ]; then echo "0 link $f"; elif [ -f "$f" ]; then echo "$(ls -ld "$f" | awk '{print $5}') $(md5sum "$f" | awk '{print $1}') $f"; elif [ -d "$f" ]; then walk "$f"; fi; done; }; if [ -L /data/resources ]; then echo LINK; elif [ -d /data/resources ]; then walk /data/resources; fi"#;

/// The rolling backups kept regardless of age.
pub const KEEP_RECENT: usize = 5;

/// The calendar weeks before the newest [`KEEP_RECENT`] that each keep their newest backup.
pub const KEEP_WEEKS: usize = 8;

/// The golden backup filename from before backups were named per Hub.
pub const LEGACY_GOLDEN: &str = "golden_hub_backup.tar";

/// A tar probe that must read a file: a BusyBox built for Linux 6.18 answers `--help` on the
/// stock 2.6 kernel but cannot stat a file there.
const TAR_PROBE: &str = "-cf - /etc/passwd >/dev/null 2>&1";
const STAGED_BUSYBOX: &str = "/tmp/busybox";
const QUICK: Duration = Duration::from_secs(30);
const CLEANUP: Duration = Duration::from_secs(15);
const STAGING: Duration = Duration::from_secs(120);
const COPY_IDLE: Duration = Duration::from_secs(60);
const COMMAND_TIMEOUT: Duration = Duration::from_secs(300);

fn step_limits<'a>(caller: &'a Limits<'a>, cap: Duration) -> Limits<'a> {
    Limits {
        timeout: caller.timeout.min(cap),
        cancelled: caller.cancelled,
    }
}

/// Cleanup always runs with a short uncancelled deadline so a cancelled backup does not leave
/// `/tmp/busybox` behind on the Hub.
fn cleanup_limits() -> Limits<'static> {
    Limits {
        timeout: CLEANUP,
        cancelled: &|| false,
    }
}

/// Default limits for [`back_up`] (5 min per command, non-cancelled).
pub fn default_limits() -> Limits<'static> {
    Limits {
        timeout: COMMAND_TIMEOUT,
        cancelled: &|| false,
    }
}

/// Inputs for taking a configuration backup of a Hub.
#[derive(Debug, Clone)]
pub struct Request {
    /// Hub address or label, used in error messages and as fallback tag if `ath0` MAC cannot be
    /// read.
    pub host: String,
    /// Directory where golden and rolling `.tar` archives are written.
    pub dir: PathBuf,
    /// Optional local 2017.05-toolchain MIPS32 big-endian BusyBox to stage to `/tmp/busybox`
    /// when the Hub has no working `tar`.
    pub busybox: Option<PathBuf>,
}

/// What became of the per-Hub golden backup.
#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
#[serde(tag = "golden", rename_all = "snake_case")]
pub enum Golden {
    /// Created during this run.
    Made {
        path: PathBuf,
        bytes: u64,
        sha256: String,
    },
    /// Already existed and was left untouched.
    Kept { path: PathBuf },
    /// Pre-per-Hub `golden_hub_backup.tar` already existed and stands for it.
    Legacy { path: PathBuf },
    /// Not created because `/data/resources` holds no stock files (or is a symlink).
    NotStock,
    /// Golden archive creation failed; the next run will try again.
    Failed { reason: String },
}

/// Verified result of a Hub configuration backup.
#[derive(Debug, Clone, Serialize)]
pub struct ConfigBackup {
    /// The Hub's name part in the filenames: its 12-hex Wi-Fi MAC, else sanitized host.
    pub tag: String,
    pub golden: Golden,
    pub rolling: PathBuf,
    pub bytes: u64,
    pub rolling_sha256: String,
    /// Older rolling backups removed by rotation.
    pub removed: Vec<PathBuf>,
}

impl Output for ConfigBackup {
    fn render_text(&self) -> String {
        let mut lines = Vec::new();
        match &self.golden {
            Golden::Made { path, bytes, .. } => lines.push(format!(
                "Golden backup saved: {} ({} KB).",
                path.display(),
                bytes / 1024
            )),
            Golden::Kept { path } => lines.push(format!("Golden backup kept: {}.", path.display())),
            Golden::Legacy { path } => {
                lines.push(format!("Legacy golden backup kept: {}.", path.display()))
            }
            Golden::NotStock => lines
                .push("No golden backup made: /data/resources holds no stock files.".to_owned()),
            Golden::Failed { reason } => lines.push(format!(
                "Golden backup failed ({reason}); will retry next run."
            )),
        }
        lines.push(format!(
            "Rolling backup saved: {} ({} KB, sha256 {}).",
            self.rolling.display(),
            self.bytes / 1024,
            self.rolling_sha256
        ));
        if !self.removed.is_empty() {
            lines.push(format!(
                "Rotated {} old rolling backup(s).",
                self.removed.len()
            ));
        }
        lines.join("\n")
    }
}

#[derive(Debug, Error)]
pub enum ConfigBackupError {
    #[error(transparent)]
    Ssh(#[from] SshError),

    #[error("{host} is not a Harmony Hub (uname -m: {machine}); nothing was saved")]
    NotAHub { host: String, machine: String },

    #[error(
        "no backup made: the Hub's BusyBox has no working tar and no MIPS BusyBox that runs there \
         could be staged (tools/bin/busybox of the release)"
    )]
    NoTar,

    #[error("{} is not a BusyBox for the Hub: {reason}", path.display())]
    BusyboxFile { path: PathBuf, reason: String },

    #[error("{}: {error}", path.display())]
    Local { path: PathBuf, error: io::Error },

    #[error("the backup to {name} failed ({reason}); nothing was saved, older backups were kept")]
    Rolling { name: String, reason: String },
}

/// Takes the golden backup when due and a rolling backup, then rotates old rolling backups using
/// [`default_limits`]. `progress` receives streamed bytes for the archive currently being saved.
pub fn back_up(
    remote: &mut dyn Remote,
    request: &Request,
    progress: &mut dyn FnMut(u64),
) -> Result<ConfigBackup, ConfigBackupError> {
    back_up_with_limits(remote, request, &default_limits(), progress)
}

/// Same as [`back_up`], honoring caller-supplied `limits` (deadline and cancellation).
pub fn back_up_with_limits(
    remote: &mut dyn Remote,
    request: &Request,
    limits: &Limits,
    progress: &mut dyn FnMut(u64),
) -> Result<ConfigBackup, ConfigBackupError> {
    let dir = &request.dir;
    fs::create_dir_all(dir).map_err(|error| ConfigBackupError::Local {
        path: dir.clone(),
        error,
    })?;

    let quick = step_limits(limits, QUICK);
    let arch = remote.exec("uname -m", b"", &quick)?;
    let machine = arch.stdout_text().trim().to_owned();
    if !arch.success() || !machine.starts_with("mips") {
        return Err(ConfigBackupError::NotAHub {
            host: request.host.clone(),
            machine: if machine.is_empty() {
                "no answer".to_owned()
            } else {
                machine
            },
        });
    }

    let tag = hub_tag(remote, &request.host, &quick)?;
    let golden = dir.join(format!("golden_hub_backup_{tag}.tar"));
    let date = timestamp(SystemTime::now());

    let mut tar = "tar";
    if remote
        .exec("test -x /cache/bin/busybox", b"", &quick)?
        .success()
    {
        tar = "/cache/bin/busybox tar";
    } else if remote
        .exec("test -x /data/harmony/bin/busybox", b"", &quick)?
        .success()
    {
        tar = "/data/harmony/bin/busybox tar";
    }

    let mut staged = false;
    if !remote
        .exec(&format!("{tar} {TAR_PROBE}"), b"", &quick)?
        .success()
    {
        staged = stage_busybox(remote, request.busybox.as_deref(), limits)?;
        if !staged {
            return Err(ConfigBackupError::NoTar);
        }
        tar = "/tmp/busybox tar";
    }

    let result = take(remote, dir, tar, &tag, golden, &date, limits, progress);
    if staged {
        let _ = remote.exec(
            "rm -f /tmp/busybox 2>/dev/null || true",
            b"",
            &cleanup_limits(),
        );
    }
    result
}

#[allow(clippy::too_many_arguments)]
fn take(
    remote: &mut dyn Remote,
    dir: &Path,
    tar: &str,
    tag: &str,
    golden: PathBuf,
    date: &str,
    limits: &Limits,
    progress: &mut dyn FnMut(u64),
) -> Result<ConfigBackup, ConfigBackupError> {
    let quick = step_limits(limits, QUICK);
    let legacy = dir.join(LEGACY_GOLDEN);
    let stock = has_stock_files(remote, &quick)?;
    let golden = if !golden.is_file() && legacy.is_file() {
        Golden::Legacy { path: legacy }
    } else if golden.is_file() {
        Golden::Kept { path: golden }
    } else {
        match stock {
            StockFiles::Absent => Golden::NotStock,
            StockFiles::ListFailed(reason) => Golden::Failed { reason },
            StockFiles::Present => {
                let command = format!("{tar} -cf - {GOLDEN_PATHS} 2>/dev/null || true");
                match save_archive_unique(remote, &command, dir, &golden, false, limits, progress)?
                {
                    Ok((path, bytes, sha256)) => Golden::Made {
                        path,
                        bytes,
                        sha256,
                    },
                    Err(reason) => Golden::Failed { reason },
                }
            }
        }
    };

    let rolling_base = dir.join(format!("hub_backup_{tag}_{date}.tar"));
    let command = format!("{tar} -cf - {ROLLING_PATHS} 2>/dev/null || true");
    let (rolling, bytes, rolling_sha256) =
        save_archive_unique(remote, &command, dir, &rolling_base, true, limits, progress)?
            .map_err(|reason| ConfigBackupError::Rolling {
                name: file_name(&rolling_base),
                reason,
            })?;

    let prefix = format!("hub_backup_{tag}_");
    let mine: Vec<(PathBuf, SystemTime)> = fs::read_dir(dir)
        .map_err(|error| ConfigBackupError::Local {
            path: dir.to_owned(),
            error,
        })?
        .filter_map(Result::ok)
        .filter(|e| {
            let name = e.file_name().to_string_lossy().into_owned();
            name.starts_with(&prefix) && name.ends_with(".tar")
        })
        .filter_map(|e| Some((e.path(), e.metadata().ok()?.modified().ok()?)))
        .collect();
    let mut removed = Vec::new();
    for old in backups_to_remove(&mine) {
        if fs::remove_file(&old).is_ok() || !old.exists() {
            removed.push(old);
        }
    }

    Ok(ConfigBackup {
        tag: tag.to_owned(),
        golden,
        rolling,
        bytes,
        rolling_sha256,
        removed,
    })
}

/// The Hub's Wi-Fi MAC as 12 lowercase hex digits, else `fallback_host` sanitized to safe
/// filename characters.
pub fn hub_tag(
    remote: &mut dyn Remote,
    fallback_host: &str,
    limits: &Limits,
) -> Result<String, ConfigBackupError> {
    let out = remote.exec("cat /sys/class/net/ath0/address 2>/dev/null", b"", limits)?;
    let mac: String = out
        .stdout_text()
        .trim()
        .to_ascii_lowercase()
        .chars()
        .filter(char::is_ascii_hexdigit)
        .collect();
    if out.success() && mac.len() == 12 {
        return Ok(mac);
    }
    let host: String = fallback_host
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || c == '.' || c == '-' {
                c
            } else {
                '_'
            }
        })
        .collect();
    Ok(if host.is_empty() {
        "hub".to_owned()
    } else {
        host
    })
}

enum StockFiles {
    Present,
    Absent,
    ListFailed(String),
}

/// Whether `/data/resources` holds stock files (a directory, not a symlink, with at least one
/// file), or why listing it failed.
fn has_stock_files(
    remote: &mut dyn Remote,
    limits: &Limits,
) -> Result<StockFiles, ConfigBackupError> {
    let out = remote.exec(STOCK_FILES_CMD, b"", limits)?;
    if !out.success() {
        let reason = match out.status {
            Some(code) => format!("could not list /data/resources (exit status {code})"),
            None => "could not list /data/resources".to_owned(),
        };
        return Ok(StockFiles::ListFailed(reason));
    }
    let text = out.stdout_text();
    if text.lines().any(|l| l.trim() == "LINK") {
        return Ok(StockFiles::Absent);
    }
    if text.lines().any(|line| {
        let mut words = line.splitn(3, ' ');
        let (_, _, path) = (words.next(), words.next(), words.next());
        path.is_some_and(|p| p.starts_with("/data/resources/"))
    }) {
        Ok(StockFiles::Present)
    } else {
        Ok(StockFiles::Absent)
    }
}

/// Verifies `bytes` is a 32-bit big-endian MIPS ELF binary (the Hub's architecture).
fn not_a_hub_program(bytes: &[u8]) -> Option<String> {
    if bytes.len() < 20 || &bytes[..4] != b"\x7fELF" {
        return Some("not a program (no ELF header)".to_owned());
    }
    if bytes[4] != 1 || bytes[5] != 2 || bytes[18..20] != [0, 8] {
        return Some(
            "a program for another processor (the Hub is 32-bit big-endian MIPS)".to_owned(),
        );
    }
    None
}

/// Stages a verified MIPS32 big-endian BusyBox to `/tmp/busybox` and checks its `tar`. Any failed
/// copy or non-working binary is removed immediately.
fn stage_busybox(
    remote: &mut dyn Remote,
    local: Option<&Path>,
    limits: &Limits,
) -> Result<bool, ConfigBackupError> {
    let Some(path) = local else {
        return Ok(false);
    };
    let bytes = fs::read(path).map_err(|error| ConfigBackupError::BusyboxFile {
        path: path.to_owned(),
        reason: error.to_string(),
    })?;
    if let Some(reason) = not_a_hub_program(&bytes) {
        return Err(ConfigBackupError::BusyboxFile {
            path: path.to_owned(),
            reason,
        });
    }
    let remove = |remote: &mut dyn Remote| {
        let _ = remote.exec(
            "rm -f /tmp/busybox 2>/dev/null || true",
            b"",
            &cleanup_limits(),
        );
    };
    let sent = remote.exec(
        &format!("cat > {STAGED_BUSYBOX} && chmod 755 {STAGED_BUSYBOX}"),
        &bytes,
        &step_limits(limits, STAGING),
    );
    match sent {
        Ok(out) if out.success() => {}
        Ok(_) => {
            remove(remote);
            return Ok(false);
        }
        Err(e) => {
            remove(remote);
            return Err(e.into());
        }
    }
    match remote.exec(
        &format!("{STAGED_BUSYBOX} tar {TAR_PROBE}"),
        b"",
        &step_limits(limits, QUICK),
    ) {
        Ok(out) if out.success() => Ok(true),
        Ok(_) => {
            remove(remote);
            Ok(false)
        }
        Err(e) => {
            remove(remote);
            Err(e.into())
        }
    }
}

/// Exclusively created temporary archive file (`0o600` on Unix) that deletes itself on drop unless
/// published.
struct Partial(PathBuf);

impl Partial {
    fn new(dir: &Path) -> Result<(Self, File), ConfigBackupError> {
        let mut options = OpenOptions::new();
        options.write(true).create_new(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            options.mode(0o600);
        }
        for i in 0..1000 {
            let path = dir.join(format!(".cfgbk-{}-{i}.part", std::process::id()));
            match options.open(&path) {
                Ok(file) => return Ok((Self(path), file)),
                Err(e) if e.kind() == io::ErrorKind::AlreadyExists => continue,
                Err(error) => return Err(ConfigBackupError::Local { path, error }),
            }
        }
        Err(ConfigBackupError::Local {
            path: dir.to_owned(),
            error: io::Error::new(
                io::ErrorKind::AlreadyExists,
                "no free temporary backup name",
            ),
        })
    }

    /// Publishes the completed archive without overwriting an existing file.
    fn publish_new(&mut self, dest: &Path) -> Result<bool, ConfigBackupError> {
        match crate::hub::stock_export::publish_part(&mut self.0, dest) {
            Ok(()) => Ok(true),
            Err(e) if e.kind() == io::ErrorKind::AlreadyExists => Ok(false),
            Err(error) => Err(ConfigBackupError::Local {
                path: dest.to_owned(),
                error,
            }),
        }
    }

    /// Publishes into `base`, or `stem_01.tar`..`stem_999.tar` if `allow_suffix` is true and
    /// `base` already exists.
    fn publish(&mut self, base: &Path, allow_suffix: bool) -> Result<PathBuf, ConfigBackupError> {
        if self.publish_new(base)? {
            return Ok(base.to_owned());
        }
        if !allow_suffix {
            return Err(ConfigBackupError::Local {
                path: base.to_owned(),
                error: io::Error::new(io::ErrorKind::AlreadyExists, "backup file already exists"),
            });
        }
        let stem = base
            .file_stem()
            .map(|s| s.to_string_lossy().into_owned())
            .unwrap_or_else(|| "hub_backup".to_owned());
        for i in 1..1000 {
            let candidate = base.with_file_name(format!("{stem}_{i:02}.tar"));
            if self.publish_new(&candidate)? {
                return Ok(candidate);
            }
        }
        Err(ConfigBackupError::Local {
            path: base.to_owned(),
            error: io::Error::new(io::ErrorKind::AlreadyExists, "no free backup filename"),
        })
    }
}

impl Drop for Partial {
    fn drop(&mut self) {
        if !self.0.as_os_str().is_empty() {
            let _ = fs::remove_file(&self.0);
        }
    }
}

/// Streams `command`'s tar into a private temporary file, verifies tar integrity and computes
/// SHA-256, then publishes atomically without overwriting existing archives.
#[allow(clippy::type_complexity)]
fn save_archive_unique(
    remote: &mut dyn Remote,
    command: &str,
    dir: &Path,
    dest: &Path,
    allow_suffix: bool,
    limits: &Limits,
    progress: &mut dyn FnMut(u64),
) -> Result<Result<(PathBuf, u64, String), String>, ConfigBackupError> {
    let (mut part, file) = Partial::new(dir)?;
    let mut out = BufWriter::with_capacity(256 * 1024, file);
    let (status, _) = remote.exec_to(command, &mut out, COPY_IDLE, limits, progress)?;
    let file = out.into_inner().map_err(|e| ConfigBackupError::Local {
        path: part.0.clone(),
        error: e.into_error(),
    })?;
    file.sync_all().map_err(|error| ConfigBackupError::Local {
        path: part.0.clone(),
        error,
    })?;
    drop(file);

    if status != Some(0) {
        let reason = status.map_or_else(
            || "no exit status".to_owned(),
            |s| format!("exit status {s}"),
        );
        return Ok(Err(reason));
    }

    let Some((bytes, sha256)) = verify_and_hash_tar(&part.0) else {
        return Ok(Err("archive incomplete or unreadable".to_owned()));
    };

    let final_path = part.publish(dest, allow_suffix)?;
    Ok(Ok((final_path, bytes, sha256)))
}

/// Every entry reads, the archive ends with tar's two zero blocks after its last entry, and only
/// whole zero padding blocks may follow.
pub fn tar_is_complete(path: &Path) -> bool {
    verify_and_hash_tar(path).is_some()
}

/// Verifies `path` is a complete tar archive and returns `(byte_len, lowercase_sha256_hex)`.
fn verify_and_hash_tar(path: &Path) -> Option<(u64, String)> {
    let check = || -> io::Result<Option<(u64, String)>> {
        let bytes = fs::metadata(path)?.len();
        if bytes < 1024 || bytes % 512 != 0 {
            return Ok(None);
        }
        let mut archive = tar::Archive::new(BufReader::new(File::open(path)?));
        let mut end = 0u64;
        let mut count = 0usize;
        for entry in archive.entries()? {
            let mut entry = entry?;
            let start = entry.raw_file_position();
            let size = entry.header().entry_size()?;
            let copied = io::copy(&mut entry, &mut io::sink())?;
            if copied != size {
                return Ok(None);
            }
            end = start + size.div_ceil(512) * 512;
            count += 1;
        }
        if count == 0 {
            return Ok(None);
        }
        let mut file = File::open(path)?;
        file.seek(SeekFrom::Start(end))?;
        let mut zeros = 0u64;
        let mut buf = [0u8; 8192];
        loop {
            let n = file.read(&mut buf)?;
            if n == 0 {
                break;
            }
            if buf[..n].iter().any(|&b| b != 0) {
                return Ok(None);
            }
            zeros += n as u64;
        }
        if zeros < 1024 {
            return Ok(None);
        }

        // Compute SHA-256 of the verified archive.
        file.seek(SeekFrom::Start(0))?;
        let mut hasher = Sha256::new();
        let mut hashed = 0u64;
        loop {
            let n = file.read(&mut buf)?;
            if n == 0 {
                break;
            }
            hasher.update(&buf[..n]);
            hashed += n as u64;
        }
        if hashed != bytes {
            return Ok(None);
        }
        let sha256: String = hasher
            .finalize()
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect();
        Ok(Some((bytes, sha256)))
    };
    check().ok().flatten()
}

/// The rolling backups rotation removes: all except the newest [`KEEP_RECENT`] and the newest
/// of each of the [`KEEP_WEEKS`] ISO UTC calendar weeks before them (a week that already has one
/// of the newest backups gets no extra one).
pub fn backups_to_remove(backups: &[(PathBuf, SystemTime)]) -> Vec<PathBuf> {
    let mut newest_first: Vec<&(PathBuf, SystemTime)> = backups.iter().collect();
    newest_first.sort_by_key(|b| std::cmp::Reverse(b.1));
    let week = |t: SystemTime| {
        let secs = t.duration_since(UNIX_EPOCH).map_or(0, |d| d.as_secs()) as i64;
        iso_week(secs.div_euclid(86_400))
    };
    let mut keep: Vec<&PathBuf> = newest_first
        .iter()
        .take(KEEP_RECENT)
        .map(|(p, _)| p)
        .collect();
    let recent: Vec<(i64, u32)> = newest_first
        .iter()
        .take(KEEP_RECENT)
        .map(|(_, t)| week(*t))
        .collect();
    let mut weeks_kept: Vec<(i64, u32)> = Vec::new();
    for (path, time) in newest_first.iter().skip(KEEP_RECENT) {
        let w = week(*time);
        if !recent.contains(&w) && !weeks_kept.contains(&w) && weeks_kept.len() < KEEP_WEEKS {
            weeks_kept.push(w);
            keep.push(path);
        }
    }
    newest_first
        .iter()
        .filter(|(p, _)| !keep.contains(&p))
        .map(|(p, _)| p.clone())
        .collect()
}

/// `YYYYmmdd_HHMMSS` in UTC.
fn timestamp(at: SystemTime) -> String {
    let secs = at.duration_since(UNIX_EPOCH).map_or(0, |d| d.as_secs());
    let (days, rest) = (secs / 86_400, secs % 86_400);
    let (year, month, day) = civil(days as i64);
    format!(
        "{year:04}{month:02}{day:02}_{:02}{:02}{:02}",
        rest / 3600,
        rest % 3600 / 60,
        rest % 60
    )
}

/// The ISO year and week of the day `days` after 1970-01-01.
fn iso_week(days: i64) -> (i64, u32) {
    // 1970-01-01 was a Thursday; the week's Thursday decides its ISO year.
    let weekday = (days + 3).rem_euclid(7); // 0 = Monday
    let thursday = days - weekday + 3;
    let (year, _, _) = civil(thursday);
    let day_of_year = thursday - days_from_civil(year, 1, 1);
    (year, (day_of_year / 7 + 1) as u32)
}

/// The civil date `days` after 1970-01-01 (Howard Hinnant's algorithm).
fn civil(days: i64) -> (i64, u32, u32) {
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z.rem_euclid(146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let day = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let month = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    (yoe + era * 400 + i64::from(month <= 2), month, day)
}

fn days_from_civil(year: i64, month: u32, day: u32) -> i64 {
    let y = if month <= 2 { year - 1 } else { year };
    let era = y.div_euclid(400);
    let yoe = y.rem_euclid(400);
    let m = i64::from(month);
    let doy = (153 * (if m > 2 { m - 3 } else { m + 9 }) + 2) / 5 + i64::from(day) - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146_097 + doe - 719_468
}

fn file_name(path: &Path) -> String {
    path.file_name()
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_default()
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hub::stock_export::Output as Answer;
    use std::io::Write;
    use tempfile::TempDir;

    fn archive(files: &[(&str, &[u8])]) -> Vec<u8> {
        let mut builder = tar::Builder::new(Vec::new());
        for (name, data) in files {
            let mut header = tar::Header::new_gnu();
            header.set_size(data.len() as u64);
            header.set_mode(0o644);
            header.set_cksum();
            builder.append_data(&mut header, name, *data).unwrap();
        }
        builder.into_inner().unwrap()
    }

    fn mips_busybox(dir: &Path) -> PathBuf {
        let mut bytes = vec![0u8; 64];
        bytes[..4].copy_from_slice(b"\x7fELF");
        bytes[4] = 1;
        bytes[5] = 2;
        bytes[18..20].copy_from_slice(&[0, 8]);
        let path = dir.join("busybox");
        fs::write(&path, bytes).unwrap();
        path
    }

    struct FakeHub {
        machine: &'static str,
        mac: Option<&'static str>,
        stock: bool,
        stock_is_link: bool,
        stock_list_status: Option<u32>,
        busybox_works: bool,
        staged_works: bool,
        staged: Option<Vec<u8>>,
        tar_out: Vec<u8>,
        tar_status: Option<u32>,
        log: Vec<String>,
    }

    fn ok(out: &str) -> Answer {
        Answer {
            status: Some(0),
            stdout: out.as_bytes().to_vec(),
            stderr: Vec::new(),
        }
    }

    impl FakeHub {
        fn new(stock: bool) -> Self {
            Self {
                machine: "mips",
                mac: Some("00:11:22:aa:bb:cc\n"),
                stock,
                stock_is_link: false,
                stock_list_status: Some(0),
                busybox_works: true,
                staged_works: true,
                staged: None,
                tar_out: archive(&[("data/harmony/VERSION", b"4.1.3\n")]),
                tar_status: Some(0),
                log: Vec::new(),
            }
        }
    }

    impl Remote for FakeHub {
        fn exec(&mut self, command: &str, input: &[u8], _: &Limits) -> Result<Answer, SshError> {
            self.log.push(command.to_owned());
            Ok(match command {
                "uname -m" => ok(&format!("{}\n", self.machine)),
                c if c.starts_with("cat /sys/class/net/ath0") => match self.mac {
                    Some(m) => ok(m),
                    None => Answer {
                        status: Some(1),
                        ..Answer::default()
                    },
                },
                "test -x /cache/bin/busybox" => ok(""),
                c if c.starts_with("/cache/bin/busybox tar -cf - /etc/passwd") => Answer {
                    status: Some(u32::from(!self.busybox_works)),
                    ..Answer::default()
                },
                c if c.starts_with("cat > /tmp/busybox") => {
                    self.staged = Some(input.to_vec());
                    ok("")
                }
                c if c.starts_with("/tmp/busybox tar -cf - /etc/passwd") => Answer {
                    status: Some(u32::from(!(self.staged.is_some() && self.staged_works))),
                    ..Answer::default()
                },
                c if c.starts_with("rm -f /tmp/busybox") => {
                    self.staged = None;
                    ok("")
                }
                c if c.starts_with("walk()") => {
                    if self.stock_list_status != Some(0) {
                        Answer {
                            status: self.stock_list_status,
                            ..Answer::default()
                        }
                    } else if self.stock_is_link {
                        ok("LINK\n")
                    } else if self.stock {
                        ok("120 0123 /data/resources/DeviceList.json\n")
                    } else {
                        ok("")
                    }
                }
                _ => ok(""),
            })
        }

        fn exec_to(
            &mut self,
            command: &str,
            out: &mut dyn Write,
            _: Duration,
            _: &Limits,
            progress: &mut dyn FnMut(u64),
        ) -> Result<(Option<u32>, Vec<u8>), SshError> {
            self.log.push(command.to_owned());
            out.write_all(&self.tar_out).map_err(SshError::Local)?;
            progress(self.tar_out.len() as u64);
            Ok((self.tar_status, Vec::new()))
        }
    }

    fn req(dir: &Path, busybox: Option<PathBuf>) -> Request {
        Request {
            host: "10.0.0.9".to_owned(),
            dir: dir.to_path_buf(),
            busybox,
        }
    }

    #[test]
    fn a_stock_hub_gets_its_golden_and_a_rolling_backup_with_sha256() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let mut hub = FakeHub::new(true);
        let request = req(&dir, None);
        let done = back_up(&mut hub, &request, &mut |_| {}).unwrap();
        assert_eq!(done.tag, "001122aabbcc");
        assert_eq!(done.rolling_sha256.len(), 64);
        assert!(done.rolling.is_file());
        match &done.golden {
            Golden::Made {
                path,
                bytes,
                sha256,
            } => {
                assert_eq!(path, &dir.join("golden_hub_backup_001122aabbcc.tar"));
                assert!(path.is_file());
                assert_eq!(*bytes, hub.tar_out.len() as u64);
                assert_eq!(sha256, &done.rolling_sha256);
            }
            other => panic!("expected Golden::Made, got {other:?}"),
        }
        assert!(done.render_text().contains("Golden backup saved"));
        assert!(done.render_text().contains(&done.rolling_sha256));

        // Second run keeps golden and avoids clobbering same-second rolling filename.
        let again = back_up(&mut hub, &request, &mut |_| {}).unwrap();
        assert!(matches!(again.golden, Golden::Kept { .. }));
        assert_ne!(again.rolling, done.rolling);
        assert!(again.rolling.is_file());
        assert!(done.rolling.is_file());
    }

    #[test]
    fn the_stock_backups_golden_stands_for_it() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        fs::create_dir_all(&dir).unwrap();
        fs::write(dir.join(LEGACY_GOLDEN), b"x").unwrap();
        let mut hub = FakeHub::new(true);
        let done = back_up(&mut hub, &req(&dir, None), &mut |_| {}).unwrap();
        assert!(matches!(done.golden, Golden::Legacy { .. }));
        assert!(!hub.log.iter().any(|c| c.contains(GOLDEN_PATHS)));
    }

    #[test]
    fn no_stock_files_or_symlink_means_no_golden_backup() {
        let tmp = TempDir::new().unwrap();
        for is_link in [false, true] {
            let dir = tmp.path().join(format!("notstock-{is_link}"));
            let mut hub = FakeHub::new(false);
            hub.stock_is_link = is_link;
            let done = back_up(&mut hub, &req(&dir, None), &mut |_| {}).unwrap();
            assert_eq!(done.golden, Golden::NotStock);
        }
    }

    #[test]
    fn failed_stock_listing_reports_golden_failed_and_still_saves_rolling() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let mut hub = FakeHub::new(true);
        hub.stock_list_status = Some(2);
        let done = back_up(&mut hub, &req(&dir, None), &mut |_| {}).unwrap();
        match &done.golden {
            Golden::Failed { reason } => {
                assert!(
                    reason.contains("could not list /data/resources"),
                    "{reason}"
                );
                assert!(reason.contains("exit status 2"), "{reason}");
            }
            other => panic!("expected Golden::Failed, got {other:?}"),
        }
        assert!(done.rolling.is_file());
    }

    #[test]
    fn publish_falls_back_to_copy_noclobber_without_hard_links() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path();
        let payload = b"archive-bytes-for-exfat";
        let (mut first, mut file) = Partial::new(dir).unwrap();
        file.write_all(payload).unwrap();
        drop(file);
        let dest = dir.join("hub_backup.tar");
        crate::hub::stock_export::publish_part_with(&mut first.0, &dest, |_, _| {
            Err(io::Error::new(io::ErrorKind::Unsupported, "no hard links"))
        })
        .unwrap();
        assert!(first.0.as_os_str().is_empty());
        assert_eq!(fs::read(&dest).unwrap(), payload);

        let (mut second, mut file2) = Partial::new(dir).unwrap();
        file2.write_all(b"must-not-overwrite").unwrap();
        drop(file2);
        let err = crate::hub::stock_export::publish_part_with(&mut second.0, &dest, |_, _| {
            Err(io::Error::new(io::ErrorKind::Unsupported, "no hard links"))
        })
        .unwrap_err();
        assert_eq!(err.kind(), io::ErrorKind::AlreadyExists);
        assert_eq!(fs::read(&dest).unwrap(), payload);
        let second_path = second.0.clone();
        drop(second);
        assert!(!second_path.exists());
    }

    #[test]
    fn non_mips_host_is_refused_before_writing() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let mut hub = FakeHub::new(false);
        hub.machine = "armv7l";
        assert!(matches!(
            back_up(&mut hub, &req(&dir, None), &mut |_| {}),
            Err(ConfigBackupError::NotAHub { .. })
        ));
        assert_eq!(fs::read_dir(&dir).unwrap().count(), 0);
    }

    #[test]
    fn hub_tag_falls_back_to_sanitized_host() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let mut hub = FakeHub::new(false);
        hub.mac = None;
        let mut request = req(&dir, None);
        request.host = "fe80::1%eth0".to_owned();
        let done = back_up(&mut hub, &request, &mut |_| {}).unwrap();
        assert_eq!(done.tag, "fe80__1_eth0");
    }

    #[test]
    fn staged_mips_busybox_runs_and_is_cleaned_up() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let bb = mips_busybox(tmp.path());
        let mut hub = FakeHub::new(false);
        hub.busybox_works = false;
        let done = back_up(&mut hub, &req(&dir, Some(bb)), &mut |_| {}).unwrap();
        assert!(done.rolling.is_file());
        assert!(hub.staged.is_none());
        assert!(hub
            .log
            .iter()
            .any(|c| c.starts_with("/tmp/busybox tar -cf -")));
    }

    #[test]
    fn non_working_staged_busybox_is_removed_and_wrong_arch_is_refused() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let bb = mips_busybox(tmp.path());
        let mut hub = FakeHub::new(false);
        hub.busybox_works = false;
        hub.staged_works = false;
        assert!(matches!(
            back_up(&mut hub, &req(&dir, Some(bb)), &mut |_| {}),
            Err(ConfigBackupError::NoTar)
        ));
        assert!(hub.staged.is_none());

        // Little-endian ELF must be refused before upload.
        let bad = tmp.path().join("x86-busybox");
        let mut bytes = vec![0u8; 64];
        bytes[..4].copy_from_slice(b"\x7fELF");
        bytes[4] = 1;
        bytes[5] = 1; // little-endian
        bytes[18..20].copy_from_slice(&[0, 8]);
        fs::write(&bad, bytes).unwrap();
        let mut hub = FakeHub::new(false);
        hub.busybox_works = false;
        assert!(matches!(
            back_up(&mut hub, &req(&dir, Some(bad)), &mut |_| {}),
            Err(ConfigBackupError::BusyboxFile { .. })
        ));
        assert!(!hub.log.iter().any(|c| c.starts_with("cat > /tmp/busybox")));
    }

    #[test]
    fn a_cut_or_corrupt_archive_leaves_nothing() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let whole = archive(&[("data/harmony/VERSION", b"4.1.3\n")]);
        let mut trailing_garbage = whole.clone();
        trailing_garbage.extend_from_slice(&[9; 512]);
        for bad in [
            archive(&[]),
            whole[..whole.len() - 1024].to_vec(),
            whole[..whole.len() - 512].to_vec(),
            trailing_garbage,
        ] {
            let mut hub = FakeHub::new(false);
            hub.tar_out = bad;
            let error = back_up(&mut hub, &req(&dir, None), &mut |_| {}).unwrap_err();
            assert!(
                matches!(error, ConfigBackupError::Rolling { .. }),
                "{error}"
            );
            assert_eq!(fs::read_dir(&dir).unwrap().count(), 0);
        }
    }

    #[test]
    fn no_working_tar_and_nothing_to_stage_stops() {
        let tmp = TempDir::new().unwrap();
        let dir = tmp.path().join("backups");
        let mut hub = FakeHub::new(false);
        hub.busybox_works = false;
        assert!(matches!(
            back_up(&mut hub, &req(&dir, None), &mut |_| {}),
            Err(ConfigBackupError::NoTar)
        ));
    }

    #[test]
    fn the_rotation_keeps_five_and_one_a_week() {
        let day = Duration::from_secs(86_400);
        // 2026-12-11 is a Friday; one backup a day for 80 days back, and two today.
        let today = UNIX_EPOCH + Duration::from_secs(1_796_947_200);
        let mut backups: Vec<(PathBuf, SystemTime)> = (0..80)
            .map(|d| (PathBuf::from(format!("b{d:02}")), today - day * d))
            .collect();
        backups.push((PathBuf::from("today2"), today + Duration::from_secs(60)));
        let removed = backups_to_remove(&backups);
        let kept: Vec<&PathBuf> = backups
            .iter()
            .map(|(p, _)| p)
            .filter(|p| !removed.contains(p))
            .collect();
        assert_eq!(kept.len(), KEEP_RECENT + KEEP_WEEKS, "{kept:?}");
        assert!(kept.contains(&&PathBuf::from("today2")));
        assert!(!kept.contains(&&PathBuf::from("b79")));
    }

    #[test]
    fn iso_weeks_and_utc_timestamps() {
        assert_eq!(iso_week(days_from_civil(2026, 12, 11)), (2026, 50));
        assert_eq!(iso_week(days_from_civil(2027, 1, 1)), (2026, 53));
        assert_eq!(iso_week(days_from_civil(2025, 12, 29)), (2026, 1));
        assert_eq!(civil(days_from_civil(2024, 2, 29)), (2024, 2, 29));
        let at = UNIX_EPOCH + Duration::from_secs(1_796_985_045);
        assert_eq!(timestamp(at), "20261211_103045");
    }
}
