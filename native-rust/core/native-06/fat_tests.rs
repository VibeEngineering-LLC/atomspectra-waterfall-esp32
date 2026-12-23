extern crate std;
use super::*;
use embedded_sdmmc::{Block, BlockCount, BlockIdx, Timestamp};
use std::{
    cell::{Cell, RefCell},
    rc::Rc,
    vec,
    vec::Vec,
};
#[derive(Clone)]
pub(crate) struct Disk(Rc<RefCell<Vec<u8>>>, Rc<Cell<usize>>, Rc<Cell<bool>>);
impl Disk {
    pub(crate) fn fat16() -> Self {
        let mut b = vec![0; 8193 * 512];
        b[450] = 6;
        b[454] = 1;
        b[458..462].copy_from_slice(&8192u32.to_le_bytes());
        b[510..512].copy_from_slice(&[0x55, 0xaa]);
        let v = &mut b[512..];
        v[0..3].copy_from_slice(&[0xeb, 0x3c, 0x90]);
        v[11..24].copy_from_slice(&[0, 2, 1, 1, 0, 2, 0, 2, 0, 32, 248, 32, 0]);
        v[54..62].copy_from_slice(b"FAT16   ");
        v[510..512].copy_from_slice(&[0x55, 0xaa]);
        for n in [1, 33] {
            v[n * 512..][..4].copy_from_slice(&[248, 255, 255, 255])
        }
        Self(
            Rc::new(RefCell::new(b)),
            Rc::new(Cell::new(usize::MAX)),
            Rc::new(Cell::new(false)),
        )
    }
}
impl BlockDevice for Disk {
    type Error = std::io::Error;
    fn num_blocks(&self) -> Result<BlockCount, Self::Error> {
        Ok(BlockCount(8193))
    }
    fn read(&self, b: &mut [Block], a: BlockIdx) -> Result<(), Self::Error> {
        for (x, d) in b
            .iter_mut()
            .zip(self.0.borrow()[a.0 as usize * 512..].chunks(512))
        {
            x.contents.copy_from_slice(d)
        }
        Ok(())
    }
    fn write(&self, b: &[Block], a: BlockIdx) -> Result<(), Self::Error> {
        for (x, d) in b
            .iter()
            .zip(self.0.borrow_mut()[a.0 as usize * 512..].chunks_mut(512))
        {
            if self.1.get() == 0 {
                return Err(std::io::Error::other("removed"));
            }
            self.1.set(self.1.get() - 1);
            d.copy_from_slice(&x.contents);
            // First data sector follows the MBR, BPB, two FATs and root.
            if a.0 >= 98 && self.2.replace(false) {
                d[0] ^= 1;
            }
        }
        Ok(())
    }
}
pub(crate) struct Time;
impl TimeSource for Time {
    fn get_timestamp(&self) -> Timestamp {
        Timestamp::from_calendar(2026, 1, 1, 0, 0, 0).unwrap()
    }
}
struct Source(Vec<u8>, Option<usize>);
impl Storage for Source {
    fn capacity(&self) -> usize {
        self.0.len()
    }
    fn read(&mut self, at: usize, b: &mut [u8]) -> Result<(), Io> {
        if self.1 == Some(at) {
            return Err(Io);
        }
        b.copy_from_slice(&self.0[at..at + b.len()]);
        Ok(())
    }
    fn sync(&mut self) -> Result<(), Io> {
        Ok(())
    }
    fn program(&mut self, _: usize, _: &[u8]) -> Result<(), Io> {
        panic!()
    }
}
fn copy(a: &mut FatArchive<'_, Disk, Time>, g: u32, n: u8) -> Result<Vec<u8>, Io> {
    a.with_copy(g, n, |f| {
        let mut b = vec![0; f.capacity()];
        f.read(0, &mut b)?;
        assert!(f.read(usize::MAX, &mut [0]).is_err());
        assert!(f.read(b.len(), &mut [0]).is_err());
        assert!(f.program(0, &[0]).is_err());
        Ok(b)
    })
}
#[test]
fn fat_retry_and_collision() {
    let d = Disk::fat16();
    let vm = VolumeManager::new(d.clone(), Time);
    let mut a = FatArchive::new(&vm);
    let mut s = Source(vec![0x5a; 1027], Some(512));
    let g = 0xfa12_3456;
    assert!(a.put(1, g, &mut s).is_err());
    let first = copy(&mut a, g, 0).unwrap();
    assert_eq!(first, s.0[..512]);
    s.1 = None;
    a.put(1, g, &mut s).unwrap();
    let old = s.0.clone();
    s.0[1026] ^= 1;
    a.put(1, g, &mut s).unwrap();
    s.0[8] ^= 1;
    a.put(2, g, &mut s).unwrap();
    d.1.set(0);
    a.put(2, g, &mut s).unwrap();
    assert_eq!(copy(&mut a, g, 0).unwrap(), first);
    assert_eq!(copy(&mut a, g, 1).unwrap(), old);
    assert_ne!(copy(&mut a, g, 2).unwrap(), s.0);
    assert_eq!(copy(&mut a, g, 3).unwrap(), s.0);
    assert!(copy(&mut a, g, 4).is_err());
    assert!(copy(&mut a, g, ATTEMPTS).is_err());
}
#[test]
fn fat_no_slots() {
    let d = Disk::fat16();
    let vm = VolumeManager::new(d.clone(), Time);
    let mut a = FatArchive::new(&vm);
    assert!(a.put(0, 0, &mut Source(vec![], None)).is_err());
    for n in 0..ATTEMPTS {
        a.put(n as u64, 0, &mut Source(vec![n; 513], None)).unwrap();
    }
    let left = d.1.get();
    assert!(a.put(99, 0, &mut Source(vec![99; 513], None)).is_err());
    assert_eq!(left, d.1.get());
    for n in 0..ATTEMPTS {
        assert_eq!(copy(&mut a, 0, n).unwrap(), vec![n; 513]);
    }
    a.put(99, u32::MAX, &mut Source(vec![99; 513], None))
        .unwrap();
    assert_eq!(copy(&mut a, u32::MAX, 0).unwrap(), vec![99; 513]);
}
#[test]
fn fat_write_error() {
    let d = Disk::fat16();
    let vm = VolumeManager::new(d.clone(), Time);
    d.1.set(0);
    let mut a = FatArchive::new(&vm);
    let mut s = Source(vec![1; 2048], None);
    assert!(a.put(1, 8, &mut s).is_err());
    d.1.set(usize::MAX);
    let vm = VolumeManager::new(d, Time);
    let mut a = FatArchive::new(&vm);
    a.put(1, 8, &mut s).unwrap();
    assert_eq!(copy(&mut a, 8, 0).unwrap(), s.0);
}

