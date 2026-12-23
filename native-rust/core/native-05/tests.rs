extern crate std;
use super::*;
use embedded_storage::nor_flash::{ErrorType, NorFlash, NorFlashErrorKind, ReadNorFlash};
use std::{format, vec::Vec};
struct Flash {
    table: [u8; 3072],
    header: [u8; 4096],
    fail: Option<u32>,
    size: usize,
    body: Vec<u8>,
}
impl Flash {
    fn prepared() -> Self {
        let mut h = [255; 4096];
        h[..8].copy_from_slice(b"WFJ1S3\0\0");
        h[8..16].copy_from_slice(&0x0000000100000002u64.to_le_bytes());
        let c = !crc(!0, &h[..16]);
        h[16..20].copy_from_slice(&c.to_le_bytes());
        Self {
            table: *TABLE,
            header: h,
            fail: None,
            body: Vec::new(),
            size: 16 * 1024 * 1024,
        }
    }
}
impl ErrorType for Flash {
    type Error = NorFlashErrorKind;
}
impl ReadNorFlash for Flash {
    const READ_SIZE: usize = 1;
    fn capacity(&self) -> usize {
        self.size
    }
    fn read(&mut self, off: u32, b: &mut [u8]) -> Result<(), Self::Error> {
        if Some(off) == self.fail {
            return Err(NorFlashErrorKind::Other);
        }
        let src = if off >= BASE + HEADER {
            &self.body[(off - BASE - HEADER) as usize..]
        } else if off < BASE {
            &self.table[(off - OFFSET) as usize..]
        } else {
            &self.header[(off - BASE) as usize..]
        };
        b.copy_from_slice(&src[..b.len()]);
        Ok(())
    }
}
impl NorFlash for Flash {
    const WRITE_SIZE: usize = 4;
    const ERASE_SIZE: usize = 4096;
    fn write(&mut self, off: u32, data: &[u8]) -> Result<(), Self::Error> {
        assert!(off >= BASE + HEADER && off as usize + data.len() <= (BASE + LEN) as usize);
        assert_eq!((off % 4, data.len() % 4), (0, 0));
        let n = (off - BASE - HEADER) as usize;
        for (x, b) in self.body[n..n + data.len()].iter_mut().zip(data) {
            assert_eq!(*x & *b, *b);
            *x &= *b
        }
        Ok(())
    }
    fn erase(&mut self, _: u32, _: u32) -> Result<(), Self::Error> {
        panic!("unexpected erase")
    }
}
impl MultiwriteNorFlash for Flash {}
#[test]
fn provision() {
    use wf_native_design::journal::Storage;
    let (s, id) = checked_region(Flash::prepared(), false).unwrap();
    assert_eq!(id, StreamId(0x100000002));
    assert_eq!(s.capacity(), (LEN - HEADER) as usize);
    assert!(checked_region(Flash::prepared(), true).is_err());
    let mut f = Flash::prepared();
    f.size /= 2;
    assert!(checked_region(f, false).is_err());
    for i in 0..3072 {
        let mut f = Flash::prepared();
        f.table[i] ^= 1;
        assert!(checked_region(f, false).is_err())
    }
    for i in 0..4096 {
        let mut f = Flash::prepared();
        f.header[i] ^= 1;
        assert!(checked_region(f, false).is_err())
    }
    for (start, count) in [(BASE, 32), (OFFSET, 24)] {
        for page in 0..count {
            let mut f = Flash::prepared();
            f.fail = Some(start + 128 * page);
            assert!(checked_region(f, false).is_err())
        }
    }
}
fn dump(id: u32) -> Vec<u8> {
    let mut b = Vec::new();
    let mut checksum = !0;
    for i in 0..40 {
        let n = match i {
            0 => 0x3f800000,
            10 => !checksum,
            39 => id,
            _ => 0,
        };
        let line = format!("{n:08X}");
        if i < 10 {
            checksum = crc(checksum, line.as_bytes())
        }
        b.extend_from_slice(line.as_bytes());
        b.extend_from_slice(b"\r\n");
    }
    b
}
#[test]
fn calibration() {
    let a = dump(12);
    let b = dump(0x12345678);
    for cut in 0..=400 {
        let mut p = Identity::new();
        p.feed(&a[..390]);
        p.feed(&b[..cut]);
        p.feed(&b[cut..]);
        assert_eq!(
            p.finish(),
            if (300..400).contains(&cut) && cut % 10 == 0 {
                None
            } else {
                Some(0x12345678)
            }
        );
    }
    for size in [398, 399, 400] {
        let mut p = Identity::new();
        p.feed(&b[..size]);
        assert_eq!(p.finish(), Some(0x12345678))
    }
    for at in [0, 8, 99, 100, 398, 399, 390, 397] {
        let mut x = b.clone();
        x[at] = 0;
        let mut p = Identity::new();
        p.feed(&x);
        assert_eq!(p.finish(), None)
    }
    let mut p = Identity::new();
    let mut x = b.clone();
    x[121] = 0;
    p.feed(&x);
    assert_eq!(p.finish(), Some(0x12345678));
    let mut p = Identity::new();
    p.feed(&b[..398]);
    p.feed(b"9\r\n");
    assert_eq!(p.finish(), None);
    let mut p = Identity::new();
    p.feed(&dump(u32::MAX));
    assert_eq!(p.finish(), None);
}

