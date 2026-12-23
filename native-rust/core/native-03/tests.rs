extern crate std;
use crate::{media::*, usb::*};
use embedded_sdmmc::{
    Block, BlockCount, BlockDevice, BlockIdx, TimeSource, Timestamp, VolumeManager,
};
use embedded_storage::nor_flash::*;
use std::{
    cell::{Cell, RefCell},
    rc::Rc,
    vec,
    vec::Vec,
};
use wf_native_design::{journal::Storage, *};
#[derive(Clone)]
struct Nor(Vec<u8>, usize);
impl ErrorType for Nor {
    type Error = NorFlashErrorKind;
}
impl ReadNorFlash for Nor {
    const READ_SIZE: usize = 1;
    fn capacity(&self) -> usize {
        self.0.len()
    }
    fn read(&mut self, a: u32, b: &mut [u8]) -> Result<(), Self::Error> {
        b.copy_from_slice(&self.0[a as usize..][..b.len()]);
        Ok(())
    }
}
impl NorFlash for Nor {
    const WRITE_SIZE: usize = 4;
    const ERASE_SIZE: usize = 4096;
    fn write(&mut self, a: u32, b: &[u8]) -> Result<(), Self::Error> {
        assert_eq!((a % 4, b.len() % 4), (0, 0));
        for (w, x) in self.0[a as usize..].iter_mut().zip(b) {
            if self.1 == 0 {
                return Err(NorFlashErrorKind::Other);
            }
            self.1 -= 1;
            *w &= *x;
        }
        Ok(())
    }
    fn erase(&mut self, _: u32, _: u32) -> Result<(), Self::Error> {
        panic!()
    }
}
impl MultiwriteNorFlash for Nor {}
const ID: StreamId = StreamId(1);
fn blank() -> Region<Nor> {
    Region::reserved(Nor(vec![255; 12288], usize::MAX), 4096, 4096).unwrap()
}
fn stamp(n: u64) -> Stamp {
    Stamp {
        epoch: Epoch(0),
        seq: FrameSeq(n),
        time: DeviceUs(100 + n),
        evidence: if n == 0 {
            Evidence::Start
        } else {
            Evidence::Continuous
        },
    }
}
#[test]
fn bounds() {
    let mut s = blank();
    assert!(s.program(4095, &[0; 2]).is_err());
    assert!(s.read(usize::MAX, &mut [0]).is_err());
    s.program(255, &[0, 1, 2]).unwrap();
    assert!(s.program(255, &[1]).is_err());
    let raw = s.into_inner();
    assert_eq!(&raw.0[4096 + 254..4096 + 259], &[255, 0, 1, 2, 255]);
    assert!(
        raw.0[..4096]
            .iter()
            .chain(&raw.0[8192..])
            .all(|&v| v == 255)
    );
}
#[test]
fn every_byte_cut() {
    let mut s = blank();
    let mut m = Memory::new();
    let k = Recorder::create(&mut s, &mut m, ID)
        .unwrap()
        .commit(stamp(0), &[5; 128])
        .unwrap();
    let base = s.into_inner();
    let mut successes = 0;
    for cut in 0..=640 {
        let mut f = base.clone();
        f.1 = cut;
        let mut s = Region::reserved(f, 4096, 4096).unwrap();
        let result = Recorder::open(&mut s, &mut m, ID)
            .unwrap()
            .commit(stamp(1), &[9; 128]);
        let r = Recorder::open(&mut s, &mut m, ID).unwrap();
        let v = r.read(None).unwrap();
        if let Ok(next) = result {
            successes += 1;
            assert_eq!(v.key, next);
            assert_eq!(v.row, &[4; 128]);
            assert_eq!(v.spectrum, &[9; 128])
        } else {
            assert_eq!(v.key, k);
            assert_eq!(v.row, &[5; 128]);
            assert_eq!(v.spectrum, &[5; 128])
        }
    }
    assert!(successes > 0 && successes < 640)
}
#[derive(Clone)]
struct Disk(Rc<RefCell<Vec<u8>>>, Rc<Cell<usize>>);
impl Disk {
    fn fat16() -> Self {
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
        Self(Rc::new(RefCell::new(b)), Rc::new(Cell::new(usize::MAX)))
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
            d.copy_from_slice(&x.contents)
        }
        Ok(())
    }
}
struct Time;
impl TimeSource for Time {
    fn get_timestamp(&self) -> Timestamp {
        Timestamp::from_calendar(2026, 1, 1, 0, 0, 0).unwrap()
    }
}
#[test]
fn fat_reopen() {
    let mut s = blank();
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut s, &mut m, ID).unwrap();
    let old = r.commit(stamp(0), &[5; 128]).unwrap();
    let k = r.commit(stamp(1), &[7; 128]).unwrap();
    let d = Disk::fat16();
    let vm = VolumeManager::new(d.clone(), Time);
    assert_eq!(archive(&vm, "SNAP.WFR", &mut s, &mut m, ID).unwrap(), k);
    let vm = VolumeManager::new(d.clone(), Time);
    assert!(archive(&vm, "SNAP.WFR", &mut s, &mut m, ID).is_err());
    assert!(replay(&vm, "SNAP.WFR", &mut m, old, |_| panic!()).is_err());
    let mut rows = Vec::new();
    replay(&vm, "SNAP.WFR", &mut m, k, |v| {
        rows.push((v.key, v.row[0], v.spectrum[0]))
    })
    .unwrap();
    assert_eq!(rows, [(old, 5, 5), (k, 2, 7)]);
    d.1.set(2);
    assert!(archive(&vm, "FAIL.WFR", &mut s, &mut m, ID).is_err());
    assert_eq!(
        Recorder::open(&mut s, &mut m, ID)
            .unwrap()
            .read(Some(k))
            .unwrap()
            .spectrum,
        &[7; 128]
    );
}
const CFG: [u8; 32] = [
    9, 2, 32, 0, 1, 1, 0, 128, 45, 9, 4, 0, 0, 2, 255, 255, 255, 0, 7, 5, 0x81, 2, 64, 0, 0, 7, 5,
    2, 2, 64, 0, 0,
];
#[test]
fn framing() {
    assert_eq!(endpoints(0x403, 0x6001, &CFG), Ok((1, 2)));
    for n in 0..32 {
        assert!(endpoints(0x403, 0x6001, &CFG[..n]).is_err())
    }
    for (i, x) in [(20, 1), (22, 8), (27, 0x82), (21, 3), (14, 2), (27, 0)] {
        let mut b = CFG;
        b[i] = x;
        assert!(endpoints(0x403, 0x6001, &b).is_err())
    }
    for n in 0..=65 {
        let b = [0u8; 65];
        assert_eq!(
            decode(&b[..n]).ok().map(|v| v.bytes.len()),
            if (2..=64).contains(&n) {
                Some(n - 2)
            } else {
                None
            }
        )
    }
    for f in [2, 4, 8, 16, 128] {
        assert_eq!(decode(&[1, f, 5]), Err(Fault::Line(f)))
    }
    assert_eq!(decode(&[1, 0x60, 9]).unwrap().bytes, &[9]);
}
use embassy_usb_driver::{EndpointInfo, Speed, host::*};
#[derive(Clone, Default)]
struct Mock {
    control: Rc<RefCell<Vec<[u8; 8]>>>,
    writes: Rc<RefCell<Vec<usize>>>,
    removed: Rc<Cell<bool>>,
    stall: Rc<Cell<bool>>,
    seen: bool,
    started: Rc<Cell<bool>>,
    reset: Rc<Cell<bool>>,
    notify: Rc<RefCell<Option<core::task::Waker>>>,
    detach: Rc<Cell<bool>>,
    line: Rc<Cell<u8>>,
    fail: usize,
}
impl UsbHostController<'static> for Mock {
    type Allocator = Self;
    fn allocator(&self) -> Self {
        self.clone()
    }
    async fn wait_for_device_event(&mut self) -> DeviceEvent {
        if core::mem::replace(&mut self.seen, true) {
            return core::future::poll_fn(|cx| {
                if self.detach.get() {
                    core::task::Poll::Ready(DeviceEvent::Disconnected)
                } else {
                    self.notify.replace(Some(cx.waker().clone()));
                    core::task::Poll::Pending
                }
            })
            .await;
        }
        DeviceEvent::Connected(Speed::Full)
    }
    async fn bus_reset(&mut self) {
        self.reset.set(true)
    }
}
impl UsbHostAllocator<'static> for Mock {
    type Pipe<T: pipe::Type, D: pipe::Direction> = Self;
    fn alloc_pipe<T: pipe::Type, D: pipe::Direction>(
        &self,
        a: u8,
        e: &EndpointInfo,
        _: Option<SplitInfo>,
    ) -> Result<Self, HostError> {
        assert!(a <= 1);
        assert_eq!(T::ep_type(), e.ep_type);
        Ok(self.clone())
    }
    fn device_removed(&self, a: AddressSet) {
        self.removed.set(a.contains(1))
    }
}
impl<T: pipe::Type, D: pipe::Direction> UsbPipe<T, D> for Mock {
    async fn control_in(&mut self, s: &[u8; 8], b: &mut [u8]) -> Result<usize, PipeError> {
        assert_eq!(&s[..2], &[128, 6]);
        assert_eq!(b.len(), s[6] as usize);
        let d = [18, 1, 0, 2, 0, 0, 0, 8, 3, 4, 1, 96, 0, 6, 1, 2, 3, 1];
        b.copy_from_slice(if s[3] == 1 { &d[..b.len()] } else { &CFG });
        Ok(b.len())
    }
    async fn control_out(&mut self, s: &[u8; 8], b: &[u8]) -> Result<(), PipeError> {
        assert!(b.is_empty());
        let mut log = self.control.borrow_mut();
        log.push(*s);
        if self.fail == log.len() {
            return Err(PipeError::BadResponse);
        }
        Ok(())
    }
    async fn request_in(&mut self, b: &mut [u8]) -> Result<usize, PipeError> {
        self.started.set(true);
        if self.stall.get() {
            core::future::pending::<()>().await
        }
        b[..4].copy_from_slice(&[1, self.line.get(), 8, 9]);
        Ok(4)
    }
    async fn request_out(&mut self, b: &[u8], _: bool) -> Result<(), PipeError> {
        self.started.set(true);
        if self.stall.get() {
            core::future::pending::<()>().await
        }
        self.writes.borrow_mut().push(b.len());
        Ok(())
    }
    fn set_timeout(&mut self, _: TimeoutConfig) {}
    fn reset_data_toggle(&mut self) {}
}
fn run<F: Future>(f: F) -> F::Output {
    let mut f = core::pin::pin!(f);
    let mut cx = core::task::Context::from_waker(core::task::Waker::noop());
    for _ in 0..1500 {
        if let core::task::Poll::Ready(x) = f.as_mut().poll(&mut cx) {
            return x;
        }
        std::thread::sleep(std::time::Duration::from_millis(1))
    }
    panic!("timeout")
}
#[test]
fn enumeration() {
    for i in 0..7 {
        let mut bus = Mock {
            fail: i + 3,
            ..Default::default()
        };
        assert!(matches!(run(connect(&mut bus)),Err(Fault::Setup(k)) if k==i));
        assert!(bus.removed.get());
    }
    let mut bus = Mock::default();
    let view = bus.clone();
    let mut port = run(connect(&mut bus)).unwrap();
    assert_eq!(
        view.control.borrow().as_slice(),
        &[
            [0, 5, 1, 0, 0, 0, 0, 0],
            [0, 9, 1, 0, 0, 0, 0, 0],
            setup(0, 0),
            setup(3, 5),
            setup(4, 8),
            setup(2, 0),
            setup(1, 771),
            setup(0, 1),
            setup(0, 2)
        ]
    );
    run(port.send(&[7; 129])).unwrap();
    assert_eq!(*view.writes.borrow(), [64, 64, 1]);
    let mut b = [0; 64];
    assert_eq!(run(port.receive(&mut b)).unwrap().bytes, &[8, 9]);
    view.stall.set(true);
    {
        let mut f = core::pin::pin!(port.receive(&mut b));
        assert!(
            f.as_mut()
                .poll(&mut core::task::Context::from_waker(
                    core::task::Waker::noop()
                ))
                .is_pending()
        )
    }
    assert_eq!(run(port.receive(&mut b)), Err(Fault::Interrupted));
    drop(port);
    assert!(bus.removed.get());
}

