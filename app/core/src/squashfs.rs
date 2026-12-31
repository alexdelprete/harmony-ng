//! Reads single files out of Logitech's root file system image (the `root.bin` of a backup).
//!
//! The image is SquashFS 4.0 with the old LZMA compression, without the uncompressed size in each
//! block's header. The Harmony-NG kernel and common archive tools cannot open it, so this reads
//! what is needed itself: a path's directories, then the file. The image comes from a disk, so
//! every offset and size in it is checked, and a damaged one is an error, never a panic.

use std::io::Read;

use lzma_rust2::LzmaReader;
use thiserror::Error;

const LZMA: u16 = 2;
const META: usize = 8192;
const NO_FRAGMENT: u32 = u32::MAX;
/// The largest file read: what is wanted from the image is a few KB.
const MAX_FILE: usize = 4 * 1024 * 1024;
/// Logitech's Bluetooth PSKEY firmware files extracted from `root.bin` during stock switch.
pub const STOCK_FIRMWARE: [&str; 3] = ["csr8811-a06.psr", "csr8811-a08.psr", "csr8811-a08-pb1.psr"];

#[derive(Debug, Error, Clone, PartialEq, Eq)]
pub enum ImageError {
    #[error("this is not a SquashFS image")]
    NotSquashfs,
    /// Harmony-NG's own system is one of these.
    #[error("this is not the Logitech system")]
    OtherSystem,
    #[error("the image is damaged")]
    Damaged,
    #[error("{0} is not in the image")]
    NotFound(String),
}

use ImageError::Damaged;

type Result<T> = std::result::Result<T, ImageError>;

fn bytes<const N: usize>(data: &[u8], at: usize) -> Result<[u8; N]> {
    at.checked_add(N)
        .and_then(|end| data.get(at..end))
        .and_then(|b| b.try_into().ok())
        .ok_or(Damaged)
}

fn u16_at(data: &[u8], at: usize) -> Result<u16> {
    bytes(data, at).map(u16::from_le_bytes)
}

fn u32_at(data: &[u8], at: usize) -> Result<u32> {
    bytes(data, at).map(u32::from_le_bytes)
}

fn offset_at(data: &[u8], at: usize) -> Result<usize> {
    usize::try_from(u64::from_le_bytes(bytes(data, at)?)).map_err(|_| Damaged)
}

fn slice(data: &[u8], at: usize, len: usize) -> Result<&[u8]> {
    at.checked_add(len)
        .and_then(|end| data.get(at..end))
        .ok_or(Damaged)
}

/// One LZMA block: properties, dictionary size, then the stream. At most `max` bytes come out.
/// The last block of a table is shorter and nothing says by how much: the stream then runs out,
/// and what came before it is the block.
fn unpack(block: &[u8], max: usize) -> Result<Vec<u8>> {
    let (head, stream) = block.split_at_checked(5).ok_or(Damaged)?;
    // Nothing refers back further than the block, whatever dictionary the header names.
    let dictionary = u32::try_from(max.max(4096)).map_err(|_| Damaged)?;
    let mut reader = LzmaReader::new_with_props(stream, u64::MAX, head[0], dictionary, None)
        .map_err(|_| Damaged)?;
    let mut out = Vec::new();
    let mut byte = [0; 1];
    while out.len() < max {
        match reader.read(&mut byte) {
            Ok(1) => out.push(byte[0]),
            _ => break,
        }
    }
    if out.is_empty() {
        return Err(Damaged);
    }
    Ok(out)
}

/// A table of metadata blocks read from one place on.
struct Meta<'a> {
    image: &'a [u8],
    next: usize,
    data: Vec<u8>,
    at: usize,
}

impl<'a> Meta<'a> {
    fn new(image: &'a [u8], block: usize, offset: usize) -> Self {
        Self {
            image,
            next: block,
            data: Vec::new(),
            at: offset,
        }
    }

