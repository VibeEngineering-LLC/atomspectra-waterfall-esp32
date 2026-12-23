use crate::Archive;
use core::cell::RefCell;
use embedded_storage::nor_flash::MultiwriteNorFlash;
use wf_native_design::{
    Error, Memory, Recorder, StreamId, checkpoint,
    journal::{self, Io, Storage, crc},
};
use wf_native_io::media::Region;

const SECTOR: usize = 4096;
const MARK: [u8; 4] = [0; 4];
const H: usize = 256;
pub const fn span(bytes: usize) -> usize {
    bytes / (2 * SECTOR) * SECTOR
}
pub const fn tail_offset(n: usize) -> usize {
    SECTOR + H + checkpoint::size(n)
}

struct Window<'a, S> {
    io: &'a RefCell<S>,
    start: usize,
    len: usize,
    writable: bool,
}
impl<S: Storage> Window<'_, S> {
    fn at(&self, i: usize, n: usize) -> Result<usize, Io> {
        if i.checked_add(n).ok_or(Io)? > self.len {
            return Err(Io);
        }
        self.start.checked_add(i).ok_or(Io)
    }
    fn blank(&mut self, at: usize) -> Result<bool, Io> {
        let mut buf = [0; 256];
        for i in (at..self.len).step_by(buf.len()) {
            let n = (self.len - i).min(buf.len());
            self.read(i, &mut buf[..n])?;
            if buf[..n].iter().any(|&v| v != 255) {
                return Ok(false);
            }
        }
        Ok(true)
    }
}
impl<S: Storage> Storage for Window<'_, S> {
    fn nor_torn_bits(&self) -> bool {
        true
    }
    fn capacity(&self) -> usize {
        self.len
    }
    fn read(&mut self, a: usize, b: &mut [u8]) -> Result<(), Io> {
        self.io
            .try_borrow_mut()
            .map_err(|_| Io)?
            .read(self.at(a, b.len())?, b)
    }
    fn program(&mut self, a: usize, b: &[u8]) -> Result<(), Io> {
        if !self.writable {
            return Err(Io);
        }
        self.io
            .try_borrow_mut()
            .map_err(|_| Io)?
            .program(self.at(a, b.len())?, b)
    }
    fn sync(&mut self) -> Result<(), Io> {
        self.io.try_borrow_mut().map_err(|_| Io)?.sync()
    }
}

fn header(n: usize, id: StreamId, g: u32, bytes: usize) -> [u8; 32] {
    let mut b = [0; 32];
    b[..4].copy_from_slice(b"WFB1");
    b[4..8].copy_from_slice(&(n as u32).to_le_bytes());
    b[8..16].copy_from_slice(&id.0.to_le_bytes());
    b[16..20].copy_from_slice(&g.to_le_bytes());
    b[20..24].copy_from_slice(&(!g).to_le_bytes());
    b[24..28].copy_from_slice(&(bytes as u32).to_le_bytes());
    let c = !crc(!0, &b[..28]);
    b[28..].copy_from_slice(&c.to_le_bytes());
    b
}
fn inspect(s: &mut impl Storage, n: usize, id: StreamId) -> Result<Option<u32>, Error> {
    let mut marker = [0; 4];
    s.read(0, &mut marker)?;
    if marker != MARK {
        return Ok(None);
    }
    let mut h = [0; 32];
    s.read(SECTOR, &mut h)?;
    let g = u32::from_le_bytes(h[16..20].try_into().map_err(|_| Error::Format)?);
    if h != header(n, id, g, s.capacity()) {
        return Err(Error::Corrupt);
    }
    Ok(Some(g))
}
fn publish(s: &mut impl Storage, n: usize, id: StreamId, g: u32) -> Result<(), Error> {
    let h = header(n, id, g, s.capacity());
    s.program(SECTOR, &h)?;
    s.sync()?;
    let mut check = [0; 32];
    s.read(SECTOR, &mut check)?;
    if check != h {
        return Err(Error::Corrupt);
    }
    s.program(0, &MARK)?;
    s.sync()?;
    if inspect(s, n, id)? != Some(g) {
        return Err(Error::Corrupt);
    }
    Ok(())
}

