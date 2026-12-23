use super::*;
use crate::journal::{stride, Io, Storage};
use crate::pipeline::*;
use std::{vec, vec::Vec};
const ID: StreamId = StreamId(42);
#[derive(Clone)]
struct Nor {
    bytes: Vec<u8>,
    remaining: Option<usize>,
    fail_read: bool,
    barrier: Option<u8>,
}
impl Nor {
    fn new(n: usize, slots: usize) -> Self {
        Self {
            bytes: vec![255; stride(n) * slots],
            remaining: None,
            fail_read: false,
            barrier: None,
        }
    }
}
impl Storage for Nor {
    fn capacity(&self) -> usize {
        self.bytes.len()
    }
    fn read(&mut self, at: usize, b: &mut [u8]) -> Result<(), Io> {
        if self.fail_read {
            return Err(Io);
        }
        b.copy_from_slice(&self.bytes[at..at + b.len()]);
        Ok(())
    }
    fn program(&mut self, at: usize, b: &[u8]) -> Result<(), Io> {
        for (j, &x) in b.iter().enumerate() {
            if self.remaining == Some(0) {
                return Err(Io);
            }
            assert_eq!(self.bytes[at + j], 255);
            self.bytes[at + j] &= x;
            if let Some(v) = &mut self.remaining {
                *v -= 1;
                if *v == 0 {
                    return Err(Io);
                }
            }
        }
        Ok(())
    }
    fn sync(&mut self) -> Result<(), Io> {
        if let Some(x) = &mut self.barrier {
            *x -= 1;
            if *x == 0 {
                return Err(Io);
            }
        }
        Ok(())
    }
}
fn stamp(e: u64, s: u64, t: u64, k: Evidence) -> Stamp {
    Stamp {
        epoch: Epoch(e),
        seq: FrameSeq(s),
        time: DeviceUs(t),
        evidence: k,
    }
}
fn first() -> Stamp {
    stamp(1, 10, 100, Evidence::Start)
}
fn next() -> Stamp {
    stamp(1, 11, 105, Evidence::Continuous)
}
fn reset() -> Stamp {
    stamp(2, 0, 5, Evidence::ConfirmedReset)
}
#[test]
fn reboot_and_restore_105_to_108() {
    let mut n = Nor::new(2, 4);
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut n, &mut m, ID).unwrap();
    assert!(matches!(r.read(None), Err(Error::Empty)));
    let k1 = r.commit(first(), &[100, 0]).unwrap();
    let k2 = r.commit(reset(), &[5, 9]).unwrap();
    assert_eq!(r.read(Some(k2)).unwrap().spectrum, &[105, 9]);
    let mut fresh = Memory::new();
    let mut r = Recorder::open(&mut n, &mut fresh, ID).unwrap();
    assert_eq!(r.read(Some(k2)).unwrap().row, &[5, 9]);
    assert!(matches!(r.read(Some(k1)), Err(Error::Stale)));
    assert!(r.commit(reset(), &[5, 9]).is_err());
    let k3 = r
        .commit(stamp(2, 1, 10, Evidence::Continuous), &[8, 11])
        .unwrap();
    let v = r.read(Some(k3)).unwrap();
    assert_eq!(v.spectrum, &[108, 11]);
    assert_eq!(v.row, &[3, 2]);
    assert_eq!(v.duration_us, 5);
    assert_eq!(
        r.commit(stamp(2, 2, 15, Evidence::Unknown), &[9, 12]),
        Err(Error::Ambiguous)
    );
    assert_eq!(
        r.commit(stamp(3, 2, 15, Evidence::Continuous), &[9, 12]),
        Err(Error::Ambiguous)
    );
    assert_eq!(
        r.commit(stamp(2, 2, 10, Evidence::Continuous), &[9, 12]),
        Err(Error::Clock)
    );
    assert_eq!(
        r.commit(stamp(2, 2, 15, Evidence::Continuous), &[9, 10]),
        Err(Error::InvalidFrame(Reject::Regression))
    );
    assert_eq!(r.read(None).unwrap().key, k3);
    let mut sum = [0; 2];
    let mut count = 0;
    r.history(|v| {
        count += 1;
        for j in 0..2 {
            sum[j] += v.row[j] as u64;
        }
        assert_eq!(v.spectrum, &sum)
    })
    .unwrap();
    assert_eq!((count, sum), (3, [108, 11]));
}
#[test]
fn cut_after_every_byte_including_ack() {
    let mut base = Nor::new(2, 4);
    let mut m = Memory::new();
    Recorder::create(&mut base, &mut m, ID)
        .unwrap()
        .commit(first(), &[7, 9])
        .unwrap();
    for i in 0..=76 {
        let mut n = base.clone();
        n.remaining = Some(i);
        let mut r = Recorder::open(&mut n, &mut m, ID).unwrap();
        assert_eq!(r.commit(next(), &[8, 14]), Err(Error::Io));
        assert_eq!(r.commit(next(), &[8, 14]), Err(Error::Reopen));
        assert!(matches!(r.read(None), Err(Error::Reopen)));
        n.remaining = None;
        let mut r = Recorder::open(&mut n, &mut m, ID).unwrap();
        if i == 76 {
            assert_eq!(
                r.commit(next(), &[8, 14]),
                Err(Error::InvalidFrame(Reject::Duplicate))
            );
        } else {
            assert_eq!(r.read(None).unwrap().spectrum, &[7, 9]);
            r.commit(next(), &[8, 14]).unwrap();
        }
        let r = Recorder::open(&mut n, &mut m, ID).unwrap();
        let v = r.read(None).unwrap();
        assert_eq!(v.spectrum, &[8, 14]);
        assert_eq!(v.row, &[1, 5]);
        assert_eq!(v.key.row, RowId(2));
    }
}
#[test]
fn barriers_and_corruption() {
    for k in [1, 2] {
        let mut n = Nor::new(2, 3);
        let mut m = Memory::new();
        Recorder::create(&mut n, &mut m, ID)
            .unwrap()
            .commit(first(), &[7, 9])
            .unwrap();
        n.barrier = Some(k + 1);
        assert_eq!(
            Recorder::open(&mut n, &mut m, ID)
                .unwrap()
                .commit(next(), &[8, 14]),
            Err(Error::Io)
        );
        n.barrier = None;
        let r = Recorder::open(&mut n, &mut m, ID).unwrap();
        assert_eq!(r.read(None).unwrap().key.row, RowId(k as u64));
    }
    let mut n = Nor::new(2, 3);
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut n, &mut m, ID).unwrap();
    r.commit(first(), &[1, 2]).unwrap();
    r.commit(next(), &[3, 4]).unwrap();
    let base = n.bytes.clone();
    for i in (0..76).chain(stride(2)..stride(2) + 76) {
        n.bytes[i] ^= 1;
        assert!(Recorder::open(&mut n, &mut m, ID).is_err(), "byte {i}");
        n.bytes[i] ^= 1;
    }
    assert!(matches!(
        Recorder::open(&mut n, &mut m, StreamId(9)),
        Err(Error::Format)
    ));
    assert!(matches!(
        Recorder::create(&mut n, &mut m, ID),
        Err(Error::AlreadyUsed)
    ));
    n.fail_read = true;
    assert!(matches!(Recorder::open(&mut n, &mut m, ID), Err(Error::Io)));
    assert_eq!(base, n.bytes);
}
#[test]
fn gap_full_and_boundary() {
    let mut n = Nor::new(1, 2);
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut n, &mut m, ID).unwrap();
    r.commit(first(), &[1]).unwrap();
    let k = r
        .commit(stamp(1, 13, 115, Evidence::Continuous), &[4])
        .unwrap();
    let v = r.read(Some(k)).unwrap();
    assert_eq!(
        (v.event, v.duration_us, v.row),
        (Event::Gap { missing: 2 }, 15, &[3])
    );
    assert_eq!(r.commit(reset(), &[9]), Err(Error::Full));
    assert_eq!(r.read(None).unwrap().key, k);
}
#[test]
fn two_threads_reader_keeps_running_while_writer_is_held() {
    use std::sync::mpsc::sync_channel;
    struct Slow {
        nor: Nor,
        started: std::sync::mpsc::SyncSender<()>,
        resume: std::sync::mpsc::Receiver<()>,
        gate: bool,
    }
    impl Storage for Slow {
        fn capacity(&self) -> usize {
            self.nor.capacity()
        }
        fn read(&mut self, a: usize, b: &mut [u8]) -> Result<(), Io> {
            self.nor.read(a, b)
        }
        fn program(&mut self, a: usize, b: &[u8]) -> Result<(), Io> {
            self.nor.program(a, b)
        }
        fn sync(&mut self) -> Result<(), Io> {
            if self.gate && self.nor.bytes[0] != 255 {
                self.gate = false;
                self.started.send(()).unwrap();
                self.resume
                    .recv_timeout(std::time::Duration::from_secs(4))
                    .unwrap();
            }
            Ok(())
        }
    }
    let (begin, entered) = sync_channel(1);
    let (go, resume) = sync_channel(1);
    let mut store = Slow {
        nor: Nor::new(2, 5),
        started: begin,
        resume,
        gate: true,
    };
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut store, &mut m, ID).unwrap();
    let (mut a, mut b, mut c, mut d) = ([1, 2], [3, 4], [5, 6], [7, 8]);
    let addr = a.as_ptr();
    let mut link = Link::<2, 3>::new();
    let (mut rx, mut writer) = link.split();
    assert!(rx
        .try_submit(Frame {
            stamp: first(),
            bins: &mut a
        })
        .is_ok());
    let retry = std::thread::scope(|scope| {
        let handle = scope.spawn(|| {
            assert_eq!(writer.poll_one(&mut r), Progress::Returned);
        });
        entered
            .recv_timeout(std::time::Duration::from_secs(4))
            .unwrap();
        assert!(rx
            .try_submit(Frame {
                stamp: next(),
                bins: &mut b
            })
            .is_ok());
        assert!(rx
            .try_submit(Frame {
                stamp: stamp(1, 12, 110, Evidence::Continuous),
                bins: &mut c
            })
            .is_ok());
        let retry = rx
            .try_submit(Frame {
                stamp: stamp(1, 13, 115, Evidence::Continuous),
                bins: &mut d,
            })
            .err()
            .unwrap();
        assert_eq!(retry.bins, &[7, 8]);
        assert!(rx.try_collect().is_none());
        go.send(()).unwrap();
        handle.join().unwrap();
        retry
    });
    assert_eq!(writer.poll_one(&mut r), Progress::Returned);
    assert_eq!(writer.poll_one(&mut r), Progress::Backpressure);
    let done = rx.try_collect().unwrap();
    assert_eq!(addr, done.frame.bins.as_ptr());
    assert_eq!(done.result.unwrap().row, RowId(1));
    assert!(rx.try_submit(retry).is_ok());
    for id in 2..=4 {
        writer.poll_one(&mut r);
        assert_eq!(rx.try_collect().unwrap().result.unwrap().row, RowId(id));
    }
    assert_eq!(r.read(None).unwrap().spectrum, &[7, 8]);
}

