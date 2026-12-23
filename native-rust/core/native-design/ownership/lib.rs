#![no_std]
#![forbid(unsafe_code)]

mod channels;
pub use channels::row;

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct Epoch(pub u64);
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct FrameSeq(pub u64);
pub struct Empty;
pub struct Filling;
pub struct Ready {
    epoch: Epoch,
    seq: FrameSeq,
}

#[must_use]
pub struct Slot<'a, S, const N: usize> {
    bins: &'a mut [u32; N],
    state: S,
}

impl<'a, const N: usize> Slot<'a, Empty, N> {
    pub fn new(bins: &'a mut [u32; N]) -> Self {
        Self { bins, state: Empty }
    }
    pub fn begin(self) -> Slot<'a, Filling, N> {
        Slot {
            bins: self.bins,
            state: Filling,
        }
    }
}

impl<'a, const N: usize> Slot<'a, Filling, N> {
    // Host stand-in for a complete, validated DMA transfer.
    pub fn complete(self, data: &[u32; N], epoch: Epoch, seq: FrameSeq) -> Slot<'a, Ready, N> {
        self.bins.copy_from_slice(data);
        self.finish(epoch, seq)
    }
    pub fn finish(self, epoch: Epoch, seq: FrameSeq) -> Slot<'a, Ready, N> {
        Slot {
            bins: self.bins,
            state: Ready { epoch, seq },
        }
    }
}