#[test]
fn unplug_during_bulk() {
    let mut bus = Mock::default();
    let view = bus.clone();
    let mut port = run(connect(&mut bus)).unwrap();
    let mut b = [0; 64];
    view.line.set(2);
    assert_eq!(run(port.receive(&mut b)), Err(Fault::Line(2)));
    view.line.set(0);
    assert_eq!(run(port.receive(&mut b)).unwrap().bytes, &[8, 9]);
    view.stall.set(true);
    interrupted(port.receive(&mut b), &view);
    assert_eq!(run(port.send(&[1])), Err(Fault::Interrupted));
    drop(port);
    assert!(bus.removed.get());
}
#[test]
fn full_geometry() {
    let mut s = Region::reserved(Nor(vec![255; 4096 + 131072], usize::MAX), 4096, 131072).unwrap();
    let mut m = Memory::new();
    let mut r = Recorder::create(&mut s, &mut m, ID).unwrap();
    let first = r.commit(stamp(0), &[10; 8192]).unwrap();
    let mut bins = [10; 8192];
    bins[8191] = 19;
    let last = r.commit(stamp(1), &bins).unwrap();
    let d = Disk::fat16();
    let vm = VolumeManager::new(d.clone(), Time);
    assert_eq!(archive(&vm, "FULL.WFR", &mut s, &mut m, ID).unwrap(), last);
    let mut n = 0;
    replay(
        &VolumeManager::new(d, Time),
        "FULL.WFR",
        &mut m,
        last,
        |v| {
            if n == 0 {
                assert_eq!(v.key, first);
                assert_eq!(v.row, &[10; 8192]);
            } else {
                assert_eq!(v.key, last);
                assert_eq!(v.row[8191], 9);
                assert_eq!(v.spectrum[8191], 19);
                assert!(v.row[..8191].iter().all(|&x| x == 0));
            }
            n += 1;
        },
    )
    .unwrap();
    assert_eq!(n, 2);
}
#[test]
fn torn_bits() {
    let mut mem = Memory::new();
    let mut src = blank();
    let mut r = Recorder::create(&mut src, &mut mem, ID).unwrap();
    let prior = r.commit(stamp(0), &[2; 128]).unwrap();
    let offset = r.bytes_used() + 4096;
    r.commit(stamp(1), &[6; 128]).unwrap();
    let base = src.into_inner();
    for marker in 1..=254 {
        let mut f = base.clone();
        f.0[offset + 53] = marker;
        f.0[offset + 60..].fill(255);
        let mut s = Region::reserved(f, 4096, 4096).unwrap();
        let mut r = Recorder::open(&mut s, &mut mem, ID).unwrap();
        assert_eq!(r.read(Some(prior)).unwrap().spectrum, &[2; 128]);
        r.commit(stamp(1), &[7; 128]).unwrap();
        assert_eq!(
            Recorder::open(&mut s, &mut mem, ID)
                .unwrap()
                .read(None)
                .unwrap()
                .row,
            &[5; 128]
        );
    }
    for i in (0..16).chain(60..64) {
        for bit in 0..8 {
            let mut f = base.clone();
            let b = &mut f.0[offset + i];
            let mask = 1 << bit;
            if *b & mask != 0 {
                continue;
            }
            *b |= mask;
            if i < 16 {
                f.0[offset + 16..].fill(255)
            }
            let mut s = Region::reserved(f, 4096, 4096).unwrap();
            assert_eq!(
                Recorder::open(&mut s, &mut mem, ID)
                    .unwrap()
                    .read(None)
                    .unwrap()
                    .key,
                prior
            );
        }
    }
    let mut bad = base;
    bad.0[offset + 53] = 254;
    let mut s = Region::reserved(bad, 4096, 4096).unwrap();
    assert!(Recorder::open(&mut s, &mut mem, ID).is_err());
}

