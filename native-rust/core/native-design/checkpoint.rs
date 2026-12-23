//! WFC1. Dedicated erased range, little endian. No channel arrays on the stack.
//! The bank manager must select the checkpoint and matching tail together.
use super::*;
use journal::{crc, Storage, PAGE};
const H: usize = 80;
const SEAL: &[u8; 4] = b"CKOK";

/// Zero indicates unsupported geometry.
pub const fn size(n: usize) -> usize {
    if n == 0 || n > 8192 {
        return 0;
    }
    (H + n * 16 + 8).div_ceil(PAGE) * PAGE
}

fn header(n: usize, m: Meta) -> [u8; H] {
    let mut h = [0; H];
    h[..4].copy_from_slice(b"WFC1");
    h[4..8].copy_from_slice(&(n as u32).to_le_bytes());
    let k = m.key;
    let (event, missing) = match m.event {
        Event::First => (1, 0),
        Event::Next => (2, 0),
        Event::Gap { missing } => (3, missing),
        Event::Reset => (4, 0),
        Event::Baseline => (5, 0),
        Event::UserReset => (6, 0),
    };
    for (dst, v) in h[8..64].chunks_exact_mut(8).zip([
        k.stream.0,
        k.row.0,
        k.epoch.0,
        k.seq.0,
        k.time.0,
        m.duration_us,
        missing,
    ]) {
        dst.copy_from_slice(&v.to_le_bytes());
    }
    h[64..68].copy_from_slice(&m.crc.to_le_bytes());
    h[68] = event;
    // The original reader checks the entire canonical header (including padding).
    // 1: this epoch uses a separate raw reference. 2: a previous
    // epoch had such a reference but the device has since reset.
    h[69] = if m.rebased { 1 } else if m.contains_baseline { 2 } else { 0 };
    h
}

fn parse(h: &[u8; H], n: usize, stream: StreamId) -> Result<Meta, Error> {
    let get = |i: usize| u64::from_le_bytes(h[i..i + 8].try_into().unwrap());
    let key = Key {
        stream,
        row: RowId(get(16)),
        epoch: Epoch(get(24)),
        seq: FrameSeq(get(32)),
        time: DeviceUs(get(40)),
    };
    let duration_us = get(48);
    let missing = get(56);
    let continuous = duration_us < key.time.0;
    let event = match h[68] {
        1 if key.row.0 == 1 && duration_us == key.time.0 => Event::First,
        2 if key.row.0 > 1 && continuous && key.seq.0 > 0 => Event::Next,
        3 if key.row.0 > 1 && continuous && missing > 0 && missing < key.seq.0 => {
            Event::Gap { missing }
        }
        4 if key.row.0 > 1 && duration_us == key.time.0 && key.epoch.0 > 0 => Event::Reset,
        5 if key.row.0 > 1 && duration_us == 0 && key.seq.0 == 0 && key.time.0 > 0 => Event::Baseline,
        6 if key.row.0 > 1 && key.epoch.0 > 0 && key.seq.0 == 0
            && duration_us == key.time.0 && h[69] == 0 => Event::UserReset,
        _ => return Err(Error::Corrupt),
    };
    let rebased = h[69] == 1;
    if rebased {
        if key.epoch.0 == 0 || match event {
            Event::Baseline => false,
            Event::Next | Event::Gap { .. } => key.row.0 < 3,
            _ => true,
        } {
            return Err(Error::Corrupt);
        }
    } else if event == Event::Baseline {
        return Err(Error::Corrupt);
    }
    if h[69] == 2
        && (key.epoch.0 < 2 || key.row.0 < 3 || (key.row.0 == 3 && event != Event::Reset))
    {
        return Err(Error::Corrupt);
    }
    let m = Meta {
        contains_baseline: h[69] != 0,
        rebased,
        key,
        event,
        duration_us,
        crc: u32::from_le_bytes(h[64..68].try_into().unwrap()),
    };
    if (duration_us == 0 && event != Event::Baseline) || header(n, m) != *h {
        return Err(Error::Corrupt);
    }
    Ok(m)
}