    fn take(&mut self, len: usize) -> Result<Vec<u8>> {
        let end = self.at.checked_add(len).ok_or(Damaged)?;
        let mut prev_short = false;
        while self.data.len() < end {
            if prev_short {
                return Err(Damaged);
            }
            let header = u16_at(self.image, self.next)?;
            let size = usize::from(header & 0x7fff);
            let block_start = self.next.checked_add(2).ok_or(Damaged)?;
            let block = slice(self.image, block_start, size)?;
            let got = if header & 0x8000 != 0 {
                self.data.extend_from_slice(block);
                block.len()
            } else {
                let unpacked = unpack(block, META)?;
                let n = unpacked.len();
                self.data.extend(unpacked);
                n
            };
            if size == 0 {
                return Err(Damaged);
            }
            prev_short = got < META;
            self.next = block_start.checked_add(size).ok_or(Damaged)?;
        }
        let out = self.data[self.at..end].to_vec();
        self.at = end;
        Ok(out)
    }
}

/// An inode's kind and content.
enum Node {
    Directory {
        block: usize,
        offset: usize,
        size: usize,
    },
    File {
        start: usize,
        fragment: u32,
        offset: usize,
        size: usize,
        blocks: Vec<u32>,
    },
    Other,
}

/// Logitech's root file system image.
pub struct Image<'a> {
    data: &'a [u8],
    block: usize,
    root: u64,
    inodes: usize,
    directories: usize,
    fragments: usize,
    fragment_count: u32,
}

impl<'a> Image<'a> {
    pub fn open(data: &'a [u8]) -> Result<Self> {
        if !data.starts_with(b"hsqs") {
            return Err(ImageError::NotSquashfs);
        }
        if u16_at(data, 20)? != LZMA || u16_at(data, 28)? != 4 {
            return Err(ImageError::OtherSystem);
        }
        let block = u32_at(data, 12)? as usize;
        if !(4096..=1024 * 1024).contains(&block) || !block.is_power_of_two() {
            return Err(Damaged);
        }
        Ok(Self {
            data,
            block,
            root: u64::from_le_bytes(bytes(data, 32)?),
            inodes: offset_at(data, 64)?,
            directories: offset_at(data, 72)?,
            fragments: offset_at(data, 80)?,
            fragment_count: u32_at(data, 16)?,
        })
    }

    fn node(&self, reference: u64) -> Result<Node> {
        let block = usize::try_from(reference >> 16).map_err(|_| Damaged)?;
        let block = self.inodes.checked_add(block).ok_or(Damaged)?;
        let mut meta = Meta::new(self.data, block, (reference & 0xffff) as usize);
        let kind = u16_at(&meta.take(16)?, 0)?;
        Ok(match kind {
            1 => {
                let d = meta.take(16)?;
                Node::Directory {
                    block: u32_at(&d, 0)? as usize,
                    size: usize::from(u16_at(&d, 8)?),
                    offset: usize::from(u16_at(&d, 10)?),
                }
            }
            8 => {
                let d = meta.take(24)?;
                Node::Directory {
                    size: u32_at(&d, 4)? as usize,
                    block: u32_at(&d, 8)? as usize,
                    offset: usize::from(u16_at(&d, 18)?),
                }
            }
            2 | 9 => {
                let (start, size, fragment, offset) = if kind == 2 {
                    let f = meta.take(16)?;
                    (
                        u32_at(&f, 0)? as usize,
                        u32_at(&f, 12)? as usize,
                        u32_at(&f, 4)?,
                        u32_at(&f, 8)? as usize,
                    )
                } else {
                    let f = meta.take(40)?;
                    (
                        offset_at(&f, 0)?,
                        offset_at(&f, 8)?,
                        u32_at(&f, 28)?,
                        u32_at(&f, 32)? as usize,
                    )
                };
                if size > MAX_FILE {
                    return Err(Damaged);
                }
                let count = if fragment == NO_FRAGMENT {
                    size.div_ceil(self.block)
                } else {
                    size / self.block
                };
                let sizes = meta.take(count * 4)?;
                Node::File {
                    start,
                    fragment,
                    offset,
                    size,
                    blocks: (0..count)
                        .map(|i| u32_at(&sizes, i * 4))
                        .collect::<Result<_>>()?,
                }
            }
            _ => Node::Other,
        })
    }

