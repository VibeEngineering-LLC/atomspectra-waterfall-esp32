use embedded_sdmmc::{BlockDevice, File, Mode, TimeSource, VolumeIdx, VolumeManager};
use embedded_storage::nor_flash::MultiwriteNorFlash;
use wf_native_design::{
    Key, Memory, Recorder, StreamId,
    journal::{Io, Storage},
};

/// Caller must reserve this sector range exclusively, outside firmware/partitions.
/// Requires synchronous unencrypted NOR, ordered completion, byte reads and word writes.
pub struct Region<F> {
    flash: F,
    start: u32,
    len: usize,
}
impl<F: MultiwriteNorFlash> Region<F> {
    pub fn reserved(flash: F, start: u32, len: u32) -> Result<Self, Io> {
        if F::READ_SIZE != 1
            || F::WRITE_SIZE != 4
            || F::ERASE_SIZE == 0
            || start == 0
            || len == 0
            || !(start as usize).is_multiple_of(F::ERASE_SIZE)
            || !(len as usize).is_multiple_of(F::ERASE_SIZE)
            || start.checked_add(len).ok_or(Io)? as usize > flash.capacity()
        {
            return Err(Io);
        }
        Ok(Self {
            flash,
            start,
            len: len as usize,
        })
    }
    fn addr(&self, at: usize, n: usize) -> Result<u32, Io> {
        if at.checked_add(n).ok_or(Io)? > self.len {
            return Err(Io);
        }
        Ok(self.start + at as u32)
    }
    /// Erases exactly one aligned sector inside this reserved region.
    /// Rotation must authorize reuse before invoking this operation.
    pub fn erase_one(&mut self,at:usize)->Result<(),Io>{
        if !at.is_multiple_of(F::ERASE_SIZE){return Err(Io)}
        let start=self.addr(at,F::ERASE_SIZE)?;
        self.flash.erase(start,start+F::ERASE_SIZE as u32).map_err(|_|Io)
    }
    /// Return false only before the first physical write. The first word
    /// has been read but is still untouched. Never abort a partial program.
    pub fn program_unless(
        &mut self,
        at: usize,
        mut data: &[u8],
        stop: impl Fn() -> bool,
    ) -> Result<bool, Io> {
        let initial = data.len();
        let mut a = self.addr(at, data.len())?;
        let mut tmp = [0xff; 256];
        while !data.is_empty() {
            let base = a & !3;
            let pos = (a - base) as usize;
            let n = data.len().min(256 - (a % 256) as usize);
            let word = &mut tmp[..(pos + n).next_multiple_of(4)];
            self.flash.read(base, word).map_err(|_| Io)?;
            for (prev, &next) in word[pos..pos + n].iter_mut().zip(data) {
                if *prev & next != next {
                    return Err(Io);
                }
                *prev = next;
            }
            if data.len() == initial && stop() {
                return Ok(false);
            }
            self.flash.write(base, word).map_err(|_| Io)?;
            a += n as u32;
            data = &data[n..];
        }
        Ok(true)
    }
    pub fn into_inner(self) -> F {
        self.flash
    }
}
impl<F: MultiwriteNorFlash> Storage for Region<F> {
    fn nor_torn_bits(&self) -> bool {
        true
    }
    fn capacity(&self) -> usize {
        self.len
    }
    fn read(&mut self, at: usize, out: &mut [u8]) -> Result<(), Io> {
        let a = self.addr(at, out.len())?;
        self.flash.read(a, out).map_err(|_| Io)
    }
    fn program(&mut self, at: usize, data: &[u8]) -> Result<(), Io> {
        self.program_unless(at, data, || false).map(|_| ())
    }
    fn sync(&mut self) -> Result<(), Io> {
        Ok(())
    }
}
type Fat<'a, D, T> = File<'a, D, T, 4, 4, 1>;
struct ReadOnly<'a, D: BlockDevice, T: TimeSource>(Fat<'a, D, T>);
impl<D: BlockDevice, T: TimeSource> Storage for ReadOnly<'_, D, T> {
    fn nor_torn_bits(&self) -> bool {
        true
    }
    fn capacity(&self) -> usize {
        self.0.length() as usize
    }
    fn read(&mut self, at: usize, mut out: &mut [u8]) -> Result<(), Io> {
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
/// Snapshot an idle, replayable WFR2 prefix. No source writes or erases.
/// Use an independent scratch Memory, never a published view.
pub fn archive<D: BlockDevice, T: TimeSource, const N: usize>(
    vm: &VolumeManager<D, T>,
    name: &str,
    src: &mut impl Storage,
    mem: &mut Memory<N>,
    id: StreamId,
) -> Result<Key, Io> {
    let (len, key) = {
        let r = Recorder::open(src, mem, id).map_err(|_| Io)?;
        (r.bytes_used(), r.read(None).map_err(|_| Io)?.key)
    };
    let vol = vm.open_volume(VolumeIdx(0)).map_err(|_| Io)?;
    let dir = vol.open_root_dir().map_err(|_| Io)?;
    let f = dir
        .open_file_in_dir(name, Mode::ReadWriteCreate)
        .map_err(|_| Io)?;
    let mut buf = [0; 512];
    for at in (0..len).step_by(512) {
        let b = &mut buf[..(len - at).min(512)];
        src.read(at, b)?;
        f.write(b).map_err(|_| Io)?;
    }
    f.flush().map_err(|_| Io)?;
    f.close().map_err(|_| Io)?;
    let mut copy = ReadOnly(dir.open_file_in_dir(name, Mode::ReadOnly).map_err(|_| Io)?);
    if copy.capacity() != len {
        return Err(Io);
    }
    let mut other = [0; 512];
    for at in (0..len).step_by(512) {
        let n = (len - at).min(512);
        src.read(at, &mut buf[..n])?;
        copy.read(at, &mut other[..n])?;
        if buf[..n] != other[..n] {
            return Err(Io);
        }
    }
    let r = Recorder::open(&mut copy, mem, id).map_err(|_| Io)?;
    if r.read(None).map_err(|_| Io)?.key != key {
        return Err(Io);
    }
    copy.0.close().map_err(|_| Io)?;
    Ok(key)
}
/// Stage callback results privately until this method returns Ok.
/// A partial archive must never silently replace a later checkpoint.
pub fn replay<D: BlockDevice, T: TimeSource, const N: usize>(
    vm: &VolumeManager<D, T>,
    name: &str,
    mem: &mut Memory<N>,
    expected: Key,
    visit: impl FnMut(wf_native_design::View<'_, N>),
) -> Result<(), Io> {
    let vol = vm.open_volume(VolumeIdx(0)).map_err(|_| Io)?;
    let dir = vol.open_root_dir().map_err(|_| Io)?;
    let mut copy = ReadOnly(dir.open_file_in_dir(name, Mode::ReadOnly).map_err(|_| Io)?);
    let mut r = Recorder::open(&mut copy, mem, expected.stream).map_err(|_| Io)?;
    r.read(Some(expected)).map_err(|_| Io)?;
    r.history(visit).map_err(|_| Io)?;
    copy.0.close().map_err(|_| Io)
}