pub struct Pool<F> {
    region: RefCell<Region<F>>,
    id: StreamId,
}
impl<F: MultiwriteNorFlash> Pool<F> {
    pub fn checked(f: F, encrypted: bool) -> Result<Self, Io> {
        let (region, id) = waterfall::checked_rotation(f, encrypted)?;
        Ok(Self {
            region: RefCell::new(region),
            id,
        })
    }
    pub fn id(&self) -> StreamId {
        self.id
    }
    pub fn into_inner(self) -> F {
        self.region.into_inner().into_inner()
    }
    pub fn mount<const N: usize>(&mut self) -> Result<Bank<'_, F, N>, Error> {
        let bytes = span(self.region.get_mut().capacity());
        if self.id.0 == 0
            || F::ERASE_SIZE != SECTOR
            || checkpoint::size(N) == 0
            || bytes < tail_offset(N) + journal::stride(N)
        {
            return Err(Error::Geometry);
        }
        let mut bank = Active {
            pool: self,
            bytes,
            g: 0,
            selected: true,
        };
        let a = inspect(&mut bank.whole(0, false), N, self.id)?;
        let b = inspect(&mut bank.whole(1, false), N, self.id)?;
        if a.is_some_and(|x| x % 2 != 0) || b.is_some_and(|x| x % 2 != 1) {
            return Err(Error::Corrupt);
        }
        bank.g = match (a, b) {
            (Some(x), Some(y)) if x.abs_diff(y) == 1 => x.max(y),
            (Some(x), None) | (None, Some(x)) => {
                // Losing only the marker of a newer populated bank must
                // never roll back to a shorter prefix. An interrupted
                // publication by construction has an erased tail.
                let mut other = bank.whole(x ^ 1, false);
                let mut h = [0; 32];
                other.read(SECTOR, &mut h)?;
                let y = u32::from_le_bytes(h[16..20].try_into().map_err(|_| Error::Format)?);
                if (x == 0 || (y > x && h == header(N, self.id, y, bytes)))
                    && !other.blank(tail_offset(N))?
                {
                    return Err(Error::Corrupt);
                }
                x
            }
            (None, None) => {
                // On the first boot only an interrupted initial header is admissible.
                let mut init = bank.whole(0, true);
                if !init.blank(SECTOR + 32)? || !bank.whole(1, false).blank(0)? {
                    return Err(Error::AlreadyUsed);
                }
                let mut marker_space = Window {
                    io: &self.region,
                    start: 0,
                    len: SECTOR,
                    writable: false,
                };
                if !marker_space.blank(4)? {
                    return Err(Error::Corrupt);
                }
                let mut h = [0; 32];
                init.read(SECTOR, &mut h)?;
                if !h
                    .iter()
                    .zip(header(N, self.id, 0, bytes))
                    .all(|(&x, y)| x & y == y)
                {
                    return Err(Error::Corrupt);
                }
                publish(&mut init, N, self.id, 0)?;
                0
            }
            _ => return Err(Error::Corrupt),
        };
        Ok(Bank(bank))
    }
}
struct Active<'p, F, const N: usize> {
    pool: &'p Pool<F>,
    bytes: usize,
    g: u32,
    selected: bool,
}
impl<'p, F: MultiwriteNorFlash, const N: usize> Active<'p, F, N> {
    fn whole(&self, g: u32, writable: bool) -> Window<'p, Region<F>> {
        Window {
            io: &self.pool.region,
            start: self.bytes * (g % 2) as usize,
            len: self.bytes,
            writable,
        }
    }
    fn tail(&self) -> Window<'p, Region<F>> {
        let mut w = self.whole(self.g, true);
        w.start += tail_offset(N);
        w.len -= tail_offset(N);
        w
    }
    fn point(&self, g: u32, writable: bool) -> Window<'p, Region<F>> {
        let mut w = self.whole(g, writable);
        w.start += SECTOR + H;
        w.len = checkpoint::size(N);
        w
    }

    pub fn open<'a>(&'a mut self, mem: &'a mut Memory<N>) -> Result<Recorder<'a, Self, N>, Error> {
        if !self.selected {
            return Err(Error::Reopen);
        }
        let id = self.pool.id;
        if self.g == 0 {
            Recorder::open_or_resume(self, mem, id)
        } else {
            let mut p = self.point(self.g, false);
            Recorder::open_checkpoint(self, mem, id, &mut p)
        }
    }
    pub fn rotate(r: &mut Recorder<'_, Self, N>, archive: &mut impl Archive) -> Result<(), Error> {
        r.rotate_with(|s, save| {
            let id = s.pool.id;
            let next = s.g.checked_add(1).ok_or(Error::Full)?;
            if inspect(&mut s.whole(s.g, false), N, id)? != Some(s.g) {
                return Err(Error::Corrupt);
            }
            // The active bank stays unchanged until the next checkpoint is durable.
            archive.put(id.0, s.g, &mut s.whole(s.g, false))?;
            let mut target = s.whole(next, true);
            if let Some(old) = inspect(&mut target, N, id)? {
                if old.checked_add(1) != Some(s.g) {
                    return Err(Error::Corrupt);
                }
                archive.put(id.0, old, &mut s.whole(old, false))?;
            }
            if !target.blank(0)? {
                // Marker gets its own sector. Never erase payload while the old
                // marker might still be accepted.
                let mut flash = s.pool.region.try_borrow_mut().map_err(|_| Error::Io)?;
                flash.erase_one(target.start)?;
                flash.sync()?;
                let mut m = [0; 4];
                flash.read(target.start, &mut m)?;
                if m != [255; 4] {
                    return Err(Error::Io);
                }
                for at in (SECTOR..s.bytes).step_by(SECTOR) {
                    flash.erase_one(target.start + at)?
                }
                flash.sync()?;
                drop(flash);
                if !target.blank(0)? {
                    return Err(Error::Io);
                }
            }
            save(&mut s.point(next, true))?;
            // A lost acknowledgement may hide a committed generation.
            s.selected = false;
            publish(&mut target, N, id, next)?;
            s.g = next;
            s.selected = true;
            Ok(())
        })
    }
}
impl<F: MultiwriteNorFlash, const N: usize> Storage for Active<'_, F, N> {
    fn nor_torn_bits(&self) -> bool {
        true
    }
    fn capacity(&self) -> usize {
        self.bytes - tail_offset(N)
    }
    fn read(&mut self, a: usize, b: &mut [u8]) -> Result<(), Io> {
        if !self.selected {
            return Err(Io);
        }
        self.tail().read(a, b)
    }
    fn program(&mut self, a: usize, b: &[u8]) -> Result<(), Io> {
        if !self.selected {
            return Err(Io);
        }
        self.tail().program(a, b)
    }
    fn sync(&mut self) -> Result<(), Io> {
        if !self.selected {
            return Err(Io);
        }
        self.tail().sync()
    }
}

