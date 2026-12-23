extern crate std;
use super::*;
use embedded_storage::nor_flash::{ErrorType, NorFlash, NorFlashErrorKind, ReadNorFlash};
use std::{vec, vec::Vec};
use wf_native_design::{DeviceUs, Epoch, Event, Evidence, FrameSeq, Key, RowId, Stamp};

const ID: StreamId = StreamId(0x2345_6789_0123_4567);
const SMALL: usize = 17;
const WIDTH: usize = 3 * SECTOR;

// A cut is modelled by returning an error after applying only selected bit
// transitions of the interrupted operation. No later NOR access is allowed.
#[derive(Clone)]
struct Nor {
    raw: Vec<u8>,
    trace: Vec<(bool, usize, usize)>,
    cut: Option<(usize, usize)>,
    dead: bool,
}
impl Nor {
    fn fresh(width: usize) -> Self {
        let mut raw = vec![255; 2 * width + 2 * SECTOR];
        raw[..SECTOR].fill(0xA7);
        raw[SECTOR + 2 * width..].fill(0xB5);
        Self {
            raw,
            trace: vec![],
            cut: None,
            dead: false,
        }
    }
    fn change(
        &mut self,
        start: usize,
        len: usize,
        program: Option<&[u8]>,
    ) -> Result<(), NorFlashErrorKind> {
        assert!(!self.dead);
        let op = self.trace.len();
        self.trace.push((program.is_none(), start, len));
        let mode = match self.cut {
            Some((n, m)) if n == op => {
                self.dead = true;
                m
            }
            _ => 255,
        };
        for (i, v) in self.raw[start..start + len].iter_mut().enumerate() {
            // 0..255: repeat one bit mask. 256+k: k complete bytes and one torn byte.
            let mask = if mode < 256 {
                mode as u8
            } else if i < mode - 256 {
                255
            } else if i == mode - 256 {
                0x5a
            } else {
                0
            };
            if let Some(data) = program {
                assert_eq!(*v & data[i], data[i]);
                *v &= data[i] | !mask;
            } else {
                *v |= mask;
            }
        }
        if self.dead {
            Err(NorFlashErrorKind::Other)
        } else {
            Ok(())
        }
    }
    fn restart(mut self) -> Self {
        self.trace.clear();
        self.dead = false;
        self.cut = None;
        self
    }
}
impl ErrorType for Nor {
    type Error = NorFlashErrorKind;
}
impl ReadNorFlash for Nor {
    const READ_SIZE: usize = 1;
    fn capacity(&self) -> usize {
        self.raw.len()
    }
    fn read(&mut self, a: u32, b: &mut [u8]) -> Result<(), Self::Error> {
        assert!(!self.dead);
        b.copy_from_slice(&self.raw[a as usize..][..b.len()]);
        Ok(())
    }
}
impl NorFlash for Nor {
    const WRITE_SIZE: usize = 4;
    const ERASE_SIZE: usize = SECTOR;
    fn write(&mut self, a: u32, b: &[u8]) -> Result<(), Self::Error> {
        assert_eq!((a % 4, b.len() % 4), (0, 0));
        self.change(a as usize, b.len(), Some(b))
    }
    fn erase(&mut self, a: u32, end: u32) -> Result<(), Self::Error> {
        assert_eq!((a as usize % SECTOR, (end - a) as usize), (0, SECTOR));
        self.change(a as usize, SECTOR, None)
    }
}
impl MultiwriteNorFlash for Nor {}
fn pool(nor: Nor) -> Pool<Nor> {
    let len = nor.raw.len() - 2 * SECTOR;
    let region = Region::reserved(nor, SECTOR as u32, len as u32).unwrap();
    Pool {
        region: RefCell::new(region),
        id: ID,
    }
}