fn geometry(s: &dyn Storage, n: usize) -> Result<usize, Error> {
    let len = size(n);
    if len == 0 || s.capacity() < len {
        return Err(Error::Geometry);
    }
    Ok(len)
}

fn program(s: &mut dyn Storage, at: usize, b: &[u8]) -> Result<(), Error> {
    s.program(at, b)?;
    let mut v = [0; PAGE];
    s.read(at, &mut v[..b.len()])?;
    if v[..b.len()] != *b {
        return Err(Error::Corrupt);
    }
    Ok(())
}

fn write<const N: usize>(s: &mut dyn Storage, m: Meta, mem: &Memory<N>) -> Result<(), Error> {
    let len = geometry(s, N)?;
    s.sync()?;
    let mut buf = [0; PAGE];
    for pos in (0..len).step_by(PAGE) {
        s.read(pos, &mut buf)?;
        if buf.iter().any(|&b| b != 255) {
            return Err(Error::AlreadyUsed);
        }
    }
    let mut c = !0;
    for pos in (0..len).step_by(PAGE) {
        buf.fill(0);
        if pos == 0 {
            buf[..H].copy_from_slice(&header(N, m));
        }
        let start = H.saturating_sub(pos);
        let first = pos.saturating_sub(H) / 16;
        for (i, b) in (first..N).zip(buf[start..].chunks_exact_mut(16)) {
            b[..4].copy_from_slice(&mem.acc.previous()[i].to_le_bytes());
            b[4..12].copy_from_slice(&mem.acc.view()[i].to_le_bytes());
            b[12..].copy_from_slice(&mem.delta[i].to_le_bytes());
        }
        let limit = if pos + PAGE == len { PAGE - 8 } else { PAGE };
        c = crc(c, &buf[..limit]);
        program(s, pos, &buf[..limit])?;
    }
    program(s, len - 8, &(!c).to_le_bytes())?;
    s.sync()?;
    program(s, len - 4, SEAL)?;
    s.sync()?;
    audit(s, m, mem)
}

fn read_header<const N: usize>(
    s: &mut dyn Storage,
    stream: StreamId,
) -> Result<(Meta, u32), Error> {
    geometry(s, N)?;
    s.sync()?;
    let mut h = [0; H];
    s.read(0, &mut h)?;
    Ok((parse(&h, N, stream)?, crc(!0, &h)))
}

fn payload<const N: usize>(
    s: &mut dyn Storage,
    m: Meta,
    mut c: u32,
    mut visit: impl FnMut(usize, u32, u64, u32) -> Result<(), Error>,
) -> Result<(), Error> {
    let end = size(N) - 8;
    let mut buf = [0; PAGE];
    let mut pos = H;
    let mut i = 0;
    while pos < end {
        let count = (PAGE - pos % PAGE).min(end - pos);
        let b = &mut buf[..count];
        s.read(pos, b)?;
        c = crc(c, b);
        let used = count.min((N - i) * 16);
        if b[used..].iter().any(|&v| v != 0) {
            return Err(Error::Corrupt);
        }
        for item in b[..used].chunks_exact(16) {
            let p = u32::from_le_bytes(item[..4].try_into().unwrap());
            let t = u64::from_le_bytes(item[4..12].try_into().unwrap());
            let d = u32::from_le_bytes(item[12..].try_into().unwrap());
            if m.rebased {
                // A large raw reference can exceed every measured count so far.
                // Each contributing record before the current one adds at most u32::MAX.
                let limit = (m.key.row.0 - 1 - u64::from(m.event != Event::Baseline))
                    .saturating_mul(u32::MAX as u64);
                if d > p || t < u64::from(d) || t - u64::from(d) > limit
                    || (m.event == Event::Baseline && d != 0)
                {
                    return Err(Error::Corrupt);
                }
            } else if t < u64::from(p)
                || t - u64::from(p) > (m.key.row.0 - 1).saturating_mul(u32::MAX as u64)
                || d > p
                || (matches!(m.event, Event::First | Event::Reset | Event::UserReset) && d != p)
                || (matches!(m.event, Event::First | Event::UserReset) && t != u64::from(p))
            {
                return Err(Error::Corrupt);
            }
            visit(i, p, t, d)?;
            i += 1;
        }
        pos += count;
    }
    s.read(end, &mut buf[..8])?;
    if i != N || buf[..4] != (!c).to_le_bytes() || &buf[4..8] != SEAL {
        return Err(Error::Corrupt);
    }
    Ok(())
}