#[cfg(test)]
#[path = "bank_tests.rs"]
mod tests;

use wf_native_design::{
    Key, Stamp, View,
    pipeline::{Progress, Worker},
};
/// Keep raw Storage and Recorder::rotate_with inaccessible to callers.
pub struct Bank<'p, F, const N: usize>(Active<'p, F, N>);
pub struct Session<'a, 'p, F: MultiwriteNorFlash, const N: usize>(
    Recorder<'a, Active<'p, F, N>, N>,
);
impl<'p, F: MultiwriteNorFlash, const N: usize> Bank<'p, F, N> {
    pub fn generation(&self) -> u32 {
        self.0.g
    }
    pub fn capacity(&self) -> usize {
        self.0.capacity()
    }
    pub fn open<'a>(&'a mut self, m: &'a mut Memory<N>) -> Result<Session<'a, 'p, F, N>, Error> {
        self.0.open(m).map(Session)
    }
    pub fn rotate(r: &mut Session<'_, 'p, F, N>, archive: &mut impl Archive) -> Result<(), Error> {
        Active::rotate(&mut r.0, archive)
    }
}
impl<F: MultiwriteNorFlash, const N: usize> Session<'_, '_, F, N> {
    pub fn read(&self, k: Option<Key>) -> Result<View<'_, N>, Error> {
        self.0.read(k)
    }
    pub fn commit(&mut self, s: Stamp, b: &[u32; N]) -> Result<Key, Error> {
        self.0.commit(s, b)
    }
    pub fn bytes_used(&self) -> usize {
        self.0.bytes_used()
    }
    pub fn poll_one(&mut self, w: &mut Worker<'_, '_, N>) -> Progress {
        w.poll_one(&mut self.0)
    }
}
use crate::fat::{CopyReader, FatArchive};
use embedded_sdmmc::{BlockDevice, TimeSource};
impl<D: BlockDevice, T: TimeSource> Storage for &mut CopyReader<'_, D, T> {
    fn capacity(&self) -> usize {
        (**self).capacity()
    }
    fn read(&mut self, i: usize, b: &mut [u8]) -> Result<(), Io> {
        (**self).read(i, b)
    }
    fn program(&mut self, _: usize, _: &[u8]) -> Result<(), Io> {
        Err(Io)
    }
    fn sync(&mut self) -> Result<(), Io> {
        Ok(())
    }
}
impl<F: MultiwriteNorFlash, const N: usize> Bank<'_, F, N> {
    /// All callbacks are provisional until the final key and every boundary
    /// have been checked. The attempt selector must refer to a stable archive.
    pub fn history<D: BlockDevice, T: TimeSource>(
        &mut self,
        mem: &mut Memory<N>,
        archive: &mut FatArchive<'_, D, T>,
        mut attempt: impl FnMut(u32) -> u8,
        expected: Key,
        mut visit: impl FnMut(View<'_, N>),
    ) -> Result<(), Error> {
        let b = &self.0;
        if !b.selected {
            return Err(Error::Reopen);
        }
        let id = b.pool.id;
        if expected.stream != id {
            return Err(Error::Stale);
        }
        let mut replay = checkpoint::Replay::new(mem, id);
        for g in 0..b.g {
            archive.with_copy(g, attempt(g), |reader| {
                if reader.capacity() != b.bytes
                    || inspect(reader, N, id).map_err(|_| Io)? != Some(g)
                {
                    return Err(Io);
                }
                let io = RefCell::new(reader);
                let mut cp = Window {
                    io: &io,
                    start: SECTOR + H,
                    len: checkpoint::size(N),
                    writable: false,
                };
                let mut tail = Window {
                    io: &io,
                    start: tail_offset(N),
                    len: b.capacity(),
                    writable: false,
                };
                replay
                    .push(
                        &mut tail,
                        if g == 0 { None } else { Some(&mut cp) },
                        &mut visit,
                    )
                    .map_err(|_| Io)
            })?;
        }
        if inspect(&mut b.whole(b.g, false), N, id)? != Some(b.g) {
            return Err(Error::Corrupt);
        }
        let mut cp = b.point(b.g, false);
        replay.push(
            &mut b.tail(),
            if b.g == 0 { None } else { Some(&mut cp) },
            visit,
        )?;
        replay.read(expected)?;
        Ok(())
    }
}