#[test]
fn first_use_and_sparse_multiblock_cuts() {
    for i in 0..=72 {
        let mut n = Nor::new(1, 3);
        n.remaining = Some(i);
        let mut m = Memory::new();
        assert_eq!(
            Recorder::create(&mut n, &mut m, ID)
                .unwrap()
                .commit(first(), &[9]),
            Err(Error::Io)
        );
        n.remaining = None;
        if i == 72 {
            assert!(matches!(
                Recorder::resume_first(&mut n, &mut m, ID),
                Err(Error::AlreadyUsed)
            ));
        } else {
            assert!(matches!(
                Recorder::open(&mut n, &mut m, ID),
                Err(Error::Empty)
            ));
            Recorder::resume_first(&mut n, &mut m, ID)
                .unwrap()
                .commit(first(), &[9])
                .unwrap();
        }
        assert_eq!(
            Recorder::open(&mut n, &mut m, ID)
                .unwrap()
                .read(None)
                .unwrap()
                .spectrum,
            &[9]
        );
    }
    let mut base = Nor::new(256, 4);
    let mut m = Memory::new();
    Recorder::create(&mut base, &mut m, ID)
        .unwrap()
        .commit(first(), &[4; 256])
        .unwrap();
    let mut data = [4; 256];
    data[200..].fill(6);
    let bytes = 68 + 6 * 56;
    for i in 0..=bytes {
        let mut n = base.clone();
        n.remaining = Some(i);
        let mut r = Recorder::open(&mut n, &mut m, ID).unwrap();
        assert_eq!(r.commit(next(), &data), Err(Error::Io));
        n.remaining = None;
        let mut r = Recorder::open(&mut n, &mut m, ID).unwrap();
        if i < bytes {
            assert_eq!(r.read(None).unwrap().key.row, RowId(1));
            r.commit(next(), &data).unwrap();
        }
        r.commit(stamp(1, 12, 110, Evidence::Continuous), &data)
            .unwrap();
        let r = Recorder::open(&mut n, &mut m, ID).unwrap();
        let v = r.read(None).unwrap();
        assert_eq!(v.key.row, RowId(3));
        assert_eq!(v.row, &[0; 256]);
        assert_eq!(v.spectrum[255], 6);
    }
}
#[test]
fn exact_history() {
    let mut n = Nor::new(1, 4);
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut n, &mut m, ID).unwrap();
    let first_key = r.commit(first(), &[5]).unwrap();
    assert_eq!(
        r.commit(stamp(1, 10, 100, Evidence::Continuous), &[5]),
        Err(Error::InvalidFrame(Reject::Duplicate))
    );
    assert_eq!(
        r.commit(stamp(1, 9, 95, Evidence::Continuous), &[5]),
        Err(Error::InvalidFrame(Reject::Stale))
    );
    assert_eq!(
        r.commit(stamp(2, 1, 1, Evidence::Unknown), &[5]),
        Err(Error::Ambiguous)
    );
    assert_eq!(r.read(Some(first_key)).unwrap().spectrum, &[5]);
    assert!(matches!(
        r.read(Some(Key {
            stream: StreamId(99),
            ..first_key
        })),
        Err(Error::Stale)
    ));
    assert!(matches!(
        r.read(Some(Key {
            time: DeviceUs(120),
            ..first_key
        })),
        Err(Error::Stale)
    ));
    let k = r.commit(next(), &[5]).unwrap();
    assert_eq!(r.read(Some(k)).unwrap().row, &[0]);
    assert!(matches!(r.read(Some(first_key)), Err(Error::Stale)));
}
#[test]
fn deterministic_mixed_history() {
    const N: usize = 128;
    let mut n = Nor::new(N, 320);
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut n, &mut m, ID).unwrap();
    let mut totals = [0u64; N];
    let mut raw = [0u32; N];
    let mut seed = 33u32;
    let mut epoch = 0;
    let mut seq = 0;
    for i in 0..300 {
        let evidence = if i == 0 {
            Evidence::Start
        } else if i % 37 == 0 {
            epoch += 1;
            seq = 0;
            raw.fill(0);
            Evidence::ConfirmedReset
        } else {
            seq += if i % 17 == 0 { 3 } else { 1 };
            Evidence::Continuous
        };
        let mut expected = [0; N];
        for _ in 0..(i * 7 % 230) {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            let index = (seed >> 16) as usize % N;
            expected[index] += 1;
            raw[index] += 1;
            totals[index] += 1;
        }
        let k = r
            .commit_buffer(stamp(epoch, seq, seq + 1, evidence), &mut raw)
            .unwrap();
        if i % 19 == 0 {
            r = Recorder::open(&mut n, &mut m, ID).unwrap();
        }
        let view = r.read(Some(k)).unwrap();
        assert_eq!(view.spectrum, &totals);
        assert_eq!(view.row, &expected);
    }
}
#[test]
fn interrupted_header_is_not_a_valid_descriptor() {
    let id = StreamId(0x8576406b);
    let mut n = Nor::new(1, 4);
    let mut m = Memory::new();
    Recorder::create(&mut n, &mut m, id)
        .unwrap()
        .commit(first(), &[7])
        .unwrap();
    n.remaining = Some(16);
    assert_eq!(
        Recorder::open(&mut n, &mut m, id)
            .unwrap()
            .commit(next(), &[9]),
        Err(Error::Io)
    );
    n.remaining = None;
    let r = Recorder::open(&mut n, &mut m, id).unwrap();
    assert_eq!(r.read(None).unwrap().spectrum, &[7]);
}
#[test]
fn unconfirmed_write_back_cache_must_not_publish() {
    struct Cache {
        ram: Nor,
        durable: Vec<u8>,
        blocked: bool,
    }
    impl Storage for Cache {
        fn capacity(&self) -> usize {
            self.ram.capacity()
        }
        fn read(&mut self, at: usize, b: &mut [u8]) -> Result<(), Io> {
            self.ram.read(at, b)
        }
        fn program(&mut self, at: usize, b: &[u8]) -> Result<(), Io> {
            self.ram.program(at, b)?;
            if b == b"DONE" && at >= stride(1) {
                self.blocked = true;
            }
            Ok(())
        }
        fn sync(&mut self) -> Result<(), Io> {
            if self.blocked {
                return Err(Io);
            }
            self.durable.clone_from(&self.ram.bytes);
            Ok(())
        }
    }
    let mut n = Cache {
        ram: Nor::new(1, 4),
        durable: vec![],
        blocked: false,
    };
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut n, &mut m, ID).unwrap();
    r.commit(first(), &[7]).unwrap();
    assert_eq!(r.commit(next(), &[9]), Err(Error::Io));
    assert!(matches!(Recorder::open(&mut n, &mut m, ID), Err(Error::Io)));
    n.ram.bytes.clone_from(&n.durable);
    n.blocked = false;
    let r = Recorder::open(&mut n, &mut m, ID).unwrap();
    assert_eq!(r.read(None).unwrap().spectrum, &[7]);
}