struct WakeFlag(core::sync::atomic::AtomicBool);
impl std::task::Wake for WakeFlag {
    fn wake(self: std::sync::Arc<Self>) {
        self.0.store(true, core::sync::atomic::Ordering::SeqCst)
    }
}
fn interrupted<T: core::fmt::Debug>(f: impl Future<Output = Result<T, Fault>>, view: &Mock) {
    let w = std::sync::Arc::new(WakeFlag(false.into()));
    let wk = core::task::Waker::from(w.clone());
    let mut cx = core::task::Context::from_waker(&wk);
    let mut f = core::pin::pin!(f);
    view.started.set(false);
    assert!(f.as_mut().poll(&mut cx).is_pending());
    assert!(view.started.get());
    view.detach.set(true);
    view.notify.take().unwrap().wake();
    assert!(w.0.load(core::sync::atomic::Ordering::SeqCst));
    assert!(matches!(
        f.as_mut().poll(&mut cx),
        core::task::Poll::Ready(Err(Fault::Interrupted))
    ));
}
#[test]
fn retry_and_unplug_during_out() {
    let mut bus = Mock::default();
    let view = bus.clone();
    drop(run(connect(&mut bus)).unwrap());
    let mut port = run(retry(&mut bus)).unwrap();
    assert!(view.reset.get());
    view.stall.set(true);
    interrupted(port.send(&[7; 129]), &view);
    assert!(view.writes.borrow().is_empty());
}
mod kani_replay {
    #[derive(Debug)]
    enum Reject {
        Regression,
        Overflow,
    }
    mod under_test {
        include!("../native-design/ownership/channels.rs");
        pub(super) fn run() {
            let mut p = [2058003799, 965106685];
            let n = [2092260351, 1577483257];
            let mut t = [18446744071617291264, 18446744072113615863];
            let mut row = [0; 2];
            validate(true, &p, &n, &t).unwrap();
            assert!(row_call(&p, &n, &mut row));
            merge(true, &mut p, &n, &mut t);
            assert_eq!(row, n);
            let mass = row[0] as u64 + row[1] as u64;
            row.swap(0, 1);
            assert_eq!(mass, row[0] as u64 + row[1] as u64);
            assert_ne!(row, n);
        }
        fn row_call(p: &[u32], n: &[u32], out: &mut [u32]) -> bool {
            row(true, p, n, out)
        }
    }
    #[test]
    fn witness() {
        under_test::run();
    }
}