#[derive(Default)]
struct Copies {
    stop: Option<u32>,
    copies: Vec<(u32, Vec<u8>)>,
}
impl Archive for Copies {
    fn put(&mut self, id: u64, g: u32, s: &mut impl Storage) -> Result<(), Io> {
        assert_eq!(id, ID.0);
        assert!(s.program(0, &[0]).is_err());
        if self.stop == Some(g) {
            return Err(Io);
        }
        let mut bytes = vec![0; s.capacity()];
        s.read(0, &mut bytes)?;
        self.copies.push((g, bytes));
        Ok(())
    }
}
fn stamp(i: u64) -> Stamp {
    Stamp {
        epoch: Epoch(if i == 0 { 0 } else { 1 }),
        seq: FrameSeq(i),
        time: DeviceUs(100 + i * 10),
        evidence: match i {
            0 => Evidence::Start,
            1 => Evidence::ConfirmedReset,
            _ => Evidence::Continuous,
        },
    }
}
fn bins<const N: usize>(i: u64) -> [u32; N] {
    core::array::from_fn(|j| match i {
        0 => 100 + 2 * j as u32,
        1 => 5 + j as u32,
        2 => 12 + 4 * j as u32,
        _ => unreachable!(),
    })
}
fn key(i: u64) -> Key {
    let s = stamp(i);
    Key {
        stream: ID,
        row: RowId(i + 1),
        epoch: s.epoch,
        seq: s.seq,
        time: s.time,
    }
}
fn verify<const N: usize>(r: &Session<'_, '_, Nor, N>, i: u64) {
    let view = r.read(Some(key(i))).unwrap();
    assert_eq!(view.key, key(i));
    assert_eq!(view.event, if i == 1 { Event::Reset } else { Event::Next });
    assert_eq!(view.duration_us, if i == 1 { 110 } else { 10 });
    for j in 0..N {
        let j64 = j as u64;
        assert_eq!(
            view.spectrum[j],
            if i == 1 { 105 + 3 * j64 } else { 112 + 6 * j64 }
        );
        assert_eq!(
            view.row[j],
            if i == 1 {
                5 + j as u32
            } else {
                7 + 3 * j as u32
            }
        );
    }
}
fn generation_one<const N: usize>(width: usize) -> Nor {
    let mut p = pool(Nor::fresh(width));
    let mut m = Memory::new();
    let mut bank = p.mount::<N>().unwrap();
    let mut r = bank.open(&mut m).unwrap();
    assert_eq!(r.commit(stamp(0), &bins(0)).unwrap(), key(0));
    Bank::rotate(&mut r, &mut Copies::default()).unwrap();
    assert_eq!(r.commit(stamp(1), &bins(1)).unwrap(), key(1));
    verify(&r, 1);
    p.into_inner().restart()
}
fn rotate<const N: usize>(nor: Nor, a: &mut Copies) -> (Nor, Result<(), Error>) {
    let mut p = pool(nor);
    let mut m = Memory::new();
    let mut bank = p.mount::<N>().unwrap();
    assert_eq!(bank.generation(), 1);
    let mut r = bank.open(&mut m).unwrap();
    verify(&r, 1);
    let result = Bank::rotate(&mut r, a);
    if result.is_err() {
        assert!(matches!(r.read(None), Err(Error::Reopen)));
    }
    (p.into_inner(), result)
}
fn resume<const N: usize>(n: Nor, expected: u32) {
    let mut p = pool(n.restart());
    let mut m = Memory::new();
    let mut bank = p.mount::<N>().unwrap();
    assert_eq!(bank.generation(), expected);
    let mut r = bank.open(&mut m).unwrap();
    verify(&r, 1);
    assert_eq!(r.commit(stamp(2), &bins(2)).unwrap(), key(2));
    verify(&r, 2);
    let mut p = pool(p.into_inner().restart());
    let mut bank = p.mount::<N>().unwrap();
    let mut fresh = Memory::new();
    verify(&bank.open(&mut fresh).unwrap(), 2);
}
#[test]
fn power_cuts_every_operation() {
    let old = generation_one::<SMALL>(WIDTH);
    let mut copies = Copies::default();
    let (new, ok) = rotate::<SMALL>(old.clone(), &mut copies);
    ok.unwrap();
    assert_eq!(copies.copies.len(), 2);
    for (i, (g, b)) in copies.copies.iter().enumerate() {
        assert_eq!(*g, 1 - i as u32);
        let start = SECTOR + (1 - i) * WIDTH;
        assert_eq!(b, &old.raw[start..start + WIDTH]);
    }
    assert_eq!(new.trace.iter().filter(|op| op.0).count(), WIDTH / SECTOR);
    assert_eq!(new.trace.last(), Some(&(false, SECTOR, 4)));
    std::println!("NOR (erase,offset,length) {:?}", new.trace);
    for op in 0..new.trace.len() {
        for mask in 0..256 + new.trace[op].2 {
            let mut start = old.clone();
            start.cut = Some((op, mask));
            let (cut, result) = rotate::<SMALL>(start, &mut Copies::default());
            assert_eq!(result, Err(Error::Io));
            assert_eq!(cut.trace, new.trace[..=op]);
            assert!(cut.dead);
            assert_eq!(cut.raw[..SECTOR], old.raw[..SECTOR]);
            assert_eq!(cut.raw[SECTOR + WIDTH..], old.raw[SECTOR + WIDTH..]);
            let published = op + 1 == new.trace.len() && mask == 255;
            resume::<SMALL>(cut, if published { 2 } else { 1 });
        }
    }
}
#[test]
fn archive_failure_before_erase() {
    let old = generation_one::<SMALL>(WIDTH);
    for g in [1, 0] {
        let mut copies = Copies {
            stop: Some(g),
            ..Copies::default()
        };
        let (n, result) = rotate::<SMALL>(old.clone(), &mut copies);
        assert_eq!(result, Err(Error::Io));
        assert!(n.trace.is_empty());
        assert_eq!(old.raw, n.raw);
        resume::<SMALL>(n, 1);
    }
}
#[test]
fn sealed_corruption_and_wrong_stream() {
    let old = generation_one::<SMALL>(WIDTH);
    let (new, ok) = rotate::<SMALL>(old, &mut Copies::default());
    ok.unwrap();
    let mut wrong = pool(new.clone().restart());
    wrong.id = StreamId(ID.0 + 1);
    assert!(matches!(wrong.mount::<SMALL>(), Err(Error::Corrupt)));
    let start = SECTOR + SECTOR + H;
    for pos in [
        8,
        80,
        checkpoint::size(SMALL) - 8,
        checkpoint::size(SMALL) - 1,
    ] {
        let mut bad = new.clone().restart();
        bad.raw[start + pos] ^= 1;
        let mut p = pool(bad);
        let mut b = p.mount::<SMALL>().unwrap();
        assert_eq!(b.generation(), 2);
        assert!(b.open(&mut Memory::new()).is_err());
        assert!(p.into_inner().trace.is_empty());
    }
}
#[test]
fn all_channels() {
    std::thread::Builder::new()
        .stack_size(8 * 1024 * 1024)
        .spawn(|| {
            let old = generation_one::<8192>(256 * 1024);
            let (new, ok) = rotate::<8192>(old, &mut Copies::default());
            ok.unwrap();
            resume::<8192>(new, 2);
        })
        .unwrap()
        .join()
        .unwrap();
}

