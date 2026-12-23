extern crate std;
use super::*;
use crate::encode;
use std::{vec, vec::Vec};
use wf_native_design::{
    Memory, Recorder,
    journal::{Io, Storage},
    pipeline::{Link, Progress},
};
const ID: StreamId = StreamId(9);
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

fn send(a: &mut Acquisition<2>, sec: u32, bins: [u32; 2]) -> Vec<Notice> {
    let mut stat = [0; 10];
    stat[..4].copy_from_slice(&sec.to_le_bytes());
    stat[4..6].copy_from_slice(&(bins[0] as u16).to_le_bytes());
    stat[6..].copy_from_slice(&(sec * 13).to_le_bytes());
    let mut data = [0; 10];
    data[2..6].copy_from_slice(&bins[0].to_le_bytes());
    data[6..].copy_from_slice(&bins[1].to_le_bytes());
    let mut packet = vec![1, 96];
    for (cmd, bytes) in [(4, stat), (1, data)] {
        packet.extend_from_slice(encode(cmd, &bytes, &mut [0; 32]).unwrap());
    }
    let mut n = vec![];
    a.packet(
        usb::decode(&packet),
        1_000_000,
        |v| n.push(v),
        |_, _| panic!(),
    )
    .unwrap();
    n
}
fn drain(a: &mut Acquisition<2>) -> Vec<Notice> {
    let mut n = vec![];
    a.drain(|v| n.push(v));
    n
}
macro_rules! setup {
    ($a:ident,$w:ident,$r:ident,$len:expr) => {
        let mut ram = Ram(vec![255; $len]);
        let mut mem = Memory::new();
        let mut $r = Recorder::create(&mut ram, &mut mem, ID).unwrap();
        let mut first = [0; 2];
        let mut second = [u32::MAX; 2];
        let mut link = Link::<2, 2>::new();
        let (q, mut $w) = link.split();
        let mut $a = Acquisition::new(ID, None, &mut first, q).unwrap();
        $a.enable_buffer(&mut second).unwrap();
        $a.bind(Bind::Start).unwrap();
    };
}
#[test]
fn latest_after_ack_without_usb() {
    let mut extra = [0; 2];
    setup!(a, w, r, 4096);
    assert_eq!(a.enable_buffer(&mut extra), Err(Notice::Busy));
    assert_eq!(send(&mut a, 0, [0, 0]), [Notice::NoAdvance]);
    assert!(matches!(
        send(&mut a, 1, [2, 3]).as_slice(),
        [Notice::Queued(_)]
    ));
    assert_eq!(send(&mut a, 1, [3, 3]), [Notice::NoAdvance]);
    assert!(matches!(
        send(&mut a, 2, [4, 6]).as_slice(),
        [Notice::Buffered(_)]
    ));
    assert!(matches!(
        send(&mut a, 3, [7, 10]).as_slice(),
        [Notice::Coalesced(_)]
    ));
    let replacement = send(&mut a, 3, [9, 12]);
    let [Notice::Coalesced(latest)] = replacement.as_slice() else {
        panic!()
    };
    assert_eq!(send(&mut a, 3, [9, 12]), [Notice::NoAdvance]);
    assert!(drain(&mut a).is_empty());
    assert_eq!(a.last(), None);
    assert_eq!(w.poll_one(&mut r), Progress::Returned);
    assert_eq!(r.read(None).unwrap().row, &[2, 3]);
    let n = drain(&mut a);
    let [Notice::Committed(first, _), Notice::Queued(waiting)] = n.as_slice() else {
        panic!()
    };
    assert_eq!(waiting.evidence, Evidence::Continuous);
    assert_eq!(waiting.epoch, first.epoch);
    assert_eq!(waiting.seq, FrameSeq(5));
    assert_eq!(waiting, latest);
    assert_eq!(a.last(), Some(*first));
    assert!(drain(&mut a).is_empty());
    assert_eq!(w.poll_one(&mut r), Progress::Returned);
    assert!(matches!(
        drain(&mut a).as_slice(),
        [Notice::Committed(
            _,
            Status {
                cps: 39,
                load: 9,
                ..
            }
        )]
    ));
    let view = r.read(a.last()).unwrap();
    assert_eq!(view.event, wf_native_design::Event::Gap { missing: 3 });
    assert_eq!(view.duration_us, 2_000_000);
    assert_eq!(view.spectrum, &[9, 12]);
    assert_eq!(view.row, &[7, 9]);
    assert_eq!(w.poll_one(&mut r), Progress::Idle);
}
#[test]
fn reset_successor_is_continuous() {
    setup!(a, w, r, 4096);
    send(&mut a, 80, [90, 100]);
    w.poll_one(&mut r);
    drain(&mut a);
    a.bind(Bind::Reset { issued_us: 0 }).unwrap();
    assert_eq!(
        send(&mut a, 80, [90, 100]),
        [Notice::StaleReset, Notice::MissingStatus]
    );
    send(&mut a, 1, [1, 2]);
    send(&mut a, 2, [4, 6]);
    w.poll_one(&mut r);
    let n = drain(&mut a);
    assert!(matches!(
        n.as_slice(),
        [
            Notice::Committed(_, _),
            Notice::Queued(Stamp {
                epoch: Epoch(1),
                evidence: Evidence::Continuous,
                ..
            })
        ]
    ));
    w.poll_one(&mut r);
    drain(&mut a);
    let v = r.read(a.last()).unwrap();
    assert_eq!(v.row, &[3, 4]);
    assert_eq!(v.spectrum, &[94, 106]);
    assert_eq!(v.key.row.0, 3);
}
#[test]
fn invalidation_never_resubmits() {
    for scenario in 0..5 {
        setup!(a, w, r, 4096);
        send(&mut a, 3, [3, 4]);
        send(&mut a, 4, [6, 7]);
        match scenario {
            0 => a.detach(),
            1 => assert_eq!(a.bind(Bind::Reset { issued_us: 0 }), Err(Notice::Busy)),
            2 => assert_eq!(
                send(&mut a, 3, [8, 9]),
                [Notice::ClockRegression, Notice::Detached]
            ),
            3 => assert!(matches!(
                send(&mut a, 5, [5, 99]).as_slice(),
                [Notice::Failed(Error::InvalidFrame(_))]
            )),
            _ => {
                w.poll_one(&mut r);
                let mut n = vec![];
                assert!(
                    a.packet(Err(usb::Fault::Line(2)), 0, |v| n.push(v), |_, _| panic!())
                        .is_err()
                );
                assert!(matches!(n.as_slice(), [Notice::Committed(..)]));
            }
        }
        if scenario != 4 {
            w.poll_one(&mut r);
            assert!(matches!(drain(&mut a).as_slice(), [Notice::Committed(..)]));
        }
        assert_eq!(w.poll_one(&mut r), Progress::Idle);
        assert_eq!(r.read(a.last()).unwrap().row, &[3, 4]);
        if scenario == 3 {
            assert_eq!(a.bind(Bind::Continue), Err(Notice::NeedsReopen));
        } else {
            a.bind(Bind::Continue).unwrap();
            send(&mut a, 6, [8, 11]);
            w.poll_one(&mut r);
            drain(&mut a);
            assert_eq!(r.read(a.last()).unwrap().row, &[5, 7]);
        }
    }
}
#[test]
fn writer_error_discards_later_sweep() {
    setup!(a, w, r, 256);
    send(&mut a, 1, [1, 2]);
    w.poll_one(&mut r);
    assert!(matches!(
        send(&mut a, 2, [3, 4]).as_slice(),
        [Notice::Committed(..), Notice::Queued(_)]
    ));
    send(&mut a, 3, [4, 7]);
    w.poll_one(&mut r);
    assert_eq!(drain(&mut a), [Notice::Failed(Error::Full)]);
    assert_eq!(w.poll_one(&mut r), Progress::Idle);
    assert!(drain(&mut a).is_empty());
    assert_eq!(a.bind(Bind::Continue), Err(Notice::NeedsReopen));
    assert_eq!(a.last().unwrap().row.0, 1);
}
#[test]
fn regression_below_outstanding_slot_at_any_depth() {
    for depth in [0, 1, 32] {
        setup!(a, w, r, 4096);
        send(&mut a, 1, [100, 300]);
        for i in 0..depth {
            let n = send(&mut a, i + 2, [101 + i, 301 + i]);
            if i == 0 {
                assert!(matches!(n.as_slice(), [Notice::Buffered(_)]));
            } else {
                assert!(matches!(n.as_slice(), [Notice::Coalesced(_)]));
            }
        }
        assert_eq!(
            send(&mut a, depth + 2, [99, 5000]),
            [Notice::Failed(Error::InvalidFrame(
                wf_native_design::Reject::Regression
            ))]
        );
        assert_eq!(w.poll_one(&mut r), Progress::Returned);
        assert!(matches!(drain(&mut a).as_slice(), [Notice::Committed(..)]));
        assert_eq!(r.read(a.last()).unwrap().row, &[100, 300]);
        assert_eq!(w.poll_one(&mut r), Progress::Idle);
        assert_eq!(a.bind(Bind::Continue), Err(Notice::NeedsReopen));
    }
}
#[test]
fn same_second_regression_cannot_hide_between_successive_frames() {
    for ack in [false, true] {
        setup!(a, w, r, 4096);
        send(&mut a, 1, [100, 300]);
        if ack {
            w.poll_one(&mut r);
            drain(&mut a);
        }
        assert_eq!(
            send(&mut a, 1, [2, 3]),
            [Notice::Failed(Error::InvalidFrame(
                wf_native_design::Reject::Regression
            ))]
        );
        assert_eq!(send(&mut a, 2, [101, 301]), [Notice::NeedsReopen]);
        if !ack {
            w.poll_one(&mut r);
            drain(&mut a);
        }
        assert_eq!(w.poll_one(&mut r), Progress::Idle);
        assert_eq!(r.read(a.last()).unwrap().spectrum, &[100, 300]);
        assert_eq!(a.bind(Bind::Continue), Err(Notice::NeedsReopen));
    }
}
#[test]
fn discard_counter_is_once_per_invalidated_waiter() {
    setup!(a, w, r, 4096);
    send(&mut a, 1, [3, 4]);
    send(&mut a, 2, [4, 5]);
    send(&mut a, 3, [5, 6]);
    assert_eq!(a.discarded_waiting(), 0);
    w.poll_one(&mut r);
    assert!(
        a.packet(Err(usb::Fault::Line(2)), 0, |_| {}, |_, _| panic!())
            .is_err()
    );
    assert_eq!(a.discarded_waiting(), 1);
    a.detach();
    a.bind(Bind::Continue).unwrap();
    assert_eq!(a.discarded_waiting(), 1);
    assert_eq!(w.poll_one(&mut r), Progress::Idle);
}
#[test]
fn peak_during_one_second_survives_ack_and_blocks_next_regression() {
    for with_waiter in [false, true] {
        for ack_at in 0..=2 {
            setup!(a, w, r, 4096);
            if with_waiter {
                send(&mut a, 1, [1, 2]);
            }
            let sec = if with_waiter { 2 } else { 1 };
            send(&mut a, sec, [100, 300]);
            if ack_at == 0 {
                w.poll_one(&mut r);
                drain(&mut a);
            }
            let peak = send(&mut a, sec, [200, 300]);
            if with_waiter && ack_at != 0 {
                assert!(matches!(peak.as_slice(), [Notice::Coalesced(_)]));
            } else {
                assert_eq!(peak, [Notice::NoAdvance]);
            }
            if ack_at == 1 {
                w.poll_one(&mut r);
                drain(&mut a);
            }
            assert_eq!(
                send(&mut a, sec + 1, [150, 500]),
                [Notice::Failed(Error::InvalidFrame(
                    wf_native_design::Reject::Regression
                ))]
            );
            w.poll_one(&mut r);
            drain(&mut a);
            assert_eq!(w.poll_one(&mut r), Progress::Idle);
            let recorded = if with_waiter && ack_at == 2 {
                [1, 2]
            } else if with_waiter && ack_at == 1 {
                [200, 300]
            } else {
                [100, 300]
            };
            assert_eq!(r.read(a.last()).unwrap().spectrum, &recorded);
            assert_eq!(a.bind(Bind::Continue), Err(Notice::NeedsReopen));
        }
    }
}