fn audit<const N: usize>(s: &mut dyn Storage, last: Meta, mem: &Memory<N>) -> Result<(), Error> {
    let (m, c) = read_header::<N>(s, last.key.stream)?;
    if header(N, m) != header(N, last) {
        return Err(Error::Corrupt);
    }
    payload::<N>(s, m, c, |i, p, t, d| {
        if (p, t, d) != (mem.acc.previous()[i], mem.acc.view()[i], mem.delta[i]) {
            return Err(Error::Corrupt);
        }
        Ok(())
    })
}

impl<'a, S: Storage, const N: usize> Recorder<'a, S, N> {
    fn checkpoint_meta(&self) -> Result<Meta, Error> {
        if self.halted {
            return Err(Error::Reopen);
        }
        self.last.ok_or(Error::Empty)
    }
    pub fn save_checkpoint(&self, dst: &mut impl Storage) -> Result<(), Error> {
        write(dst, self.checkpoint_meta()?, self.mem)
    }
    pub fn audit_checkpoint(&self, src: &mut impl Storage) -> Result<(), Error> {
        audit(src, self.checkpoint_meta()?, self.mem)
    }
    pub fn open_checkpoint(
        store: &'a mut S,
        mem: &'a mut Memory<N>,
        stream: StreamId,
        checkpoint: &mut impl Storage,
    ) -> Result<Self, Error> {
        let mut r = Self::blank(store, mem, stream)?;
        let (m, c) = read_header::<N>(checkpoint, stream)?;
        let delta = &mut r.mem.delta;
        r.mem
            .acc
            .import_checkpoint(m.key.epoch, m.key.seq, |prev, total| {
                payload::<N>(checkpoint, m, c, |i, p, t, d| {
                    prev[i] = p;
                    total[i] = t;
                    delta[i] = d;
                    Ok(())
                })
            })?;
        r.last = Some(m);
        r.from_checkpoint = true;
        r.scan(|_| {})?;
        Ok(r)
    }

    /// The caller must already have switched the store to a fresh tail.
    pub fn attach_tail(&mut self) -> Result<(), Error> {
        self.checkpoint_meta()?;
        self.halted = true;
        self.finish_switch()
    }
    fn finish_switch(&mut self) -> Result<(), Error> {
        let len = self.store.capacity();
        if len < journal::stride(N) || len % PAGE != 0 {
            return Err(Error::Geometry);
        }
        self.store.sync()?;
        if !journal::erased(self.store, 0, len)? {
            return Err(Error::AlreadyUsed);
        }
        self.capacity = len;
        self.next = 0;
        self.from_checkpoint = true;
        self.halted = false;
        Ok(())
    }

