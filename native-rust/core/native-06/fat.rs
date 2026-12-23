//! Immutable copies of an exclusively held, bounded NOR range on volume zero.
//! The caller validates the embedded stream ID and generation before put.
//! Filename collisions are resolved by comparing the complete range, not a
//! prefix, CRC or filename. The source must remain stable through verification.
//!
//! VolumeManager::device invalidates the library block cache (0.10.0).
//! Reopening does not invalidate a card's own cache or prove power-loss
//! durability. Use a healthy FAT volume with exclusive access. After card I/O
//! errors retain the source, reinitialize the device and check the filesystem
//! before retrying. No automatic repair, overwrite, erase or deletion here.
use crate::Archive;
use embedded_sdmmc::{
    BlockDevice, Directory, Error, File, Mode, TimeSource, VolumeIdx, VolumeManager,
};
use wf_native_design::journal::{Io, Storage};

pub const ATTEMPTS: u8 = 8;
type Root<'a, D, T> = Directory<'a, D, T, 4, 4, 1>;
pub struct FatArchive<'a, D: BlockDevice, T: TimeSource> {
    vm: &'a VolumeManager<D, T, 4, 4, 1>,
}

/// An exact copy of a NOR range. Reads are bounded by actual file length.
pub struct CopyReader<'a, D: BlockDevice, T: TimeSource>(File<'a, D, T, 4, 4, 1>);
impl<D: BlockDevice, T: TimeSource> Storage for CopyReader<'_, D, T> {
    fn nor_torn_bits(&self) -> bool {
        true
    }
    fn capacity(&self) -> usize {
        self.0.length() as usize
    }
    fn read(&mut self, at: usize, mut out: &mut [u8]) -> Result<(), Io> {
        if at.checked_add(out.len()).ok_or(Io)? > self.capacity() {
            return Err(Io);
        }
        if out.is_empty() {
            return Ok(());
        }
        self.0
            .seek_from_start(at.try_into().map_err(|_| Io)?)
            .map_err(|_| Io)?;
        while !out.is_empty() {
            let n = self.0.read(out).map_err(|_| Io)?;
            if n == 0 {
                return Err(Io);
            }
            out = &mut out[n..];
        }
        Ok(())
    }
    fn program(&mut self, _: usize, _: &[u8]) -> Result<(), Io> {
        Err(Io)
    }
    fn sync(&mut self) -> Result<(), Io> {
        Ok(())
    }
}

fn name(mut generation: u32, attempt: u8) -> Result<[u8; 12], Io> {
    if attempt >= ATTEMPTS {
        return Err(Io);
    }
    let mut s = *b"00000000.WF0";
    for d in s[..8].iter_mut().rev() {
        *d = b"0123456789ABCDEF"[(generation & 15) as usize];
        generation >>= 4;
    }
    s[11] += attempt;
    Ok(s)
}

fn equal(src: &mut impl Storage, copy: &mut impl Storage, len: usize) -> Result<bool, Io> {
    if copy.capacity() != len {
        return Ok(false);
    }
    let mut a = [0; 512];
    let mut b = [0; 512];
    for at in (0..len).step_by(512) {
        let n = (len - at).min(512);
        src.read(at, &mut a[..n])?;
        copy.read(at, &mut b[..n])?;
        if a[..n] != b[..n] {
            return Ok(false);
        }
    }
    Ok(true)
}

impl<'a, D: BlockDevice, T: TimeSource> FatArchive<'a, D, T> {
    pub fn new(vm: &'a VolumeManager<D, T, 4, 4, 1>) -> Self {
        Self { vm }
    }
    fn root<R>(&self, action: impl FnOnce(&Root<'_, D, T>) -> Result<R, Io>) -> Result<R, Io> {
        self.vm.device(|_| ());
        let vol = self.vm.open_volume(VolumeIdx(0)).map_err(|_| Io)?;
        let dir = vol.open_root_dir().map_err(|_| Io)?;
        let result = action(&dir);
        dir.close().map_err(|_| Io)?;
        vol.close().map_err(|_| Io)?;
        result
    }
    fn inspect<R>(
        &self,
        dir: &Root<'_, D, T>,
        path: &str,
        read: impl FnOnce(&mut CopyReader<'_, D, T>) -> Result<R, Io>,
    ) -> Result<R, Io> {
        self.vm.device(|_| ());
        let mut reader = CopyReader(dir.open_file_in_dir(path, Mode::ReadOnly).map_err(|_| Io)?);
        let result = read(&mut reader);
        reader.0.close().map_err(|_| Io)?;
        result
    }
    /// A slot may be incomplete or from another stream. Validate length,
    /// stream, generation and replay inside the callback. Publish only after Ok.
    pub fn with_copy<R>(
        &mut self,
        generation: u32,
        attempt: u8,
        read: impl FnOnce(&mut CopyReader<'_, D, T>) -> Result<R, Io>,
    ) -> Result<R, Io> {
        let bytes = name(generation, attempt)?;
        let path = core::str::from_utf8(&bytes).map_err(|_| Io)?;
        self.root(|dir| self.inspect(dir, path, read))
    }
}

impl<D: BlockDevice, T: TimeSource> Archive for FatArchive<'_, D, T> {
    fn put(&mut self, _stream: u64, generation: u32, src: &mut impl Storage) -> Result<(), Io> {
        let len = src.capacity();
        if len == 0 || u32::try_from(len).is_err() {
            return Err(Io);
        }
        self.root(|dir| {
            let mut free = None;
            for attempt in 0..ATTEMPTS {
                let bytes = name(generation, attempt)?;
                let path = core::str::from_utf8(&bytes).map_err(|_| Io)?;
                // open_file_in_dir alone can collapse a lookup error into NotFound.
                match dir.find_directory_entry(path) {
                    Err(Error::NotFound) => {
                        if free.is_none() {
                            free = Some(bytes);
                        }
                    }
                    Err(_) => return Err(Io),
                    Ok(e) if e.size as usize != len => continue,
                    Ok(_) => {
                        if self.inspect(dir, path, |copy| equal(src, copy, len))? {
                            return Ok(());
                        }
                    }
                }
            }
            let bytes = free.ok_or(Io)?;
            let path = core::str::from_utf8(&bytes).map_err(|_| Io)?;
            let file = dir
                .open_file_in_dir(path, Mode::ReadWriteCreate)
                .map_err(|_| Io)?;
            let mut buf = [0; 512];
            for at in (0..len).step_by(512) {
                let chunk = &mut buf[..(len - at).min(512)];
                src.read(at, chunk)?;
                file.write(chunk).map_err(|_| Io)?;
            }
            file.flush().map_err(|_| Io)?;
            file.close().map_err(|_| Io)?;
            if self.inspect(dir, path, |copy| equal(src, copy, len))? {
                Ok(())
            } else {
                Err(Io)
            }
        })
    }
}
#[cfg(test)]
#[path = "fat_tests.rs"]
pub(crate) mod tests;
