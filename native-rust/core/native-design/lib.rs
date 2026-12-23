#![no_std]
#![forbid(unsafe_code)]

use wf_ownership::{Acc, Ready, Slot};
pub use wf_ownership::{Epoch, Event, FrameSeq, Reject};
pub mod checkpoint;
pub mod journal;
pub mod pipeline;
pub mod recovery;
#[cfg(test)]
mod snapshots;
#[cfg(test)]
extern crate std;
#[cfg(test)]
mod tests;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct StreamId(pub u64);
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RowId(pub u64);
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DeviceUs(pub u64);

/// Chosen by the device adapter; connection events alone cannot prove a reset.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Evidence {
    Start,
    Continuous,
    ConfirmedReset,
    /// A confirmed user reset clears totals. ConfirmedReset still folds
    /// the analyser's new counts into the preceding cumulative spectrum.
    UserReset,
    /// User-approved raw origin after a break. No cross-break delta.
    Baseline,
    Unknown,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Stamp {
    pub epoch: Epoch,
    pub seq: FrameSeq,
    pub time: DeviceUs,
    pub evidence: Evidence,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Key {
    pub stream: StreamId,
    pub row: RowId,
    pub epoch: Epoch,
    pub seq: FrameSeq,
    pub time: DeviceUs,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Error {
    Empty,
    AlreadyUsed,
    Stale,
    InvalidFrame(Reject),
    Ambiguous,
    Clock,
    Full,
    Corrupt,
    Format,
    Io,
    Reopen,
    Geometry,
}

#[derive(Debug)]
pub struct View<'a, const N: usize> {
    pub key: Key,
    pub event: Event,
    /// True for all cumulative spectra after an excluded raw origin.
    pub contains_baseline: bool,
    pub duration_us: u64,
    pub spectrum: &'a [u64; N],
    pub row: &'a [u32; N],
}

#[derive(Clone, Copy)]
struct Meta {
    key: Key,
    event: Event,
    duration_us: u64,
    crc: u32,
    // A raw origin was excluded from totals in this epoch.
    rebased: bool,
    // A previous epoch can also have an excluded origin.
    contains_baseline: bool,
}

/// Allocate outside a task stack. Internal data cannot be published separately.
pub struct Memory<const N: usize> {
    acc: Acc<N>,
    staging: [u32; N],
    delta: [u32; N],
}
impl<const N: usize> Memory<N> {
    pub const fn new() -> Self {
        Self {
            acc: Acc::new(),
            staging: [0; N],
            delta: [0; N],
        }
    }
}

/// The only publisher. Exclusive access covers the store and the live frame.
pub struct Recorder<'a, S: journal::Storage, const N: usize> {
    store: &'a mut S,
    mem: &'a mut Memory<N>,
    stream: StreamId,
    next: usize,
    capacity: usize,
    last: Option<Meta>,
    halted: bool,
    from_checkpoint: bool,
}