    /// The bank manager must durably select the new checkpoint and its own
    /// erased tail together before returning success. Any failure requires reopen.
    pub fn rotate_with(
        &mut self,
        f: impl FnOnce(
            &mut S,
            &mut dyn FnMut(&mut dyn Storage) -> Result<(), Error>,
        ) -> Result<(), Error>,
    ) -> Result<(), Error> {
        let m = self.checkpoint_meta()?;
        self.halted = true;
        let mut saved = None;
        let mem = &*self.mem;
        f(self.store, &mut |s| {
            let result = if saved.is_some() {
                Err(Error::AlreadyUsed)
            } else {
                write(s, m, mem)
            };
            saved = Some(result);
            result
        })?;
        saved.ok_or(Error::Empty)??;
        self.finish_switch()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use journal::Io;
    use std::{vec, vec::Vec};
    const ID: StreamId = StreamId(47);
    struct Disk(Vec<u8>, Option<usize>, bool);
    impl Disk {
        fn new(len: usize) -> Self {
            Self(vec![255; len], None, false)
        }
    }
    impl Storage for Disk {
        fn capacity(&self) -> usize {
            self.0.len()
        }
        fn read(&mut self, at: usize, b: &mut [u8]) -> Result<(), Io> {
            b.copy_from_slice(self.0.get(at..at + b.len()).ok_or(Io)?);
            Ok(())
        }
        fn program(&mut self, at: usize, b: &[u8]) -> Result<(), Io> {
            if self.2 {
                assert!(at % PAGE + b.len() <= PAGE);
            }
            for (i, x) in b.iter().enumerate() {
                if let Some(ref mut budget) = self.1 {
                    if *budget == 0 {
                        return Err(Io);
                    }
                    *budget -= 1;
                }
                assert_eq!(self.0[at + i], 255);
                self.0[at + i] = *x;
            }
            Ok(())
        }
        fn sync(&mut self) -> Result<(), Io> {
            Ok(())
        }
    }
    fn stamp(e: u64, q: u64, k: Evidence) -> Stamp {
        Stamp {
            epoch: Epoch(e),
            seq: FrameSeq(q),
            time: DeviceUs(q + 1),
            evidence: k,
        }
    }
    #[test]
    fn rotate_and_reopen() {
        const N: usize = 28;
        let mut mem = Memory::<N>::new();
        let mut log = Disk::new(2048);
        let mut cp = Disk::new(size(N));
        cp.2 = true;
        let mut r = Recorder::create(&mut log, &mut mem, ID).unwrap();
        let init = core::array::from_fn(|i| i as u32);
        r.commit(stamp(1, 0, Evidence::Start), &init).unwrap();
        r.commit(stamp(2, 0, Evidence::ConfirmedReset), &[5; N])
            .unwrap();
        let mut bins = [5; N];
        bins[N - 1] = 12;
        let key = r.commit(stamp(2, 3, Evidence::Continuous), &bins).unwrap();
        r.rotate_with(|s, save| {
            save(&mut cp)?;
            *s = Disk::new(1024);
            Ok(())
        })
        .unwrap();
        assert_eq!(r.bytes_used(), 0);
        assert_eq!(r.history(|_| panic!()), Err(Error::Reopen));
        r.audit_checkpoint(&mut cp).unwrap();
        assert_eq!(r.read(Some(key)).unwrap().row[N - 1], 7);
        let mut again = Recorder::open_checkpoint(&mut log, &mut mem, ID, &mut cp).unwrap();
        let v = again.read(Some(key)).unwrap();
        assert_eq!(v.duration_us, 3);
        assert_eq!(v.event, Event::Gap { missing: 2 });
        assert_eq!(v.spectrum[N - 1], 39);
        assert_eq!(v.row[N - 1], 7);
        assert_eq!(
            again.commit(stamp(2, 3, Evidence::Continuous), &bins),
            Err(Error::InvalidFrame(Reject::Duplicate))
        );
        bins[0] = 7;
        let next = again
            .commit(stamp(2, 4, Evidence::Continuous), &bins)
            .unwrap();
        assert_eq!(next.row, RowId(4));
        let mut tail = Recorder::open_checkpoint(&mut log, &mut mem, ID, &mut cp).unwrap();
        let v = tail.read(Some(next)).unwrap();
        assert_eq!(v.spectrum[0], 7);
        assert_eq!(v.row[0], 2);
        assert_eq!(v.row[N - 1], 0);
        assert_eq!(v.spectrum[N - 1], 39);
        assert_eq!(tail.history(|_| panic!()), Err(Error::Reopen));
        assert_eq!(tail.audit_checkpoint(&mut cp), Err(Error::Corrupt));
    }
    #[test]
    fn cuts_and_corruption() {
        let mut mem = Memory::<2>::new();
        let mut log = Disk::new(1024);
        let mut r = Recorder::create(&mut log, &mut mem, ID).unwrap();
        let mut cp = Disk::new(size(2));
        assert_eq!(r.save_checkpoint(&mut cp), Err(Error::Empty));
        let key = r.commit(stamp(1, 1, Evidence::Start), &[1, 2]).unwrap();
        assert_eq!(
            r.save_checkpoint(&mut Disk::new(size(2) - 1)),
            Err(Error::Geometry)
        );
        let mut m2 = Memory::<2>::new();
        let mut tail = Disk::new(512);
        for cut in 0..size(2) {
            let mut d = Disk::new(size(2));
            d.1 = Some(cut);
            assert_eq!(r.save_checkpoint(&mut d), Err(Error::Io));
            assert!(Recorder::open_checkpoint(&mut tail, &mut m2, ID, &mut d).is_err());
        }
        r.save_checkpoint(&mut cp).unwrap();
        assert_eq!(r.save_checkpoint(&mut cp), Err(Error::AlreadyUsed));
        for i in 0..cp.capacity() {
            cp.0[i] ^= 1;
            assert_eq!(r.audit_checkpoint(&mut cp), Err(Error::Corrupt));
            assert!(Recorder::open_checkpoint(&mut tail, &mut m2, ID, &mut cp).is_err());
            cp.0[i] ^= 1;
        }
        assert!(Recorder::open_checkpoint(&mut tail, &mut m2, StreamId(1), &mut cp).is_err());
        assert_eq!(r.read(Some(key)).unwrap().spectrum, &[1, 2]);
        cp.0[H + 12] = 3;
        let end = cp.capacity() - 8;
        let c = !crc(!0, &cp.0[..end]);
        cp.0[end..end + 4].copy_from_slice(&c.to_le_bytes());
        assert!(Recorder::open_checkpoint(&mut tail, &mut m2, ID, &mut cp).is_err());
    }
    #[test]
    fn full_width_checkpoint() {
        const N: usize = 8192;
        static MEM: std::sync::Mutex<Memory<N>> = std::sync::Mutex::new(Memory::new());
        static INITIAL: [u32; N] = [u32::MAX; N];
        static AFTER: [u32; N] = [1; N];
        let mut mem = MEM.lock().unwrap();
        let mut log = Disk::new(2 * journal::stride(N));
        let mut r = Recorder::create(&mut log, &mut *mem, ID).unwrap();
        r.commit(stamp(1, 0, Evidence::Start), &INITIAL).unwrap();
        let k = r
            .commit(stamp(2, 0, Evidence::ConfirmedReset), &AFTER)
            .unwrap();
        let mut cp = Disk::new(size(N));
        cp.2 = true;
        r.save_checkpoint(&mut cp).unwrap();
        let mut tail = Disk::new(journal::stride(N));
        let restored = Recorder::open_checkpoint(&mut tail, &mut *mem, ID, &mut cp).unwrap();
        let v = restored.read(Some(k)).unwrap();
        assert!(v.spectrum.iter().all(|&x| x == 1u64 << 32));
        assert_eq!(v.row, &AFTER);
    }

    #[test]
    fn failed_rotation_halts() {
        let mut log = Disk::new(512);
        let mut mem = Memory::<2>::new();
        let mut r = Recorder::create(&mut log, &mut mem, ID).unwrap();
        r.commit(stamp(1, 0, Evidence::Start), &[7, 8]).unwrap();
        assert_eq!(r.rotate_with(|_, _| Err(Error::Io)), Err(Error::Io));
        assert_eq!(r.attach_tail(), Err(Error::Reopen));
        assert!(matches!(r.read(None), Err(Error::Reopen)));
        let mut r = Recorder::open(&mut log, &mut mem, ID).unwrap();
        assert_eq!(r.rotate_with(|_, _| Ok(())), Err(Error::Empty));
        assert!(matches!(r.read(None), Err(Error::Reopen)));
        let mut r = Recorder::open(&mut log, &mut mem, ID).unwrap();
        assert_eq!(
            r.rotate_with(|_, save| save(&mut Disk::new(size(2)))),
            Err(Error::AlreadyUsed)
        );
        assert!(matches!(r.read(None), Err(Error::Reopen)));
    }
}

/// Sequential audit from the initial bank, using a separate caller-owned Memory.
/// The caller supplies an ordered, stable chain of banks and its expected end key.
/// All visitor output is provisional until every push and the final read succeed.
/// Discard the entire output on any failure. Any failed push or read poisons this replay.
pub struct Replay<'a, const N: usize> {
    mem: &'a mut Memory<N>,
    stream: StreamId,
    last: Option<Meta>,
    halted: core::cell::Cell<bool>,
}

