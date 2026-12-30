//! Explicit, backup-only alternative after the read-only export reports missing
//! tools (`Error::Tools`). Never call automatically. The owner must first agree to
//! a temporary executable in RAM on this USB-selected, already trusted Hub.
use super::*;

// tools/bin/busybox in the official Hub bundle (verified byte-for-byte against v4.1.2).
// Never accept the remote's ARM tool or a newer rescue kernel binary.
const PIN: &str = "09035af1b52c48b817a9cee4ccdf85ae701ba142f05b6f3cf9952c369e7f6d83";
const SIZE: u64 = 1_138_140;
const UPLOAD: Duration = Duration::from_secs(120);
const CHECK_RAM: &str =
    "cd -P /tmp && test -w . && test -x . && test -x /bin/rm && pwd -P && cat /proc/mounts";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Step {
    Bundle,
    Storage,
    Reservation,
    Transfer,
    Readback,
    Permissions,
    Probe,
    Cleanup,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, thiserror::Error)]
pub enum Problem {
    #[error("The bundled Hub archive tool does not match this release.")]
    Bundle,
    #[error("Could not confirm an executable RAM folder and cleanup command on the Hub.")]
    Storage,
    #[error("The Hub could not confirm reservation of a new temporary file.")]
    Reservation,
    #[error("The temporary archive tool could not be transferred.")]
    Transfer,
    #[error("The temporary archive tool failed readback verification.")]
    Readback,
    #[error("The Hub could not set permissions on the verified temporary tool.")]
    Permissions,
    #[error("The temporary archive tool could not archive a regular file on this Hub.")]
    Probe,
    #[error(transparent)]
    Backup(#[from] Error),
}

#[derive(Debug, thiserror::Error)]
pub enum Failure {
    #[error(transparent)]
    Failed(#[from] Problem),
    #[error("{0} Removal of the temporary tool is also unconfirmed. Stop here.")]
    CleanupUnconfirmed(Problem),
    // Only a path, never a continuation receipt. The owner can keep the copy.
    #[error("Settings were verified and saved, but tool removal is unconfirmed. Stop here.")]
    SavedWithoutCleanup { path: PathBuf },
}

fn ram_dir(report: &[u8]) -> Result<&'static str, Problem> {
    let mut lines = std::str::from_utf8(report)
        .map_err(|_| Problem::Storage)?
        .lines();
    let dir = match lines.next() {
        Some("/tmp") => "/tmp",
        Some("/var/volatile/tmp") => "/var/volatile/tmp",
        _ => return Err(Problem::Storage),
    };
    // Require the closest covering mount to be executable, writable tmpfs.
    // Reject ambiguous mounts and never trust a path supplied by the device.
    let mut exact = None;
    let mut parent = None;
    for line in lines {
        let mut fields = line.split_ascii_whitespace().skip(1);
        let mount = fields.next().ok_or(Problem::Storage)?;
        let slot = if mount == dir {
            &mut exact
        } else if dir == "/var/volatile/tmp" && mount == "/var/volatile" {
            &mut parent
        } else {
            continue;
        };
        let tmpfs = fields.next() == Some("tmpfs");
        let flags = fields.next().ok_or(Problem::Storage)?;
        let ok = tmpfs
            && flags.split(',').any(|s| s == "rw")
            && !flags.split(',').any(|s| matches!(s, "ro" | "noexec"));
        if slot.replace(ok).is_some() {
            return Err(Problem::Storage);
        }
    }
    exact
        .or(parent)
        .filter(|ok| *ok)
        .map(|_| dir)
        .ok_or(Problem::Storage)
}

fn quiet(
    remote: &mut dyn Remote,
    cmd: &str,
    input: &[u8],
    limits: &Limits,
    problem: Problem,
) -> Result<(), Problem> {
    let lim = step_limits(limits, if input.is_empty() { WAIT } else { UPLOAD });
    let out = remote.exec(cmd, input, &lim).map_err(Error::from)?;
    if !status(out.status)? || !out.stderr.is_empty() || !out.stdout.is_empty() {
        return Err(problem);
    }
    Ok(())
}

fn pinned(path: &Path) -> Result<Vec<u8>, Problem> {
    let attr = fs::symlink_metadata(path).map_err(|_| Problem::Bundle)?;
    if !attr.is_file() || attr.len() != SIZE {
        return Err(Problem::Bundle);
    }
    let mut bytes = Vec::new();
    File::open(path)
        .and_then(|f| f.take(SIZE + 1).read_to_end(&mut bytes))
        .map_err(|_| Problem::Bundle)?;
    if hex(&Sha256::digest(&bytes)) != PIN {
        return Err(Problem::Bundle);
    }
    Ok(bytes)
}

/// Check the exact stock helper in an extracted Setup package without contacting a Hub.
pub fn verify_bundle(path: &Path) -> Result<(), Problem> {
    pinned(path).map(drop)
}

/// Use only after explicit consent to temporary staging on the selected stock
/// Hub. The caller must provide the same strictly pinned owner session used for
/// the read-only attempt. This function cannot enroll a key or reconnect.
pub fn export_with_consent(
    remote: &mut dyn Remote,
    unit: &UnitId,
    dir: &Path,
    bundled_tool: &Path,
    limits: &Limits,
    notify: &mut dyn FnMut(Progress),
) -> Result<Receipt, Failure> {
    notify(Progress::Temporary(Step::Bundle));
    let bytes = pinned(bundled_tool)?;
    run(remote, unit, dir, &bytes, limits, notify)
}

fn run(
    remote: &mut dyn Remote,
    unit: &UnitId,
    dir: &Path,
    bytes: &[u8],
    limits: &Limits,
    notify: &mut dyn FnMut(Progress),
) -> Result<Receipt, Failure> {
    notify(Progress::Checking);
    verify_selected(remote, unit, limits).map_err(Problem::from)?;
    let before = cache_empty(remote, limits).map_err(Problem::from)?;
    notify(Progress::Temporary(Step::Storage));
    let out = remote
        .exec(CHECK_RAM, b"", &step_limits(limits, WAIT))
        .map_err(|e| Problem::Backup(e.into()))?;
    if !status(out.status).map_err(Problem::from)? || !out.stderr.is_empty() {
        return Err(Problem::Storage.into());
    }
    let base = ram_dir(&out.stdout)?;
    let mut nonce = [0; 16];
    getrandom::fill(&mut nonce).map_err(|_| Problem::Backup(Error::Local))?;
    // BusyBox accepts a busybox- prefix. One exclusive file avoids reliance
    // on rmdir and never touches /tmp/busybox or an earlier attempt.
    let tool = format!("{base}/busybox-hng-{}", hex(&nonce));
    let guard = format!("cd -P /tmp && test \"$(pwd -P)\" = '{base}'");
    let reserve = format!(
        "{guard} && umask 077 && set -C && test ! -e {tool} && test ! -L {tool} && : > {tool}"
    );
    // A failed reservation never licenses deletion of an existing path.
    // A disconnect can lose the acknowledgement after creation. Never
    // assume ownership or try to unlink a path when creation is uncertain.
    notify(Progress::Temporary(Step::Reservation));
    if let Err(problem) = quiet(remote, &reserve, b"", limits, Problem::Reservation) {
        return Err(Failure::CleanupUnconfirmed(problem));
    }
    let checked = format!("{guard} && test -f {tool} && test ! -L {tool}");
    let result = (|| -> Result<Receipt, Problem> {
        notify(Progress::Temporary(Step::Transfer));
        quiet(
            remote,
            &format!("{checked} && test ! -s {tool} && cat >> {tool}"),
            bytes,
            limits,
            Problem::Transfer,
        )?;
        notify(Progress::Temporary(Step::Readback));
        let mut sink = Limited::new(Vec::new(), bytes.len() as u64);
        let reply = remote.exec_to(
            &format!("{checked} && cat {tool}"),
            &mut sink,
            WAIT,
            &step_limits(limits, UPLOAD),
            &mut |_| {},
        );
        if sink.overflow {
            return Err(Problem::Readback);
        }
        let (code, err) = reply.map_err(Error::from)?;
        if !status(code)? || !err.is_empty() || sink.inner != bytes {
            return Err(Problem::Readback);
        }
        notify(Progress::Temporary(Step::Permissions));
        quiet(
            remote,
            &format!("{checked} && chmod 700 {tool}"),
            b"",
            limits,
            Problem::Permissions,
        )?;
        // Probe only a regular file and discard all bytes on the Hub.
        notify(Progress::Temporary(Step::Probe));
        let probe = format!(
            "{checked} && cd / && test -f etc/passwd && test ! -L etc/passwd && \
             {tool} tar -cf - etc/passwd >/dev/null"
        );
        quiet(remote, &probe, b"", limits, Problem::Probe)?;
        Ok(capture_settings(
            remote,
            unit,
            dir,
            limits,
            notify,
            before,
            &format!("{tool} tar"),
        )?)
    })();
    notify(Progress::Temporary(Step::Cleanup));
    let cleanup = format!("{checked} && /bin/rm -f {tool} && test ! -e {tool} && test ! -L {tool}");
    let removed = quiet(remote, &cleanup, b"", &default_limits(), Problem::Transfer).is_ok();
    match (result, removed) {
        (Ok(receipt), true) => Ok(receipt),
        (Ok(receipt), false) => Err(Failure::SavedWithoutCleanup { path: receipt.path }),
        (Err(problem), true) => Err(problem.into()),
        (Err(problem), false) => Err(Failure::CleanupUnconfirmed(problem)),
    }
}

#[cfg(test)]
mod tests;
