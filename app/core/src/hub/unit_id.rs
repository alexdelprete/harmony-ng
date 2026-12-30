//! Match the stock USB serial to the factory unitid (`payload/source/mfg_id.h`).
//!
//! Uses [`crate::steps::UnitId`] so the entire crate shares one device identifier type.
//! Note: even the SHA-256 fingerprint derived by [`fingerprint`] is **Personal**
//! (`docs/APP_TOOLS_CONTRACTS.md` §5.1) — the serial is a timestamp plus 6 digits, so
//! it is not anonymous. Never log the serial or its fingerprint.

pub use crate::steps::UnitId;

use crate::hub::stock_export::{Remote, SshError};
use crate::ssh::Limits;
use sha2::{Digest, Sha256};
use std::io::{Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};

// The first record only. Never request the following factory key or certificate.
const HEADER: &[u8] = b"harmony!\0\0\0\x06unitid\0\0\0\x15";
const RECORD_LEN: usize = 43;

// The stock Hub may already have an owner SSH session but no dd applet.
// Its Lua interpreter can read exactly the same 43 bytes before any tools
// are staged. Both paths require a valid factory header and serial.
const READ_ID: &str = r#"part=$(grep '"mfg"' /proc/mtd | cut -d: -f1)
case "$part" in mtd[0-9]|mtd[0-9][0-9]) ;; *) exit 1 ;; esac
if command -v dd >/dev/null 2>&1; then
    dd if="/dev/$part" bs=4096 skip=9 count=1 2>/dev/null | dd bs=1 count=43 2>/dev/null
elif [ -x /usr/bin/lua ]; then
    MFG="/dev/$part" /usr/bin/lua -e 'local f=assert(io.open(os.getenv("MFG"),"rb")); assert(f:seek("set",36864)==36864); local r=assert(f:read(43)); f:close(); assert(#r==43); io.write(r)'
else
    exit 1
fi"#;

/// Validate a factory serial (`YYYYMMDDHHMMSS-NNNNNN`) into a [`UnitId`].
pub fn parse_serial(serial: &str) -> Option<UnitId> {
    let bytes = serial.as_bytes();
    if bytes.len() != 21
        || bytes[14] != b'-'
        || !bytes[..14]
            .iter()
            .chain(&bytes[15..])
            .all(u8::is_ascii_digit)
    {
        return None;
    }
    UnitId::new(serial).ok()
}

fn digest(unit: &UnitId) -> [u8; 32] {
    Sha256::digest(unit.as_str().as_bytes()).into()
}

/// Compare `unit` against a precomputed SHA-256 digest of the factory serial.
pub fn matches_digest(unit: &UnitId, expected: &[u8; 32]) -> bool {
    &digest(unit) == expected
}

fn from_record(bytes: &[u8]) -> Option<UnitId> {
    parse_serial(std::str::from_utf8(bytes.strip_prefix(HEADER)?).ok()?)
}

/// Read the Hub's factory unit id over an already-trusted SSH session.
pub fn from_session(remote: &mut dyn Remote, limits: &Limits) -> Result<Option<UnitId>, SshError> {
    let out = remote.exec(READ_ID, b"", limits)?;
    Ok(out.success().then(|| from_record(&out.stdout)).flatten())
}

/// Read the Hub's factory unit id from a saved `mfg.bin` inside `dir`.
pub fn from_backup(dir: &Path) -> Option<UnitId> {
    let mut file = std::fs::File::open(dir.join("mfg.bin")).ok()?;
    file.seek(SeekFrom::Start(0x9000)).ok()?;
    let mut bytes = [0; RECORD_LEN];
    file.read_exact(&mut bytes).ok()?;
    from_record(&bytes)
}

/// Local backup-folder key derived from `unit`.
///
/// Treated as **Personal** (`docs/APP_TOOLS_CONTRACTS.md` §5.1): never include in
/// logs or agent responses.
pub fn fingerprint(unit: &UnitId) -> String {
    let d = digest(unit);
    format!("{:032x}", u128::from_be_bytes(d[..16].try_into().unwrap()))
}

/// Per-unit backup folder under `backups`.
pub fn backup_dir(unit: &UnitId, backups: &Path) -> PathBuf {
    backups.join(format!("hub-{}", fingerprint(unit)))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn from_record_rejects_bad_headers_and_serials() {
        let mut record = HEADER.to_vec();
        record.extend_from_slice(b"20190715073405-000001");
        let unit = from_record(&record).unwrap();
        assert_eq!(unit.as_str(), "20190715073405-000001");
        assert!(from_record(b"bad-header").is_none());
        assert!(parse_serial("20190715073405-00001").is_none());
        assert!(parse_serial("20190715073405-00000a").is_none());
    }

    #[test]
    fn fingerprint_and_digest_match_serial() {
        let unit = parse_serial("20190715073405-000001").unwrap();
        let expected: [u8; 32] = Sha256::digest(b"20190715073405-000001").into();
        assert!(matches_digest(&unit, &expected));
        assert!(!matches_digest(&unit, &[0u8; 32]));
        assert_eq!(fingerprint(&unit).len(), 32);
        let dir = backup_dir(&unit, Path::new("/tmp/backups"));
        assert!(dir.ends_with(format!("hub-{}", fingerprint(&unit))));
    }
}