impl<'a, const N: usize> Replay<'a, N> {
    pub fn new(mem: &'a mut Memory<N>, stream: StreamId) -> Self {
        mem.acc.clear();
        Self {
            mem,
            stream,
            last: None,
            halted: core::cell::Cell::new(false),
        }
    }

    /// Pass None only for the initial bank. Subsequent snapshots are compared
    /// against the reconstructed state; their last row is never emitted again.
    pub fn push(
        &mut self,
        tail: &mut impl Storage,
        cp: Option<&mut dyn Storage>,
        visit: impl FnMut(View<'_, N>),
    ) -> Result<Key, Error> {
        if self.halted.replace(true) {
            return Err(Error::Reopen);
        }
        let capacity = tail.capacity();
        if self.stream.0 == 0
            || size(N) == 0
            || capacity < journal::stride(N)
            || capacity % PAGE != 0
        {
            return Err(Error::Geometry);
        }
        match (self.last, cp) {
            (None, None) => {}
            (Some(last), Some(src)) => audit(src, last, self.mem)?,
            _ => return Err(Error::Corrupt),
        }
        tail.sync()?;
        let mut recorder = Recorder {
            store: tail,
            mem: &mut *self.mem,
            stream: self.stream,
            next: 0,
            capacity,
            last: self.last,
            halted: true,
            from_checkpoint: self.last.is_some(),
        };
        recorder.scan(visit)?;
        let last = recorder.last.ok_or(Error::Empty)?;
        self.last = Some(last);
        self.halted.set(false);
        Ok(last.key)
    }

    /// Only a successful lookup of the externally expected end key confirms
    /// the end of the chain. A missing suffix cannot be inferred from a prefix.
    pub fn read(&self, expected: Key) -> Result<View<'_, N>, Error> {
        if self.halted.replace(true) {
            return Err(Error::Reopen);
        }
        let m = self.last.ok_or(Error::Empty)?;
        if m.key != expected {
            return Err(Error::Stale);
        }
        self.halted.set(false);
        Ok(View {
            contains_baseline: m.contains_baseline,
            key: m.key,
            event: m.event,
            duration_us: m.duration_us,
            spectrum: self.mem.acc.view(),
            row: &self.mem.delta,
        })
    }
}

