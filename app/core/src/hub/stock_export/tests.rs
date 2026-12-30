use super::fixture::{capture, unit, Case};
use super::*;

fn write_tar(path: &Path, build: impl FnOnce(&mut tar::Builder<Vec<u8>>)) {
    let mut builder = tar::Builder::new(Vec::new());
    build(&mut builder);
    let data = builder.into_inner().unwrap();
    fs::write(path, data).unwrap();
}

fn dir_header() -> tar::Header {
    let mut h = tar::Header::new_gnu();
    h.set_entry_type(tar::EntryType::Directory);
    h.set_size(0);
    h.set_mode(0o755);
    h.set_cksum();
    h
}

fn file_header(len: u64) -> tar::Header {
    let mut h = tar::Header::new_gnu();
    h.set_entry_type(tar::EntryType::Regular);
    h.set_size(len);
    h.set_mode(0o600);
    h.set_cksum();
    h
}

#[test]
fn stock_hub_without_tar_offers_temporary_fallback_and_writes_nothing() {
    let tmp = tempfile::tempdir().unwrap();
    let err = capture(Case::Stock, tmp.path(), &mut |_| {}).unwrap_err();
    assert_eq!(err, Error::Tools);
    assert!(err.can_offer_temporary());
    assert_eq!(fs::read_dir(tmp.path()).unwrap().count(), 0);

    let err = capture(Case::NoTar, tmp.path(), &mut |_| {}).unwrap_err();
    assert_eq!(err, Error::Tools);
    assert!(err.can_offer_temporary());
}

#[test]
fn hub_tar_and_busybox_tar_succeed_and_set_private_permissions() {
    let tmp = tempfile::tempdir().unwrap();
    let dir = tmp.path().join("backup");
    let receipt = capture(Case::Good, &dir, &mut |_| {}).unwrap();
    assert_eq!(receipt.method(), Method::HubArchive);
    assert_eq!(receipt.entries(), 4);
    receipt.verify(&unit()).unwrap();
    verify_export(receipt.path(), &unit()).unwrap();

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        assert_eq!(
            fs::metadata(&dir).unwrap().permissions().mode() & 0o777,
            0o700
        );
        assert_eq!(
            fs::metadata(receipt.path()).unwrap().permissions().mode() & 0o777,
            0o600
        );
        assert_eq!(
            fs::metadata(receipt.path().with_extension("tar.sha256"))
                .unwrap()
                .permissions()
                .mode()
                & 0o777,
            0o600
        );
    }

    let bb = capture(Case::SystemBusyBox, &dir, &mut |_| {}).unwrap();
    assert_eq!(bb.method(), Method::BusyBoxArchive);
    bb.verify(&unit()).unwrap();
}

#[test]
fn empty_cache_and_empty_files_in_listed_cache_are_accepted() {
    let tmp = tempfile::tempdir().unwrap();
    let empty = capture(Case::EmptyCache, tmp.path(), &mut |_| {}).unwrap();
    assert!(empty.empty_cache());
    empty.verify(&unit()).unwrap();
    assert!(existing_archive(tmp.path(), &unit())
        .unwrap()
        .unwrap()
        .empty_cache());

    let empty_files = capture(Case::CacheEmptyFiles, tmp.path(), &mut |_| {}).unwrap();
    assert!(!empty_files.empty_cache());
    empty_files.verify(&unit()).unwrap();

    assert_eq!(
        capture(Case::EmptyUnproven, tmp.path(), &mut |_| {}).unwrap_err(),
        Error::Archive
    );
}