impl<'a, const N: usize> Slot<'a, Ready, N> {
    pub fn identity(&self) -> (Epoch, FrameSeq) {
        (self.state.epoch, self.state.seq)
    }
    pub fn view(&self) -> &[u32; N] {
        self.bins
    }
    pub fn recycle(self) -> Slot<'a, Empty, N> {
        Slot::new(self.bins)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Event {
    First,
    Next,
    Gap { missing: u64 },
    Reset,
    /// User-requested start of a new cumulative spectrum.
    UserReset,
    /// Explicit new raw reference. No counts, elapsed time or reset inferred.
    Baseline,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Reject {
    Duplicate,
    Stale,
    EpochGap,
    Regression,
    Overflow,
}

pub struct Acc<const N: usize> {
    last: Option<(Epoch, FrameSeq)>,
    previous: [u32; N],
    totals: [u64; N],
}

impl<const N: usize> Acc<N> {
    pub const fn new() -> Self {
        Self {
            last: None,
            previous: [0; N],
            totals: [0; N],
        }
    }
    pub fn view(&self) -> &[u64; N] {
        &self.totals
    }

    pub fn consume<'a>(
        &mut self,
        frame: Slot<'a, Ready, N>,
    ) -> (Slot<'a, Empty, N>, Result<Event, Reject>) {
        let result = self.merge(&frame);
        (frame.recycle(), result)
    }

    /// Load into unpublished storage. On failure no imported state is retained.
    pub fn import_checkpoint<E>(
        &mut self,
        epoch: Epoch,
        seq: FrameSeq,
        load: impl FnOnce(&mut [u32; N], &mut [u64; N]) -> Result<(), E>,
    ) -> Result<(), E> {
        self.last = None;
        if let Err(e) = load(&mut self.previous, &mut self.totals) {
            self.clear();
            return Err(e);
        }
        self.last = Some((epoch, seq));
        Ok(())
    }

    pub fn clear(&mut self) {
        self.previous.fill(0);
        self.totals.fill(0);
        self.last = None;
    }
    pub fn previous(&self) -> &[u32; N] {
        &self.previous
    }
    /// Preserve all previously measured totals and replace only the raw origin.
    pub fn baseline(&mut self, frame: Slot<'_, Ready, N>) -> Result<(), Reject> {
        let (epoch, seq) = frame.identity();
        if self.last.and_then(|(e, _)| e.0.checked_add(1)) != Some(epoch.0) || seq.0 != 0 {
            return Err(Reject::EpochGap);
        }
        self.previous.copy_from_slice(frame.view());
        self.last = Some((epoch, seq));
        Ok(())
    }
    pub fn validate(&self, frame: &Slot<'_, Ready, N>) -> Result<Event, Reject> {
        let Ready { epoch, seq } = frame.state;
        let event = match self.last {
            None => Event::First,
            Some((e, _)) if epoch < e => return Err(Reject::Stale),
            Some((e, _)) if epoch.0 - e.0 > 1 => return Err(Reject::EpochGap),
            Some((e, _)) if epoch > e => Event::Reset,
            Some((_, q)) if seq < q => return Err(Reject::Stale),
            Some((_, q)) if seq == q => return Err(Reject::Duplicate),
            Some((_, q)) if seq.0 - q.0 > 1 => Event::Gap {
                missing: seq.0 - q.0 - 1,
            },
            Some(_) => Event::Next,
        };
        let fresh = matches!(event, Event::First | Event::Reset);
        // Validate all channels before mutating any of them.
        channels::validate(fresh, &self.previous, frame.bins, &self.totals)?;
        Ok(event)
    }
    fn merge(&mut self, frame: &Slot<'_, Ready, N>) -> Result<Event, Reject> {
        let event = self.validate(frame)?;
        let (epoch, seq) = frame.identity();
        let fresh = matches!(event, Event::First | Event::Reset);
        channels::merge(fresh, &mut self.previous, frame.bins, &mut self.totals);
        self.last = Some((epoch, seq));
        Ok(event)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    fn step(a: &mut Acc<2>, e: u64, q: u64, data: [u32; 2]) -> Result<Event, Reject> {
        let mut buf = [0; 2];
        a.consume(
            Slot::new(&mut buf)
                .begin()
                .complete(&data, Epoch(e), FrameSeq(q)),
        )
        .1
    }
    #[test]
    fn cumulative_replay_gap_reset() {
        let mut a = Acc::new();
        assert_eq!(step(&mut a, 1, 0, [5, 2]), Ok(Event::First));
        assert_eq!(step(&mut a, 1, 0, [5, 2]), Err(Reject::Duplicate));
        assert_eq!(step(&mut a, 1, 3, [8, 6]), Ok(Event::Gap { missing: 2 }));
        assert_eq!(a.view(), &[8, 6]);
        assert_eq!(step(&mut a, 2, 0, [2, 1]), Ok(Event::Reset));
        assert_eq!(step(&mut a, 1, 4, [9, 8]), Err(Reject::Stale));
        assert_eq!(step(&mut a, 4, 0, [9, 8]), Err(Reject::EpochGap));
        assert_eq!(a.view(), &[10, 7]);
    }
    #[test]
    fn rejected_frame_is_atomic() {
        let mut a = Acc::new();
        assert_eq!(step(&mut a, 0, 0, [4, 3]), Ok(Event::First));
        assert_eq!(step(&mut a, 0, 1, [6, 2]), Err(Reject::Regression));
        assert_eq!(a.view(), &[4, 3]);
        assert_eq!(step(&mut a, 0, 1, [6, 4]), Ok(Event::Next));
        a.totals[1] = u64::MAX;
        assert_eq!(step(&mut a, 0, 2, [8, 5]), Err(Reject::Overflow));
        assert_eq!(a.view(), &[6, u64::MAX]);
    }
    #[test]
    fn full_width() {
        let mut a = Acc::<8192>::new();
        let mut buf = [0; 8192];
        let f = Slot::new(&mut buf)
            .begin()
            .complete(&[1; 8192], Epoch(0), FrameSeq(0));
        let (empty, out) = a.consume(f);
        assert_eq!(out, Ok(Event::First));
        assert_eq!(
            a.consume(empty.begin().complete(&[2; 8192], Epoch(0), FrameSeq(1)))
                .1,
            Ok(Event::Next)
        );
        assert_eq!(a.view(), &[2; 8192]);
    }

    #[test]
    fn distinguish_stale_from_duplicate() {
        let mut a = Acc::new();
        step(&mut a, 1, 5, [10, 10]).unwrap();
        assert_eq!(step(&mut a, 1, 4, [10, 10]), Err(Reject::Stale));
        assert_eq!(step(&mut a, 1, 5, [10, 10]), Err(Reject::Duplicate));
        assert_eq!(step(&mut a, 1, 6, [11, 10]), Ok(Event::Next));
        assert_eq!(a.view(), &[11, 10]);
    }
}