#[cfg(test)]
mod replay_tests {
    use super::*;
    use journal::Io;
    const ID: StreamId = StreamId(53);
    struct Bank([u8; 512]);
    impl Storage for Bank {
        fn capacity(&self) -> usize {
            self.0.len()
        }
        fn read(&mut self, at: usize, out: &mut [u8]) -> Result<(), Io> {
            out.copy_from_slice(self.0.get(at..at + out.len()).ok_or(Io)?);
            Ok(())
        }
        fn program(&mut self, at: usize, data: &[u8]) -> Result<(), Io> {
            self.0.get_mut(at..at + data.len()).ok_or(Io)?.copy_from_slice(data);
            Ok(())
        }
        fn sync(&mut self) -> Result<(), Io> {
            Ok(())
        }
    }
    fn stamp(q: u64) -> Stamp {
        Stamp {
            epoch: Epoch(0),
            seq: FrameSeq(q),
            time: DeviceUs(q + 1),
            evidence: if q == 0 { Evidence::Start } else { Evidence::Continuous },
        }
    }

    #[test]
    fn replay_distinct_rows_and_empty_tail() {
        let mut mem = Memory::<2>::new();
        let mut first = Bank([255; 512]);
        let mut cp = Bank([255; 512]);
        let mut tail = Bank([255; 512]);
        let mut writer = Recorder::create(&mut first, &mut mem, ID).unwrap();
        let a = writer.commit(stamp(0), &[8, 4]).unwrap();
        writer.save_checkpoint(&mut cp).unwrap();
        let mut writer = Recorder::open_checkpoint(&mut tail, &mut mem, ID, &mut cp).unwrap();
        let b = writer.commit(stamp(3), &[8, 9]).unwrap();
        let mut end = Bank([255; 512]);
        writer.save_checkpoint(&mut end).unwrap();

        let mut replay = Replay::new(&mut mem, ID);
        assert_eq!(replay.push(&mut first, None, |v| assert_eq!(v.key, a)), Ok(a));
        let mut count = 0;
        let result = replay.push(&mut tail, Some(&mut cp), |v| {
            count += 1;
            assert_eq!(v.key, b);
            assert_eq!(v.event, Event::Gap { missing: 2 });
            assert_eq!(v.row, &[0, 5]);
        });
        assert_eq!(result, Ok(b));
        assert_eq!(count, 1);
        assert_eq!(replay.push(&mut Bank([255; 512]), Some(&mut end), |_| panic!()), Ok(b));
        assert_eq!(replay.read(b).unwrap().spectrum, &[8, 9]);
        assert!(matches!(replay.read(a), Err(Error::Stale)));
        assert!(matches!(replay.read(b), Err(Error::Reopen)));
    }