#[test]
fn readback_accepts_gnu_long_names_links_and_colons() {
    let tmp = tempfile::tempdir().unwrap();
    let long_name = format!("data/{}/settings.json", "a".repeat(120));
    assert!(long_name.len() > 100);
    let long_parent = format!("data/{}/", "a".repeat(120));

    let path = tmp.path().join("valid.tar");
    write_tar(&path, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), &long_parent, io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), &long_name, b"demo".as_slice())
            .unwrap();
        b.append_data(&mut file_header(2), "data/bt:01:02.conf", b"ok".as_slice())
            .unwrap();
        let mut sym = tar::Header::new_gnu();
        sym.set_entry_type(tar::EntryType::Symlink);
        sym.set_size(0);
        sym.set_mode(0o777);
        sym.set_cksum();
        b.append_link(&mut sym, "data/link", "bt:01:02.conf")
            .unwrap();
        let mut hard = tar::Header::new_gnu();
        hard.set_entry_type(tar::EntryType::Link);
        hard.set_size(0);
        hard.set_mode(0o600);
        hard.set_cksum();
        b.append_link(&mut hard, "data/hardlink", "data/bt:01:02.conf")
            .unwrap();
    });
    let (_, entries, _) = readback::check(&path, true, false).unwrap();
    assert_eq!(entries, 7);
}

#[test]
fn readback_rejects_fifo_trailing_data_and_missing_parent() {
    let tmp = tempfile::tempdir().unwrap();

    // Named pipe (FIFO) -> Error::Unsupported.
    let fifo = tmp.path().join("fifo.tar");
    write_tar(&fifo, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
        let mut h = tar::Header::new_gnu();
        h.set_entry_type(tar::EntryType::Fifo);
        h.set_size(0);
        h.set_mode(0o600);
        h.set_cksum();
        b.append_data(&mut h, "data/pipe", io::empty()).unwrap();
    });
    assert_eq!(
        readback::check(&fifo, true, false).unwrap_err(),
        Error::Unsupported
    );

    // 512 non-zero bytes after end-of-archive zero blocks -> Error::Archive
    // (caught by the trailing-zero-block check, not by the % 512 size check).
    let trailing = tmp.path().join("trailing.tar");
    write_tar(&trailing, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
    });
    let mut bytes = fs::read(&trailing).unwrap();
    bytes.extend_from_slice(&[0x42; 512]);
    fs::write(&trailing, bytes).unwrap();
    assert_eq!(
        readback::check(&trailing, true, false).unwrap_err(),
        Error::Archive
    );

    // Missing parent folder -> Error::Archive.
    let orphan = tmp.path().join("orphan.tar");
    write_tar(&orphan, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/sub/file", b"demo".as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&orphan, true, false).unwrap_err(),
        Error::Archive
    );
}