#[test]
fn no_stale_branch_on_lost_ack() {
    let seed = generation_one::<SMALL>(WIDTH);
    let (success, ok) = rotate::<SMALL>(seed.clone(), &mut Copies::default());
    ok.unwrap();
    let mut seed = seed;
    seed.cut = Some((success.trace.len() - 1, 255));
    let mut p = pool(seed);
    let mut bank = p.mount::<SMALL>().unwrap();
    let mut m = Memory::new();
    {
        let mut r = bank.open(&mut m).unwrap();
        assert_eq!(Bank::rotate(&mut r, &mut Copies::default()), Err(Error::Io));
    }
    assert!(matches!(bank.open(&mut m), Err(Error::Reopen)));
    let mut p = pool(p.into_inner().restart());
    let mut bank = p.mount::<SMALL>().unwrap();
    assert_eq!(bank.generation(), 2);
    verify(&bank.open(&mut m).unwrap(), 1);
}
#[test]
fn missing_new_marker_is_not_rollback() {
    let mut nor = generation_one::<SMALL>(WIDTH);
    nor.raw[SECTOR + WIDTH] |= 1;
    assert!(matches!(pool(nor).mount::<SMALL>(), Err(Error::Corrupt)));
}
#[test]
fn fat_to_live_history() {
    use crate::fat::tests::{Disk, Time};
    let vm = embedded_sdmmc::VolumeManager::new(Disk::fat16(), Time);
    let mut archive = FatArchive::new(&vm);
    let mut p = pool(Nor::fresh(WIDTH));
    let mut b = p.mount::<SMALL>().unwrap();
    let mut m = Memory::new();
    {
        let mut r = b.open(&mut m).unwrap();
        for i in 0..3 {
            assert_eq!(r.commit(stamp(i), &bins(i)).unwrap(), key(i));
            if i < 2 {
                Bank::rotate(&mut r, &mut archive).unwrap()
            }
        }
    }
    let mut p = pool(p.into_inner().restart());
    let mut b = p.mount::<SMALL>().unwrap();
    let mut rows = vec![];
    b.history(
        &mut m,
        &mut archive,
        |_| 0,
        key(2),
        |v| rows.push((v.key, *v.row, *v.spectrum)),
    )
    .unwrap();
    assert_eq!(rows.len(), 3);
    let mut sum = [0u64; SMALL];
    for (i, (k, row, total)) in rows.iter().enumerate() {
        assert_eq!(*k, key(i as u64));
        for j in 0..SMALL {
            sum[j] += row[j] as u64
        }
        assert_eq!(*total, sum);
    }
    assert_eq!(sum[SMALL - 1], 112 + 6 * (SMALL - 1) as u64);
    assert!(
        b.history(&mut m, &mut archive, |g| u8::from(g == 1), key(2), |_| {})
            .is_err()
    );
    assert_eq!(
        b.history(&mut m, &mut archive, |_| 0, key(1), |_| {}),
        Err(Error::Stale)
    );
    verify(&b.open(&mut m).unwrap(), 2)
}