fn plan<const N: usize>(
    last: Option<Meta>,
    stream: StreamId,
    stamp: Stamp,
    acc: &Acc<N>,
    slot: &Slot<'_, Ready, N>,
) -> Result<Meta, Error> {
    let duration_us = match (last, stamp.evidence) {
        (None, Evidence::Start) => stamp.time.0,
        (Some(m), Evidence::Continuous) if stamp.epoch == m.key.epoch => {
            if stamp.seq <= m.key.seq {
                return Err(Error::InvalidFrame(if stamp.seq == m.key.seq {
                    Reject::Duplicate
                } else {
                    Reject::Stale
                }));
            }
            stamp.time.0.checked_sub(m.key.time.0).ok_or(Error::Clock)?
        }
        (Some(m), Evidence::Baseline)
            if m.key.epoch.0.checked_add(1) == Some(stamp.epoch.0)
                && stamp.seq.0 == 0 && stamp.time.0 > 0 => 0,
        (Some(m), Evidence::UserReset)
            if m.key.epoch.0.checked_add(1) == Some(stamp.epoch.0)
                && stamp.seq.0 == 0 && stamp.time.0 > 0 => stamp.time.0,
        (Some(m), Evidence::ConfirmedReset)
            if m.key.epoch.0.checked_add(1) == Some(stamp.epoch.0) =>
        {
            stamp.time.0
        }
        _ => return Err(Error::Ambiguous),
    };
    let event = if stamp.evidence == Evidence::Baseline {
        Event::Baseline
    } else if stamp.evidence == Evidence::UserReset {
        // plan checked the new identity. No arithmetic on the old totals.
        Event::UserReset
    } else {
        if duration_us == 0 {
            return Err(Error::Clock);
        }
        acc.validate(slot).map_err(Error::InvalidFrame)?
    };
    let row = RowId(
        last.map_or(0, |m| m.key.row.0)
            .checked_add(1)
            .ok_or(Error::Full)?,
    );
    Ok(Meta {
        key: Key {
            stream,
            row,
            epoch: stamp.epoch,
            seq: stamp.seq,
            time: stamp.time,
        },
        event,
        duration_us,
        crc: 0,
        contains_baseline: stamp.evidence == Evidence::Baseline
            || (stamp.evidence != Evidence::UserReset && last.is_some_and(|m| m.contains_baseline)),
        rebased: stamp.evidence == Evidence::Baseline
            || (stamp.evidence == Evidence::Continuous && last.is_some_and(|m| m.rebased)),
    })
}
impl<'a, S: journal::Storage, const N: usize> Recorder<'a, S, N> {
    fn blank(store: &'a mut S, mem: &'a mut Memory<N>, stream: StreamId) -> Result<Self, Error> {
        let capacity = store.capacity();
        if stream.0 == 0
            || N == 0
            || N > 8192
            || capacity < journal::stride(N)
            || capacity % journal::PAGE != 0
        {
            return Err(Error::Geometry);
        }
        // An earlier writer may have failed after a read-visible seal.
        store.sync()?;
        mem.acc.clear();
        Ok(Self {
            store,
            mem,
            stream,
            next: 0,
            capacity,
            last: None,
            halted: false,
            from_checkpoint: false,
        })
    }
    /// Explicit provisioning, accepted only on a fully erased range.
    pub fn create(
        store: &'a mut S,
        mem: &'a mut Memory<N>,
        stream: StreamId,
    ) -> Result<Self, Error> {
        let r = Self::blank(store, mem, stream)?;
        if !journal::erased(r.store, 0, r.capacity)? {
            return Err(Error::AlreadyUsed);
        }
        Ok(r)
    }
    /// Open a dedicated initial bank, including an interrupted first commit.
    pub fn open_or_resume(
        store: &'a mut S,
        mem: &'a mut Memory<N>,
        stream: StreamId,
    ) -> Result<Self, Error> {
        let mut r = Self::blank(store, mem, stream)?;
        r.scan(|_| {})?;
        Ok(r)
    }
    pub fn open(store: &'a mut S, mem: &'a mut Memory<N>, stream: StreamId) -> Result<Self, Error> {
        let mut r = Self::blank(store, mem, stream)?;
        r.scan(|_| {})?;
        if r.last.is_none() {
            return Err(Error::Empty);
        }
        Ok(r)
    }
    pub fn bytes_used(&self) -> usize {
        self.next
    }
    /// Explicit first-use retry on a dedicated range. No previously committed data allowed.
    pub fn resume_first(
        store: &'a mut S,
        mem: &'a mut Memory<N>,
        stream: StreamId,
    ) -> Result<Self, Error> {
        let mut r = Self::blank(store, mem, stream)?;
        r.scan(|_| {})?;
        if r.last.is_some() {
            return Err(Error::AlreadyUsed);
        }
        Ok(r)
    }
    pub fn read(&self, expected: Option<Key>) -> Result<View<'_, N>, Error> {
        if self.halted {
            return Err(Error::Reopen);
        }
        let m = self.last.ok_or(Error::Empty)?;
        if expected.is_some_and(|k| k != m.key) {
            return Err(Error::Stale);
        }
        Ok(View {
            contains_baseline: m.contains_baseline,
            key: m.key,
            event: m.event,
            duration_us: m.duration_us,
            spectrum: self.mem.acc.view(),
            row: &self.mem.delta,
        })
    }
    /// Commit one measured interval or an explicit zero-duration raw origin.
    pub fn commit(&mut self, stamp: Stamp, bins: &[u32; N]) -> Result<Key, Error> {
        if self.halted {
            return Err(Error::Reopen);
        }
        if self.next == self.capacity {
            return Err(Error::Full);
        }
        let slot = Slot::new(&mut self.mem.staging)
            .begin()
            .complete(bins, stamp.epoch, stamp.seq);
        Writer {
            store: self.store,
            acc: &mut self.mem.acc,
            delta: &mut self.mem.delta,
            stream: self.stream,
            next: &mut self.next,
            last: &mut self.last,
            halted: &mut self.halted,
        }
        .accept(slot, stamp)
    }
    fn writer(&mut self) -> Writer<'_, S, N> {
        Writer {
            store: self.store,
            acc: &mut self.mem.acc,
            delta: &mut self.mem.delta,
            stream: self.stream,
            next: &mut self.next,
            last: &mut self.last,
            halted: &mut self.halted,
        }
    }
    pub fn commit_buffer(&mut self, stamp: Stamp, bins: &mut [u32; N]) -> Result<Key, Error> {
        if self.halted {
            return Err(Error::Reopen);
        }
        if self.next == self.capacity {
            return Err(Error::Full);
        }
        let slot = Slot::new(bins).begin().finish(stamp.epoch, stamp.seq);
        self.writer().accept(slot, stamp)
    }
    /// Replay under the same exclusive borrow. Visitors must discard output on error.
    pub fn history(&mut self, visit: impl FnMut(View<'_, N>)) -> Result<(), Error> {
        if self.halted || self.from_checkpoint {
            return Err(Error::Reopen);
        }
        let end = self.last.map(|m| (m.key, m.crc));
        self.halted = true;
        self.next = 0;
        self.last = None;
        self.mem.acc.clear();
        self.scan(visit)?;
        if end != self.last.map(|m| (m.key, m.crc)) {
            return Err(Error::Corrupt);
        }
        self.halted = false;
        Ok(())
    }
    fn scan(&mut self, mut visit: impl FnMut(View<'_, N>)) -> Result<(), Error> {
        while self.next < self.capacity {
            let pos = self.next;
            let prev = self.last.map_or(0, |v| v.crc);
            let (state, size) = journal::load(
                self.store,
                pos,
                self.stream,
                prev,
                &mut self.mem.staging,
                self.mem.acc.previous(),
            )?;
            match state {
                journal::State::Empty => {
                    if !journal::erased(self.store, pos, self.capacity - pos)? {
                        return Err(Error::Corrupt);
                    }
                    break;
                }
                journal::State::Torn => {}
                journal::State::Valid(stamp, row, crc) => {
                    let slot = Slot::new(&mut self.mem.staging)
                        .begin()
                        .finish(stamp.epoch, stamp.seq);
                    let mut m = plan(self.last, self.stream, stamp, &self.mem.acc, &slot)
                        .map_err(|_| Error::Corrupt)?;
                    if m.key.row != row {
                        return Err(Error::Corrupt);
                    }
                    m.crc = crc;
                    apply(&mut self.mem.acc, &mut self.mem.delta, slot, m.event)?;
                    self.last = Some(m);
                    visit(View {
                        contains_baseline: m.contains_baseline,
                        key: m.key,
                        event: m.event,
                        duration_us: m.duration_us,
                        spectrum: self.mem.acc.view(),
                        row: &self.mem.delta,
                    });
                }
            }
            self.next += size;
        }
        Ok(())
    }
}
fn apply<const N: usize>(
    acc: &mut Acc<N>,
    delta: &mut [u32; N],
    slot: Slot<'_, Ready, N>,
    event: Event,
) -> Result<(), Error> {
    if event == Event::Baseline {
        acc.baseline(slot).map_err(Error::InvalidFrame)?;
        delta.fill(0);
        return Ok(());
    }
    // Apply only after the new record is sealed, also on cold replay.
    if event == Event::UserReset {
        acc.clear();
    }
    let fresh = matches!(event, Event::First | Event::Reset | Event::UserReset);
    if !wf_ownership::row(fresh, acc.previous(), slot.view(), delta) {
        return Err(Error::Corrupt);
    }
    acc.consume(slot).1.map_err(Error::InvalidFrame)?;
    Ok(())
}

struct Writer<'a, S, const N: usize> {
    store: &'a mut S,
    acc: &'a mut Acc<N>,
    delta: &'a mut [u32; N],
    stream: StreamId,
    next: &'a mut usize,
    last: &'a mut Option<Meta>,
    halted: &'a mut bool,
}
impl<S: journal::Storage, const N: usize> Writer<'_, S, N> {
    fn accept(self, slot: Slot<'_, Ready, N>, stamp: Stamp) -> Result<Key, Error> {
        let mut m = plan(*self.last, self.stream, stamp, self.acc, &slot)?;
        let (span, count) = journal::layout(slot.view(), self.acc.previous(), stamp.evidence);
        if span > self.store.capacity() - *self.next {
            return Err(Error::Full);
        }
        *self.halted = true;
        m.crc = journal::write(
            self.store,
            *self.next,
            m.key,
            stamp.evidence,
            self.last.map_or(0, |v| v.crc),
            slot.view(),
            self.acc.previous(),
            count,
        )?;
        apply(self.acc, self.delta, slot, m.event)?;
        *self.next += span;
        *self.last = Some(m);
        *self.halted = false;
        Ok(m.key)
    }
}