#[test]
fn readback_rejects_lost_cache_link_parents_bad_hard_links_and_longlink_attacks() {
    let tmp = tempfile::tempdir().unwrap();

    // Non-empty /cache listing with only `cache/` -> Error::Archive.
    let lost_cache = tmp.path().join("lost_cache.tar");
    write_tar(&lost_cache, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&lost_cache, false, true).unwrap_err(),
        Error::Archive
    );
    let (_, _, empty) = readback::check(&lost_cache, true, false).unwrap();
    assert!(empty);

    // Symlink used as parent folder -> Error::Archive.
    let sym_parent = tmp.path().join("sym_parent.tar");
    write_tar(&sym_parent, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        let mut sym = tar::Header::new_gnu();
        sym.set_entry_type(tar::EntryType::Symlink);
        sym.set_size(0);
        sym.set_mode(0o777);
        sym.set_cksum();
        b.append_link(&mut sym, "data/l", "../../../etc").unwrap();
        b.append_data(&mut file_header(4), "data/l/passwd", b"root".as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&sym_parent, true, false).unwrap_err(),
        Error::Archive
    );

    // Symlink as `data` root -> Error::Archive.
    let sym_root = tmp.path().join("sym_root.tar");
    write_tar(&sym_root, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        let mut sym = tar::Header::new_gnu();
        sym.set_entry_type(tar::EntryType::Symlink);
        sym.set_size(0);
        sym.set_mode(0o777);
        sym.set_cksum();
        b.append_link(&mut sym, "data", "/etc").unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&sym_root, true, false).unwrap_err(),
        Error::Archive
    );

    // Hard link to external path or missing file -> Error::Archive.
    for target in ["/etc/shadow", "data/missing"] {
        let bad_hl = tmp.path().join("bad_hl.tar");
        write_tar(&bad_hl, |b| {
            b.append_data(&mut dir_header(), "cache/", io::empty())
                .unwrap();
            b.append_data(&mut dir_header(), "data/", io::empty())
                .unwrap();
            b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
                .unwrap();
            let mut hl = tar::Header::new_gnu();
            hl.set_entry_type(tar::EntryType::Link);
            hl.set_size(0);
            hl.set_mode(0o600);
            hl.set_cksum();
            b.append_link(&mut hl, "data/hl", target).unwrap();
        });
        assert_eq!(
            readback::check(&bad_hl, true, false).unwrap_err(),
            Error::Archive,
            "hard link target {target} must be rejected"
        );
    }

    // `..` inside a GNU @LongLink name -> Error::Archive.
    let long_escape = tmp.path().join("long_escape.tar");
    let escape_name = format!("data/{}/../evil", "a".repeat(110));
    write_tar(&long_escape, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
        let mut lh = tar::Header::new_gnu();
        lh.set_entry_type(tar::EntryType::GNULongName);
        let mut payload = escape_name.into_bytes();
        payload.push(0);
        lh.set_size(payload.len() as u64);
        lh.set_cksum();
        b.append_data(&mut lh, "././@LongLink", payload.as_slice())
            .unwrap();
        b.append_data(&mut file_header(4), "data/placeholder", b"evil".as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&long_escape, true, false).unwrap_err(),
        Error::Archive
    );

    // Duplicate member -> Error::Archive.
    let dup = tmp.path().join("dup.tar");
    write_tar(&dup, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&dup, true, false).unwrap_err(),
        Error::Archive
    );

    // Dangling GNU @LongLink with no following member -> Error::Archive.
    let dangling = tmp.path().join("dangling.tar");
    write_tar(&dangling, |b| {
        b.append_data(&mut dir_header(), "cache/", io::empty())
            .unwrap();
        b.append_data(&mut dir_header(), "data/", io::empty())
            .unwrap();
        b.append_data(&mut file_header(4), "data/ok", b"demo".as_slice())
            .unwrap();
        let mut lh = tar::Header::new_gnu();
        lh.set_entry_type(tar::EntryType::GNULongName);
        let mut payload = format!("data/{}", "b".repeat(120)).into_bytes();
        payload.push(0);
        lh.set_size(payload.len() as u64);
        lh.set_cksum();
        b.append_data(&mut lh, "././@LongLink", payload.as_slice())
            .unwrap();
    });
    assert_eq!(
        readback::check(&dangling, true, false).unwrap_err(),
        Error::Archive
    );
}

#[test]
fn failure_cases_never_publish_and_preserve_error_semantics() {
    let tmp = tempfile::tempdir().unwrap();
    for (case, expected) in [
        (Case::EmptyArchive, Error::Archive),
        (Case::CorruptHeader, Error::Archive),
        (Case::MissingRoot, Error::Archive),
        (Case::Truncated, Error::Archive),
        (Case::Interrupted, Error::Connection),
        (Case::NoExit, Error::Connection),
        (Case::LateSwitch, Error::Identity),
        (Case::Stderr, Error::ArchiveRead),
        (Case::NonStockKernel, Error::Folders),
        (Case::Exit255, Error::Connection),
        (Case::CacheChanged, Error::Changed),
        (Case::ProbeWarning, Error::Tools),
        (Case::EmptyProbe, Error::Tools),
    ] {
        let err = capture(case, tmp.path(), &mut |_| {}).unwrap_err();
        assert_eq!(err, expected, "case {case:?}");
        assert!(!err.can_offer_temporary() || matches!(expected, Error::Tools));
        assert_eq!(fs::read_dir(tmp.path()).unwrap().count(), 0);
    }
}