    #[test]
    fn replay_rejects_resealed_divergence_and_bad_order() {
        let mut mem = Memory::<2>::new();
        let mut first = Bank([255; 512]);
        let mut cp = Bank([255; 512]);
        let mut tail = Bank([255; 512]);
        let mut writer = Recorder::create(&mut first, &mut mem, ID).unwrap();
        let key = writer.commit(stamp(0), &[8, 4]).unwrap();
        writer.save_checkpoint(&mut cp).unwrap();
        // Mutate all three fields consistently while preserving the key and CRC link.
        for pos in [H, H + 4, H + 12] {
            cp.0[pos] = 9;
        }
        let end = size(2) - 8;
        let checksum = !crc(!0, &cp.0[..end]);
        cp.0[end..end + 4].copy_from_slice(&checksum.to_le_bytes());
        let mut replay = Replay::new(&mut mem, ID);
        assert_eq!(replay.push(&mut first, None, |_| {}), Ok(key));
        assert_eq!(replay.push(&mut tail, Some(&mut cp), |_| panic!()), Err(Error::Corrupt));
        assert!(matches!(replay.read(key), Err(Error::Reopen)));
        assert_eq!(replay.push(&mut first, None, |_| panic!()), Err(Error::Reopen));
        let mut replay = Replay::new(&mut mem, ID);
        assert_eq!(replay.push(&mut tail, Some(&mut cp), |_| panic!()), Err(Error::Corrupt));
        let mut replay = Replay::new(&mut mem, ID);
        assert_eq!(replay.push(&mut first, None, |_| {}), Ok(key));
        assert_eq!(replay.push(&mut tail, None, |_| panic!()), Err(Error::Corrupt));
    }

    #[test]
    fn replay_scan_error_invalidates_provisional_prefix() {
        let mut mem = Memory::<2>::new();
        let mut first = Bank([255; 512]);
        let mut writer = Recorder::create(&mut first, &mut mem, ID).unwrap();
        let key = writer.commit(stamp(0), &[9, 4]).unwrap();
        writer.commit(stamp(1), &[9, 8]).unwrap();
        first.0[PAGE + 64] ^= 1;
        let mut replay = Replay::new(&mut mem, ID);
        let mut count = 0;
        assert_eq!(replay.push(&mut first, None, |_| count += 1), Err(Error::Corrupt));
        assert_eq!(count, 1);
        assert!(matches!(replay.read(key), Err(Error::Reopen)));
        assert_eq!(replay.push(&mut first, None, |_| panic!()), Err(Error::Reopen));
    }
}