    /// The inode of `name` in a directory.
    fn entry(&self, block: usize, offset: usize, size: usize, name: &str) -> Result<Option<u64>> {
        let block = self.directories.checked_add(block).ok_or(Damaged)?;
        let mut meta = Meta::new(self.data, block, offset);
        // The size counts three bytes for "." and "..", which are not stored.
        let mut left = size.saturating_sub(3);
        while left > 0 {
            let header = meta.take(12)?;
            left = left.checked_sub(12).ok_or(Damaged)?;
            let (count, start) = (u32_at(&header, 0)?, u32_at(&header, 4)?);
            if count >= 256 {
                return Err(Damaged);
            }
            for _ in 0..=count {
                let entry = meta.take(8)?;
                let found = meta.take(usize::from(u16_at(&entry, 6)?) + 1)?;
                left = left.checked_sub(8 + found.len()).ok_or(Damaged)?;
                if found == name.as_bytes() {
                    return Ok(Some(u64::from(start) << 16 | u64::from(u16_at(&entry, 0)?)));
                }
            }
        }
        Ok(None)
    }

    /// A data block or a fragment block: its size word has bit 24 set when it is stored as it is.
    fn data_block(&self, at: usize, word: u32, max: usize) -> Result<Vec<u8>> {
        let block = slice(self.data, at, (word & 0xff_ffff) as usize)?;
        if word & (1 << 24) != 0 {
            return Ok(block.to_vec());
        }
        unpack(block, max)
    }

    /// The content of the file at `path`, such as `lib/firmware/csr8811-a08.psr`.
    pub fn read(&self, path: &str) -> Result<Vec<u8>> {
        let missing = || ImageError::NotFound(path.to_owned());
        let mut node = self.node(self.root)?;
        for name in path.split('/').filter(|n| !n.is_empty()) {
            let Node::Directory {
                block,
                offset,
                size,
            } = node
            else {
                return Err(missing());
            };
            let found = self.entry(block, offset, size, name)?.ok_or_else(missing)?;
            node = self.node(found)?;
        }
        let Node::File {
            start,
            fragment,
            offset,
            size,
            blocks,
        } = node
        else {
            return Err(missing());
        };
        let mut out = Vec::with_capacity(size);
        let mut at = start;
        for word in blocks {
            let want = (size - out.len()).min(self.block);
            if word == 0 {
                out.resize(out.len() + want, 0); // a hole
                continue;
            }
            let data = self.data_block(at, word, want)?;
            out.extend_from_slice(slice(&data, 0, want)?);
            at = at.checked_add((word & 0xff_ffff) as usize).ok_or(Damaged)?;
        }
        if fragment != NO_FRAGMENT {
            if fragment >= self.fragment_count {
                return Err(Damaged);
            }
            // The table lists its metadata blocks, 512 fragments of 16 bytes in each.
            let index = fragment as usize;
            let table_off = (index / 512)
                .checked_mul(8)
                .and_then(|o| self.fragments.checked_add(o))
                .ok_or(Damaged)?;
            let table = offset_at(self.data, table_off)?;
            let entry = Meta::new(self.data, table, index % 512 * 16).take(16)?;
            let want = size - out.len();
            let end = offset.checked_add(want).ok_or(Damaged)?;
            if end > self.block {
                return Err(Damaged);
            }
            let data = self.data_block(offset_at(&entry, 0)?, u32_at(&entry, 8)?, end)?;
            out.extend_from_slice(slice(&data, offset, want)?);
        }
        if out.len() != size {
            return Err(Damaged);
        }
        Ok(out)
    }
}

/// Small images for tests, written without compression. No Logitech file is used.
#[cfg(test)]
pub mod fixture {
    fn meta(data: &[u8]) -> Vec<u8> {
        let mut out = (0x8000 | data.len() as u16).to_le_bytes().to_vec();
        out.extend_from_slice(data);
        out
    }

