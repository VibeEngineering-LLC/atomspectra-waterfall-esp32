extern crate std;
use super::*;
use std::{vec, vec::Vec};
use wf_native_design::{DeviceUs, Epoch, Evidence, FrameSeq, Memory, StreamId, journal::Io};
struct Ram(Vec<u8>);
impl Storage for Ram {
    fn capacity(&self) -> usize {
        self.0.len()
    }
    fn sync(&mut self) -> Result<(), Io> {
        Ok(())
    }
    fn read(&mut self, a: usize, b: &mut [u8]) -> Result<(), Io> {
        b.copy_from_slice(&self.0[a..][..b.len()]);
        Ok(())
    }
    fn program(&mut self, a: usize, b: &[u8]) -> Result<(), Io> {
        self.0[a..][..b.len()].copy_from_slice(b);
        Ok(())
    }
}
fn frame(offset: u16, data: &[u32]) -> Vec<u8> {
    let mut buf = [0; 8200];
    let mut p = offset.to_le_bytes().to_vec();
    for x in data {
        p.extend_from_slice(&x.to_le_bytes())
    }
    encode(1, &p, &mut buf).unwrap().to_vec()
}
fn feed<const N: usize>(s: &mut Stream<N>, wire: &[u8], mut emit: impl FnMut(Event<'_, N>)) {
    for part in wire.chunks(62) {
        let mut b = [1, 96].to_vec();
        b.extend_from_slice(part);
        s.packet(usb::decode(&b), &mut emit).unwrap()
    }
}
#[test]
fn through_recovery() {
    let mut mem = Memory::<8192>::new();
    let mut ram = Ram(vec![255; 131072]);
    let mut r = Recorder::create(&mut ram, &mut mem, StreamId(7)).unwrap();
    let mut s = Stream::<8192>::new();
    let mut count = 0;
    for seq in 0..2 {
        for off in (0..8192).step_by(256) {
            let bins = core::array::from_fn::<_, 256, _>(|i| {
                0xa5fd0000 + off as u32 + i as u32 + seq as u32
            });
            feed(&mut s, &frame(off as u16, &bins), |e| {
                let Event::Sweep(b) = e else { panic!() };
                let st = Stamp {
                    epoch: Epoch(0),
                    seq: FrameSeq(seq),
                    time: DeviceUs(100 + seq),
                    evidence: if seq == 0 {
                        Evidence::Start
                    } else {
                        Evidence::Continuous
                    },
                };
                persist(&mut r, st, b).unwrap();
                count += 1;
            });
        }
    }
    assert_eq!(count, 2);
    let r = Recorder::open(&mut ram, &mut mem, StreamId(7)).unwrap();
    let v = r.read(None).unwrap();
    for i in 0..8192 {
        assert_eq!(v.spectrum[i], 0xa5fd0001 + i as u64);
        assert_eq!(v.row[i], 1)
    }
}
#[test]
fn split_and_break() {
    let a = frame(0, &[0xfda5fefe]);
    let b = frame(1, &[5]);
    for n in 0..=a.len() {
        let mut s = Stream::<2>::new();
        let mut count = 0;
        feed(&mut s, &a[..n], |_| panic!());
        feed(&mut s, &a[n..], |_| panic!());
        feed(&mut s, &b, |e| {
            assert!(matches!(e, Event::Sweep(&[0xfda5fefe, 5])));
            count += 1
        });
        assert_eq!(count, 1);
        feed(&mut s, &a[..n], |_| panic!());
        assert!(s.packet(usb::decode(&[0, 2]), |_| panic!()).is_err());
        if n > 1 {
            feed(&mut s, &a[n..], |e| assert!(!matches!(e, Event::Sweep(_))));
            feed(&mut s, &b, |e| assert!(matches!(e, Event::Dropped(_))));
        }
    }
}
#[test]
fn malformed() {
    assert_eq!(b"123456789".iter().copied().fold(65535, crc), 0x4b37);
    let mut s = Stream::<2>::new();
    let mut b = frame(0, &[1, 2]);
    b[5] ^= 1;
    for wire in [
        b,
        vec![START, ESC, END],
        frame(1, &[8]),
        frame(0, &[0; 3]),
        [vec![START], vec![0; 4097]].concat(),
    ] {
        let mut drops = 0;
        feed(&mut s, &wire, |e| {
            assert!(matches!(e, Event::Dropped(_)));
            drops += 1
        });
        assert_eq!(drops, 1);
    }
}
use crate::acquisition::{Acquisition, Bind, Notice, Status};
use wf_native_design::pipeline::{Link, Progress};
fn stat(sec: u32) -> Vec<u8> {
    let mut b = [0; 18];
    b[..4].copy_from_slice(&sec.to_le_bytes());
    b[4..6].copy_from_slice(&513u16.to_le_bytes());
    b[6] = 15;
    b[10] = 22;
    b[14] = 6;
    encode(4, &b, &mut [0; 64]).unwrap().to_vec()
}
fn dispatch<const N: usize>(a: &mut Acquisition<N>, raw: &[u8], now: u64) -> Vec<Notice> {
    let mut notices = Vec::new();
    for chunk in raw.chunks(62) {
        let mut b = vec![1, 96];
        b.extend_from_slice(chunk);
        a.packet(usb::decode(&b), now, |n| notices.push(n), |_, _| panic!())
            .unwrap()
    }
    notices
}
#[test]
fn status_fields() {
    for n in 0..10 {
        assert_eq!(Status::parse(&[0; 10][..n]), None)
    }
    for n in 10..=19 {
        let v = Status::parse(&[0xff; 19][..n]).unwrap();
        assert_eq!(v.seconds, u32::MAX);
        assert_eq!(v.lost, (n >= 14).then_some(u32::MAX));
        assert_eq!(v.width, (n >= 18).then_some(u32::MAX))
    }
}
#[test]
fn status_queue_recovery() {
    let mut mem = Memory::new();
    let mut ram = Ram(vec![255; 2 * wf_native_design::journal::stride(8192)]);
    let id = StreamId(8);
    let mut rec = Recorder::create(&mut ram, &mut mem, id).unwrap();
    let mut slot = [0; 8192];
    let mut link = Link::<8192, 3>::new();
    let (q, mut w) = link.split();
    let mut a = Acquisition::new(id, None, &mut slot, q).unwrap();
    let mut sweep = Vec::new();
    for off in (0..8192).step_by(256) {
        sweep.extend(frame(off, &[7; 256]))
    }
    assert_eq!(dispatch(&mut a, &sweep, 0), [Notice::Detached]);
    a.bind(Bind::Start).unwrap();
    assert_eq!(dispatch(&mut a, &sweep, 0), [Notice::MissingStatus]);
    dispatch(&mut a, &stat(42), 0);
    assert!(matches!(
        dispatch(&mut a, &sweep, 0).as_slice(),
        [Notice::Queued(_)]
    ));
    assert!(a.last().is_none());
    dispatch(&mut a, &stat(42), 0);
    assert_eq!(dispatch(&mut a, &sweep, 0), [Notice::Busy]);
    assert_eq!(w.poll_one(&mut rec), Progress::Returned);
    let Some(Notice::Committed(first, s)) = a.collect() else {
        panic!()
    };
    assert_eq!(
        (s.load, s.cps, s.lost, s.width),
        (513, 15, Some(22), Some(6))
    );
    assert_eq!(first.time, DeviceUs(42_000_000));
    assert_eq!(dispatch(&mut a, &sweep, 0), [Notice::MissingStatus]);
    dispatch(&mut a, &stat(42), 0);
    assert_eq!(dispatch(&mut a, &sweep, 0), [Notice::NoAdvance]);
    assert_eq!(dispatch(&mut a, &stat(1), 0), [Notice::ClockRegression]);
    assert_eq!(a.last(), Some(first));
    assert_eq!(dispatch(&mut a, &sweep, 0), [Notice::Detached]);
    a.bind(Bind::Reset {
        issued_us: 1_000_000,
    })
    .unwrap();
    assert_eq!(dispatch(&mut a, &stat(44), 2_000_000), [Notice::StaleReset]);
    assert_eq!(dispatch(&mut a, &sweep, 2_000_000), [Notice::MissingStatus]);
    dispatch(&mut a, &stat(1), 2_000_000);
    assert!(matches!(
        dispatch(&mut a, &sweep, 2_000_000).as_slice(),
        [Notice::Queued(_)]
    ));
    a.detach();
    assert_eq!(a.bind(Bind::Continue), Err(Notice::Busy));
    assert_eq!(w.poll_one(&mut rec), Progress::Returned);
    let Some(Notice::Committed(k, _)) = a.collect() else {
        panic!()
    };
    assert_eq!(k.epoch, Epoch(1));
    assert_eq!(dispatch(&mut a, &sweep, 2_000_000), [Notice::Detached]);
    let restored = Recorder::open(&mut ram, &mut mem, id).unwrap();
    let v = restored.read(Some(k)).unwrap();
    assert_eq!(v.row, &[7; 8192]);
    assert_eq!(v.spectrum, &[14; 8192]);
}
#[test]
fn cut_and_resume() {
    let mut ram = Ram(vec![255; 8192]);
    let mut m = Memory::new();
    let id = StreamId(9);
    let mut r = Recorder::create(&mut ram, &mut m, id).unwrap();
    let first = r
        .commit(
            Stamp {
                seq: FrameSeq(8),
                epoch: Epoch(3),
                time: DeviceUs(1_000_000),
                evidence: Evidence::Start,
            },
            &[7, 8],
        )
        .unwrap();
    let mut slot = [0; 2];
    let mut link = Link::<2, 3>::new();
    let (q, mut w) = link.split();
    let mut a = Acquisition::new(id, Some(first), &mut slot, q).unwrap();
    a.bind(Bind::Continue).unwrap();
    dispatch(&mut a, &stat(3), 0);
    dispatch(&mut a, &frame(0, &[9]), 0);
    assert!(
        a.packet(Err(usb::Fault::Line(2)), 0, |_| panic!(), |_, _| panic!())
            .is_err()
    );
    a.bind(Bind::Continue).unwrap();
    assert_eq!(dispatch(&mut a, &frame(1, &[10]), 0), [Notice::Malformed]);
    assert_eq!(
        dispatch(&mut a, &frame(0, &[9, 10]), 0),
        [Notice::MissingStatus]
    );
    dispatch(&mut a, &stat(3), 0);
    dispatch(&mut a, &frame(0, &[9, 10]), 0);
    w.poll_one(&mut r);
    assert!(matches!(a.collect(), Some(Notice::Committed(..))));
    let v = r.read(a.last()).unwrap();
    assert_eq!(v.row, &[2, 2]);
    assert_eq!(v.duration_us, 2_000_000);
    assert_eq!(v.event, wf_native_design::Event::Gap { missing: 1 });
    dispatch(&mut a, &stat(4), 0);
    dispatch(&mut a, &frame(0, &[1, 2]), 0);
    w.poll_one(&mut r);
    assert!(matches!(a.collect(), Some(Notice::Failed(_))));
    assert_eq!(a.bind(Bind::Continue), Err(Notice::NeedsReopen));
}
#[test]
fn boundary_and_pending() {
    let mut slot = [0; 2];
    let mut link = Link::<2, 3>::new();
    let (q, mut w) = link.split();
    let mut a = Acquisition::new(StreamId(1), None, &mut slot, q).unwrap();
    a.bind(Bind::Start).unwrap();
    dispatch(&mut a, &stat(10), 0);
    dispatch(&mut a, &frame(0, &[11]), 0);
    let note = dispatch(&mut a, &stat(11), 0);
    let late = dispatch(&mut a, &frame(1, &[22]), 0);
    assert_eq!(
        (note, late),
        (vec![Notice::Malformed], vec![Notice::Malformed])
    );
    dispatch(&mut a, &stat(12), 0);
    dispatch(&mut a, &frame(0, &[1]), 0);
    assert_eq!(dispatch(&mut a, &frame(0, &[3, 4]), 0), [Notice::Malformed]);
    dispatch(&mut a, &stat(13), 0);
    dispatch(&mut a, &frame(0, &[1]), 0);
    assert_eq!(dispatch(&mut a, &stat(14), 0), [Notice::Malformed]);
    dispatch(&mut a, &frame(0, &[5]), 0);
    assert!(matches!(
        dispatch(&mut a, &frame(1, &[6]), 0).as_slice(),
        [Notice::Queued(_)]
    ));
    dispatch(&mut a, &stat(15), 0);
    assert_eq!(dispatch(&mut a, &frame(0, &[7, 8]), 0), [Notice::Busy]);
    assert_eq!(dispatch(&mut a, &stat(1), 0), [Notice::ClockRegression]);
    let mut m = Memory::new();
    let mut ram = Ram(vec![255; 4096]);
    let mut r = Recorder::create(&mut ram, &mut m, StreamId(1)).unwrap();
    w.poll_one(&mut r);
    let Some(Notice::Committed(k, _)) = a.collect() else {
        panic!()
    };
    assert_eq!(r.read(Some(k)).unwrap().row, &[5, 6]);
    dispatch(&mut a, &stat(16), 0);
    assert_eq!(dispatch(&mut a, &frame(0, &[7, 8]), 0), [Notice::Detached]);
    a.bind(Bind::Continue).unwrap();
    dispatch(&mut a, &stat(16), 0);
    dispatch(&mut a, &frame(0, &[7, 8]), 0);
    w.poll_one(&mut r);
    a.collect();
    assert_eq!(
        r.read(a.last()).unwrap().event,
        wf_native_design::Event::Gap { missing: 1 }
    );
}
#[test]
fn reject_previous_writer() {
    let mut slot = [0; 2];
    let mut slot2 = [0; 2];
    let mut link = Link::<2, 3>::new();
    {
        let (q, _) = link.split();
        let mut a = Acquisition::new(StreamId(1), None, &mut slot, q).unwrap();
        a.bind(Bind::Start).unwrap();
        dispatch(&mut a, &stat(1), 0);
        dispatch(&mut a, &frame(0, &[5, 5]), 0);
    }
    let (q, _) = link.split();
    assert!(matches!(
        Acquisition::new(StreamId(1), None, &mut slot2, q),
        Err(Notice::Mismatch)
    ));
}
#[test]
fn sequence_exhaustion_survives_rebind() {
    let mut slot = [0; 2];
    let mut link = Link::<2, 3>::new();
    let mut ram = Ram(vec![255; 1024]);
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut ram, &mut m, StreamId(1)).unwrap();
    let k = r
        .commit(
            Stamp {
                seq: FrameSeq(u64::MAX - 1),
                epoch: Epoch(0),
                time: DeviceUs(1_000_000),
                evidence: Evidence::Start,
            },
            &[1, 2],
        )
        .unwrap();
    let (q, _) = link.split();
    let mut a = Acquisition::new(StreamId(1), Some(k), &mut slot, q).unwrap();
    a.bind(Bind::Continue).unwrap();
    assert_eq!(
        dispatch(&mut a, &frame(0, &[3, 4]), 0),
        [Notice::MissingStatus]
    );
    a.detach();
    assert_eq!(a.bind(Bind::Continue), Err(Notice::Exhausted));
    a.bind(Bind::Reset { issued_us: 0 }).unwrap();
    dispatch(&mut a, &stat(1), 1000000);
    assert!(matches!(
        dispatch(&mut a, &frame(0, &[4, 5]), 1000000).as_slice(),
        [Notice::Queued(Stamp {
            seq: FrameSeq(0),
            ..
        })]
    ));
}
#[test]
fn command_roundtrip() {
    use crate::instrument::Command::*;
    let mut s = Stream::<2>::new();
    for (cmd, text) in [
        (Info, b"-inf"),
        (Start, b"-sta"),
        (Stop, b"-sto"),
        (Show, b"-sho"),
        (Reset, b"-rst"),
    ] {
        let mut count = 0;
        feed(&mut s, cmd.wire(&mut [0; 19]), |e| {
            let Event::Other(3, b) = e else { panic!() };
            assert_eq!(&b[..4], text);
            assert_eq!(&b[4..], &[0]);
            count += 1;
        });
        assert_eq!(count, 1);
    }
}