#[test]
fn receipt_does_not_cancel_usb() {
    use core::{
        cell::Cell,
        future::poll_fn,
        task::{Context, Poll, Waker},
    };
    use embassy_sync::{blocking_mutex::raw::CriticalSectionRawMutex, signal::Signal};
    let ack = Signal::<CriticalSectionRawMutex, ()>::new();
    let count = Cell::new(0);
    let attempts = Cell::new(0);
    let usb = poll_fn(|_| {
        let n = attempts.get() + 1;
        attempts.set(n);
        if n == 3 {
            Poll::Ready(17)
        } else {
            Poll::Pending
        }
    });
    let mut op = core::pin::pin!(wait_with_receipts(usb, &ack, || count.set(count.get() + 1)));
    let mut cx = Context::from_waker(Waker::noop());
    ack.signal(());
    assert!(op.as_mut().poll(&mut cx).is_pending());
    assert_eq!(count.get(), 1);
    ack.signal(());
    assert!(op.as_mut().poll(&mut cx).is_pending());
    assert_eq!(count.get(), 2);
    assert_eq!(op.as_mut().poll(&mut cx), Poll::Ready(17));
    assert_eq!(attempts.get(), 3);
}
#[test]
fn populated_partition_and_reboot() {
    use wf_native_design::{
        DeviceUs, Epoch, Error, Evidence, FrameSeq, Memory, Recorder, Stamp,
        pipeline::{Link, Progress},
    };
    use wf_native_io::usb;
    use wf_stream::{
        Stream,
        acquisition::{Acquisition, Bind, Notice},
        encode,
    };
    let mut f = Flash::prepared();
    f.body = std::vec![255;(LEN-HEADER)as usize];
    let (mut region, id) = checked_region(f, false).unwrap();
    let mut mem = Memory::<N>::new();
    assert!(matches!(
        Recorder::open(&mut region, &mut mem, id),
        Err(Error::Empty)
    ));
    let mut r = Recorder::resume_first(&mut region, &mut mem, id).unwrap();
    let mut decoder = Stream::<N>::new();
    let mut slot = [0; N];
    let mut link = Link::<N, 3>::new();
    let (q, mut worker) = link.split();
    let mut a = Acquisition::with_decoder(id, None, &mut slot, q, &mut decoder).unwrap();
    a.bind(Bind::Start).unwrap();
    let mut wire = [0; 4096];
    let mut status = [0; 18];
    status[0] = 42;
    let mut admitted = 0;
    let mut send = |cmd, data: &[u8]| {
        for part in encode(cmd, data, &mut wire).unwrap().chunks(62) {
            let mut raw = [0; 64];
            raw[1] = 96;
            raw[2..part.len() + 2].copy_from_slice(part);
            a.packet(
                usb::decode(&raw[..part.len() + 2]),
                0,
                |n| {
                    assert!(matches!(n, Notice::Queued(_)));
                    admitted += 1
                },
                |_, _| panic!(),
            )
            .unwrap();
        }
    };
    send(4, &status);
    for off in (0..8192u16).step_by(256) {
        let mut b = [0; 1026];
        b[..2].copy_from_slice(&off.to_le_bytes());
        for i in 0..256 {
            b[2 + i * 4..6 + i * 4]
                .copy_from_slice(&(0xfea50000 + off as u32 + i as u32).to_le_bytes())
        }
        send(1, &b)
    }
    assert_eq!(admitted, 1);
    assert_eq!(worker.poll_one(&mut r), Progress::Returned);
    let Some(Notice::Committed(first, _)) = a.collect() else {
        panic!()
    };
    assert_eq!(r.read(Some(first)).unwrap().row[8191], 0xfea51fff);
    let mut last = first;
    for i in 1..=63 {
        let result = r.commit(
            Stamp {
                seq: FrameSeq(i),
                epoch: Epoch(0),
                time: DeviceUs((42 + i) * 1_000_000),
                evidence: Evidence::Continuous,
            },
            &[0xfea52000 + i as u32; N],
        );
        if i == 63 {
            assert_eq!(result, Err(Error::Full))
        } else {
            last = result.unwrap()
        }
    }
    let mut f = region.into_inner();
    let (mut restored, stream) = checked_region(f, false).unwrap();
    let r = Recorder::open(&mut restored, &mut mem, stream).unwrap();
    let v = r.read(Some(last)).unwrap();
    assert_eq!(v.row, &[1; N]);
    assert_eq!(v.spectrum, &[0xfea52000 + 62; N]);
    f = restored.into_inner();
    f.body[64] ^= 1;
    let (mut corrupt, id) = checked_region(f, false).unwrap();
    assert!(matches!(
        Recorder::open(&mut corrupt, &mut mem, id),
        Err(Error::Corrupt)
    ));
}
#[test]
fn ambiguous_suffix() {
    let a = dump(12);
    let b = dump(0x12345678);
    for i in 11..40 {
        let mut p = Identity::new();
        p.feed(&a[..i * 10]);
        p.feed(&b[..400 - i * 10]);
        assert_eq!(p.finish(), None, "line {i}");
    }
}