#[test]
fn limited_writer_enforces_size_cap() {
    let mut limited = Limited::new(io::sink(), 8);
    assert_eq!(limited.write(b"12345").unwrap(), 5);
    let err = limited.write(b"6789").unwrap_err();
    assert_eq!(err.kind(), io::ErrorKind::InvalidData);
    assert!(limited.overflow);
}

#[test]
fn debug_output_and_receipt_redact_private_data() {
    let out = Output {
        status: Some(0),
        stdout: b"SECRET-MFG-SERIAL-PAYLOAD".to_vec(),
        stderr: b"SECRET-STDERR".to_vec(),
    };
    let dbg = format!("{out:?}");
    assert!(!dbg.contains("SECRET"));
    assert!(dbg.contains("stdout_bytes: 25"));
    assert!(dbg.contains("stderr_bytes: 13"));

    let tmp = tempfile::tempdir().unwrap();
    let receipt = capture(Case::Good, tmp.path(), &mut |_| {}).unwrap();
    let rdbg = format!("{receipt:?}");
    assert!(!rdbg.contains(unit().as_str()));
    assert!(!rdbg.contains(&unit_id::fingerprint(&unit())));
    assert!(rdbg.contains("<personal>"));
}

#[test]
fn copy_noclobber_succeeds_and_refuses_overwrite() {
    let tmp = tempfile::tempdir().unwrap();
    let src = tmp.path().join("src.bin");
    let dst = tmp.path().join("dst.bin");
    fs::write(&src, b"backup-bytes").unwrap();
    copy_noclobber(&src, &dst).unwrap();
    assert_eq!(fs::read(&dst).unwrap(), b"backup-bytes");
    let err = copy_noclobber(&src, &dst).unwrap_err();
    assert_eq!(err.kind(), io::ErrorKind::AlreadyExists);
}

#[test]
fn import_export_recovers_from_orphaned_matching_checksum_and_rejects_mismatch() {
    let stage = tempfile::tempdir().unwrap();
    let root = tempfile::tempdir().unwrap();
    let receipt = capture(Case::Good, stage.path(), &mut |_| {}).unwrap();
    let dir = unit_id::backup_dir(&unit(), root.path());
    fs::create_dir_all(&dir).unwrap();
    let name = receipt.path().file_name().unwrap();
    let orphan_sum = dir.join(name).with_extension("tar.sha256");

    // Matching orphaned .tar.sha256 recovers cleanly.
    fs::copy(receipt.path().with_extension("tar.sha256"), &orphan_sum).unwrap();
    let dest = import_export(receipt.path(), &unit(), root.path()).unwrap();
    verify_export(&dest, &unit()).unwrap();

    // Mismatched orphaned .tar.sha256 is refused.
    fs::remove_file(&dest).unwrap();
    fs::write(
        &orphan_sum,
        format!("{}  {}\n", "0".repeat(64), name.to_string_lossy()),
    )
    .unwrap();
    assert_eq!(
        import_export(receipt.path(), &unit(), root.path()).unwrap_err(),
        Error::Digest
    );
}

#[test]
fn existing_archive_and_verify_refuse_wrong_unit_or_tampering() {
    let tmp = tempfile::tempdir().unwrap();
    let receipt = capture(Case::Good, tmp.path(), &mut |_| {}).unwrap();
    let found = existing_archive(tmp.path(), &unit()).unwrap().unwrap();
    assert_eq!(found.path(), receipt.path());
    assert_eq!(found.method(), Method::ExistingArchive);

    let other = unit_id::parse_serial("00000000000000-000002").unwrap();
    assert!(existing_archive(tmp.path(), &other).unwrap().is_none());
    assert_eq!(receipt.verify(&other).unwrap_err(), Error::Identity);

    // Flip one byte in the archive -> Digest error.
    let mut data = fs::read(receipt.path()).unwrap();
    data[0] ^= 1;
    fs::write(receipt.path(), data).unwrap();
    assert_eq!(receipt.verify(&unit()).unwrap_err(), Error::Digest);
    assert!(existing_archive(tmp.path(), &unit()).unwrap().is_none());
}
