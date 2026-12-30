//! Local-only fake Hub for `stock_export` CI tests.
//! Includes `Case::Stock` matching a standard stock Hub (BusyBox 1.13.4: no `tar`,
//! `find`, `stat`, or `dd`; Lua reads the factory `unitid`; `/tmp` is writable
//! executable `tmpfs`).
use super::Output;
use super::*;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub enum Case {
    #[default]
    Good,
    SystemBusyBox,
    /// Standard stock Hub (BusyBox 1.13.4 without tar/find/stat/dd).
    Stock,
    EmptyArchive,
    CorruptHeader,
    NoTar,
    EmptyCache,
    MissingRoot,
    Truncated,
    Interrupted,
    EmptyUnproven,
    NoExit,
    ProbeWarning,
    EmptyProbe,
    LateSwitch,
    Stderr,
    /// Kernel is not 2.6.* (e.g., already running Linux 6.18).
    NonStockKernel,
    /// SSH command exits with status 255 (connection lost).
    Exit255,
    /// `/cache` changes from empty to non-empty during the copy.
    CacheChanged,
    /// `/cache` contains only an empty subfolder and a 0-byte file.
    CacheEmptyFiles,
}

pub fn unit() -> UnitId {
    unit_id::parse_serial("00000000000000-000001").unwrap()
}

pub fn capture(case: Case, dir: &Path, notify: &mut dyn FnMut(Progress)) -> Result<Receipt, Error> {
    export(&mut session(case), &unit(), dir, &default_limits(), notify)
}

pub(super) fn session(case: Case) -> impl Remote {
    Synthetic {
        case,
        identified: false,
        cache_reads: 0,
    }
}

struct Synthetic {
    case: Case,
    identified: bool,
    cache_reads: usize,
}

fn reply(s: &[u8]) -> Output {
    Output {
        status: Some(0),
        stdout: s.into(),
        stderr: vec![],
    }
}

fn archive(case: Case) -> Vec<u8> {
    let mut builder = tar::Builder::new(Vec::new());
    let entries: &[(&str, Option<&str>)] = if case == Case::CacheEmptyFiles {
        &[
            ("cache/", None),
            ("cache/empty-dir/", None),
            ("cache/empty", Some("")),
            ("data/", None),
            ("data/preferences", Some("demo")),
        ]
    } else {
        &[
            ("cache/", None),
            ("data/", None),
            ("cache/icon", Some("offline")),
            ("data/preferences", Some("demo")),
        ]
    };
    for (name, body) in entries {
        if name.starts_with("cache")
            && (case == Case::MissingRoot || (body.is_some() && case == Case::EmptyCache))
        {
            continue;
        }
        if case == Case::EmptyUnproven && *name == "cache/icon" {
            continue;
        }
        let mut header = tar::Header::new_ustar();
        header.set_entry_type(if body.is_some() {
            tar::EntryType::Regular
        } else {
            tar::EntryType::Directory
        });
        let bytes = body.unwrap_or("").as_bytes();
        header.set_size(bytes.len() as u64);
        header.set_mode(0o700);
        header.set_cksum();
        builder.append_data(&mut header, *name, bytes).unwrap();
    }
    let mut stream = builder.into_inner().unwrap();
    match case {
        Case::EmptyArchive => stream.clear(),
        Case::CorruptHeader => stream[0] ^= 1,
        Case::Truncated => stream.truncate(stream.len() - 512),
        _ => {}
    }
    stream
}

impl Remote for Synthetic {
    fn exec(&mut self, cmd: &str, input: &[u8], _: &Limits) -> Result<Output, SshError> {
        assert!(input.is_empty());
        if cmd.starts_with("part=") {
            if self.case == Case::LateSwitch && self.identified {
                return Ok(reply(&[]));
            }
            self.identified = true;
            return Ok(reply(
                b"harmony!\0\0\0\x06unitid\0\0\0\x1500000000000000-000001",
            ));
        }
        assert!(self.identified);
        if cmd == STOCK {
            if self.case == Case::NonStockKernel {
                return Ok(reply(b"6.18.1\n"));
            }
            if self.case == Case::Exit255 {
                return Ok(Output {
                    status: Some(255),
                    ..Default::default()
                });
            }
            return Ok(reply(b"2.6.31\n"));
        }
        if cmd == CACHE {
            self.cache_reads += 1;
            if self.case == Case::EmptyUnproven {
                return Ok(Output {
                    status: Some(1),
                    ..Default::default()
                });
            }
            if self.case == Case::CacheChanged {
                return Ok(reply(if self.cache_reads == 1 {
                    b""
                } else {
                    b"new-file\n"
                }));
            }
            return Ok(reply(if self.case == Case::EmptyCache {
                b""
            } else {
                b"icon\n"
            }));
        }
        panic!("unexpected backup command: {cmd}");
    }

    fn exec_to(
        &mut self,
        cmd: &str,
        out: &mut dyn Write,
        _: Duration,
        _: &Limits,
        notify: &mut dyn FnMut(u64),
    ) -> Result<(Option<u32>, Vec<u8>), SshError> {
        assert!(self.identified);
        let mut bytes = vec![];
        if TAR.iter().any(|tool| cmd == tar_probe(tool)) {
            if self.case == Case::SystemBusyBox && !cmd.contains("/bin/busybox tar") {
                return Ok((Some(127), vec![]));
            }
            if matches!(self.case, Case::ProbeWarning | Case::EmptyProbe) {
                if self.case == Case::ProbeWarning {
                    out.write_all(&[0; 1536]).map_err(SshError::Local)?;
                    return Ok((Some(0), b"skipped member".to_vec()));
                }
                out.write_all(&[0; 1024]).map_err(SshError::Local)?;
                return Ok((Some(0), vec![]));
            }
            if self.case == Case::NoExit {
                return Ok((None, vec![]));
            }
            if matches!(self.case, Case::NoTar | Case::Stock) {
                return Ok((Some(127), vec![]));
            }
            bytes.resize(1536, 0);
        } else if cmd == "cd / && /bin/tar -cf - cache data"
            || cmd == "cd / && /bin/busybox tar -cf - cache data"
        {
            bytes = archive(self.case);
            if self.case == Case::Interrupted {
                out.write_all(&bytes[..512]).map_err(SshError::Local)?;
                return Ok((None, vec![]));
            }
            if self.case == Case::Stderr {
                out.write_all(&bytes).map_err(SshError::Local)?;
                return Ok((Some(0), b"could not read".to_vec()));
            }
        } else {
            panic!("unexpected backup operation: {cmd}");
        }
        out.write_all(&bytes).map_err(SshError::Local)?;
        notify(bytes.len() as u64);
        Ok((Some(0), vec![]))
    }
}