    /// An image with these files in `lib/firmware`, as Logitech's is laid out.
    pub fn firmware_image(files: &[(&str, &[u8])]) -> Vec<u8> {
        let mut image = vec![0; 96];
        let mut inodes = Vec::new();
        let mut entries = Vec::new();
        let mut fragment = Vec::new();
        let head = |kind: u16| {
            let mut inode = kind.to_le_bytes().to_vec();
            inode.resize(16, 0);
            inode
        };
        let entry = |inode: usize, kind: u16, name: &str| {
            let mut e = (inode as u16).to_le_bytes().to_vec();
            e.extend([0, 0]);
            e.extend(kind.to_le_bytes());
            e.extend((name.len() as u16 - 1).to_le_bytes());
            e.extend(name.as_bytes());
            e
        };
        for (name, data) in files {
            entries.push(entry(inodes.len(), 2, name));
            inodes.extend(head(2));
            for word in [0, 0, fragment.len() as u32, data.len() as u32] {
                inodes.extend(word.to_le_bytes());
            }
            fragment.extend_from_slice(data);
        }
        let mut directories = Vec::new();
        let mut directory = |inodes: &mut Vec<u8>, entries: &[Vec<u8>]| {
            let offset = directories.len();
            for word in [entries.len() as u32 - 1, 0, 0] {
                directories.extend(word.to_le_bytes());
            }
            directories.extend(entries.concat());
            let at = inodes.len();
            inodes.extend(head(1));
            inodes.extend([0; 8]);
            inodes.extend((directories.len() as u16 - offset as u16 + 3).to_le_bytes());
            inodes.extend((offset as u16).to_le_bytes());
            inodes.extend([0; 4]);
            at
        };
        let firmware = directory(&mut inodes, &entries);
        let lib = directory(&mut inodes, &[entry(firmware, 1, "firmware")]);
        let root = directory(&mut inodes, &[entry(lib, 1, "lib")]);
        let fragment_at = image.len() as u64;
        image.extend(&fragment);
        let inodes_at = image.len() as u64;
        image.extend(meta(&inodes));
        let directories_at = image.len() as u64;
        image.extend(meta(&directories));
        let entry_at = image.len() as u64;
        let mut e = fragment_at.to_le_bytes().to_vec();
        e.extend((fragment.len() as u32 | 1 << 24).to_le_bytes());
        e.extend([0; 4]);
        image.extend(meta(&e));
        let fragments_at = image.len() as u64;
        image.extend(entry_at.to_le_bytes());
        image[..4].copy_from_slice(b"hsqs");
        image[12..16].copy_from_slice(&(128 * 1024u32).to_le_bytes());
        image[16..20].copy_from_slice(&1u32.to_le_bytes());
        image[20..22].copy_from_slice(&2u16.to_le_bytes());
        image[28..30].copy_from_slice(&4u16.to_le_bytes());
        image[32..40].copy_from_slice(&(root as u64).to_le_bytes());
        image[64..72].copy_from_slice(&inodes_at.to_le_bytes());
        image[72..80].copy_from_slice(&directories_at.to_le_bytes());
        image[80..88].copy_from_slice(&fragments_at.to_le_bytes());
        image
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const NAME: &str = "lib/firmware/a.psr";

    #[test]
    fn files_are_found_by_path() {
        let image = fixture::firmware_image(&[("a.psr", b"first"), ("b.psr", b"second")]);
        let image = Image::open(&image).unwrap();
        assert_eq!(image.read(NAME).unwrap(), b"first");
        assert_eq!(image.read("/lib/firmware/b.psr").unwrap(), b"second");
        for path in [
            "lib/firmware/c.psr",
            "lib/firmware",
            "lib/firmware/a.psr/x",
            "etc",
        ] {
            assert_eq!(image.read(path), Err(ImageError::NotFound(path.to_owned())));
        }
    }

    #[test]
    fn other_files_are_refused() {
        assert_eq!(Image::open(b"").err(), Some(ImageError::NotSquashfs));
        assert_eq!(Image::open(b"hsqs").err(), Some(Damaged));
        let mut xz = fixture::firmware_image(&[("a.psr", b"first")]);
        xz[20] = 4; // Harmony-NG's own root file system
        assert_eq!(Image::open(&xz).err(), Some(ImageError::OtherSystem));
    }

    #[test]
    fn a_damaged_image_never_panics() {
        let good = fixture::firmware_image(&[("a.psr", b"first"), ("b.psr", b"second")]);
        for end in 0..good.len() {
            let _ = Image::open(&good[..end]).and_then(|i| i.read(NAME));
        }
        for at in 0..good.len() {
            for value in [0, 0x7f, 0xff] {
                let mut bad = good.clone();
                bad[at] = value;
                let _ = Image::open(&bad).and_then(|i| i.read(NAME));
            }
        }
    }

    /// "Harmony-NG " forty times, as `xz --format=raw --lzma1=lc=1,lp=2,pb=2` packs it, behind
    /// the five header bytes of Logitech's blocks.
    #[test]
    fn logitech_lzma_blocks_unpack() {
        let packed = [
            0x6d, 0x00, 0x00, 0x00, 0x01, 0x00, 0x24, 0x18, 0x4a, 0x46, 0xd3, 0xb2, 0x6d, 0xcd,
            0x1a, 0x12, 0xc3, 0xfb, 0xb2, 0xe3, 0x5e, 0x98, 0x6c, 0x9a, 0x89, 0xff, 0xff, 0xfc,
            0x49, 0x60, 0x00,
        ];
        let plain = b"Harmony-NG ".repeat(40);
        assert_eq!(unpack(&packed, plain.len()).unwrap(), plain);
        assert_eq!(unpack(&packed[..4], 64), Err(Damaged));
    }

    #[test]
    fn fragment_table_offset_overflow_returns_damaged_without_panic() {
        let mut img = fixture::firmware_image(&[("a.psr", b"first")]);
        // Force a file inode pointing at fragment index 512, fragment_count = 513,
        // and fragments table offset near u64::MAX so self.fragments + (512 / 512) * 8 overflows.
        img[16..20].copy_from_slice(&513u32.to_le_bytes());
        img[80..88].copy_from_slice(&(u64::MAX - 4).to_le_bytes());
        let inode_table = u64::from_le_bytes(img[64..72].try_into().unwrap()) as usize;
        // Locate the first regular file inode (type 2) in the fixture's uncompressed inode metadata.
        let meta_start = inode_table + 2;
        let meta_len =
            (u16::from_le_bytes([img[inode_table], img[inode_table + 1]]) & 0x7fff) as usize;
        let meta = &mut img[meta_start..meta_start + meta_len];
        let mut patched = false;
        for pos in 0..meta.len().saturating_sub(32) {
            let kind = u16::from_le_bytes([meta[pos], meta[pos + 1]]);
            let frag = u32::from_le_bytes(meta[pos + 20..pos + 24].try_into().unwrap());
            let fsize = u32::from_le_bytes(meta[pos + 28..pos + 32].try_into().unwrap());
            if kind == 2 && frag == 0 && fsize == 5 {
                meta[pos + 20..pos + 24].copy_from_slice(&512u32.to_le_bytes());
                patched = true;
                break;
            }
        }
        assert!(patched, "fixture file inode not found");
        assert_eq!(Image::open(&img).unwrap().read(NAME), Err(Damaged));
    }

    #[test]
    fn truncated_middle_metadata_block_returns_damaged() {
        let mut data = Vec::new();
        // First metadata block: uncompressed, 16 bytes (< META), followed by a second block.
        data.extend_from_slice(&(0x8000u16 | 16u16).to_le_bytes());
        data.extend_from_slice(&[0xAA; 16]);
        data.extend_from_slice(&(0x8000u16 | 16u16).to_le_bytes());
        data.extend_from_slice(&[0xBB; 16]);
        let mut meta = Meta::new(&data, 0, 0);
        assert_eq!(meta.take(20), Err(Damaged));
    }

    /// `HNG_TEST_ROOT_BIN`: the `root.bin` of a real backup. Only sizes are printed.
    #[test]
    #[ignore = "needs the root.bin of a private backup"]
    fn a_real_backup() {
        let data = std::fs::read(std::env::var_os("HNG_TEST_ROOT_BIN").unwrap()).unwrap();
        let image = Image::open(&data).unwrap();
        for name in super::STOCK_FIRMWARE {
            let file = image.read(&format!("lib/firmware/{name}")).unwrap();
            println!("{name}: {} bytes", file.len());
        }
    }
}