#[test]
fn fat_bad_readback_and_retry() {
    let d = Disk::fat16();
    let vm = VolumeManager::new(d.clone(), Time);
    let mut a = FatArchive::new(&vm);
    let mut s = Source(vec![0xfe; 501], None);
    d.2.set(true);
    assert!(a.put(42, 7, &mut s).is_err());
    a.put(42, 7, &mut s).unwrap();
    assert_eq!(copy(&mut a, 7, 1).unwrap(), s.0);
    assert_eq!(copy(&mut a, 7, 0).unwrap()[0], 0xff);
}
#[test]
fn fat_recorder_replay() {
    use wf_native_design::{
        DeviceUs, Epoch, Evidence, FrameSeq, Memory, Recorder, Stamp, StreamId,
    };
    struct Journal([u8; 4096]);
    impl Storage for Journal {
        fn capacity(&self) -> usize {
            self.0.len()
        }
        fn read(&mut self, at: usize, b: &mut [u8]) -> Result<(), Io> {
            b.copy_from_slice(&self.0[at..at + b.len()]);
            Ok(())
        }
        fn sync(&mut self) -> Result<(), Io> {
            Ok(())
        }
        fn program(&mut self, at: usize, b: &[u8]) -> Result<(), Io> {
            self.0[at..at + b.len()].copy_from_slice(b);
            Ok(())
        }
    }
    let mut s = Journal([255; 4096]);
    let mut m = Memory::new();
    let id = StreamId(9);
    let stamp = Stamp {
        epoch: Epoch(0),
        seq: FrameSeq(0),
        time: DeviceUs(100),
        evidence: Evidence::Start,
    };
    let key = Recorder::create(&mut s, &mut m, id)
        .unwrap()
        .commit(stamp, &[13; 128])
        .unwrap();
    let disk = Disk::fat16();
    let vm = VolumeManager::new(disk.clone(), Time);
    FatArchive::new(&vm).put(id.0, 5, &mut s).unwrap();
    let vm = VolumeManager::new(disk, Time);
    let mut archive = FatArchive::new(&vm);
    let bins = archive
        .with_copy(5, 0, |reader| {
            if reader.capacity() != 4096 {
                return Err(Io);
            }
            let rec = Recorder::open(reader, &mut m, id).map_err(|_| Io)?;
            Ok(*rec.read(Some(key)).map_err(|_| Io)?.spectrum)
        })
        .unwrap();
    assert_eq!(bins, [13; 128]);
}
