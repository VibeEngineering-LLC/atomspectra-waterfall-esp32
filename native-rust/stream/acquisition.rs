use crate::{Event, Stream, usb};
use wf_native_design::{
    DeviceUs, Epoch, Error, Evidence, FrameSeq, Key, Stamp, StreamId,
    pipeline::{Frame, Receiver},
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Status {
    pub seconds: u32,
    pub load: u16,
    pub cps: u32,
    pub lost: Option<u32>,
    pub width: Option<u32>,
}
impl Status {
    pub fn parse(b: &[u8]) -> Option<Self> {
        let word = |i: usize| -> Option<u32> {
            Some(u32::from_le_bytes(b.get(i..i + 4)?.try_into().ok()?))
        };
        Some(Self {
            seconds: word(0)?,
            load: u16::from_le_bytes(b.get(4..6)?.try_into().ok()?),
            cps: word(6)?,
            lost: word(10),
            width: word(14),
        })
    }
}
/// Created only by approve_baseline after checking both ends of the transition.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BaselinePermit(u64);

/// The caller must identify the analyser, drain old transport data and supply
/// independent evidence for Continue or Reset. A clock decrease is not proof.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Bind {
    Start,
    Continue,
    /// Single-use offer for the currently identified and drained transport.
    /// Each offer must use a higher connection generation within this boot.
    Baseline(BaselinePermit),
    Reset { issued_us: u64 },
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Notice {
    Detached,
    Malformed,
    MissingStatus,
    NoAdvance,
    ClockRegression,
    StaleReset,
    Busy,
    Exhausted,
    /// Retained privately until the outstanding receipt succeeds.
    Buffered(Stamp),
    /// Replaced a waiting frame. The sequence gap remains observable.
    Coalesced(Stamp),
    Queued(Stamp),
    Committed(Key, Status),
    Failed(Error),
    Mismatch,
    NeedsReopen,
}
struct Buffer<'b, const N: usize> {
    // After rejecting all decreases the latest complete observation is also
    // the per-channel maximum, even when device seconds did not advance.
    bins: &'b mut [u32; N],
    waiting: Option<(Stamp, Status)>,
    valid: bool,
    discarded: u64,
}
impl<const N: usize> Buffer<'_, N> {
    fn observe(&mut self, bins: &[u32; N]) {
        self.bins.copy_from_slice(bins);
        self.valid = true;
    }
    fn discard(&mut self) {
        if self.waiting.take().is_some() {
            self.discarded = self.discarded.saturating_add(1);
        }
    }
}
struct Gate<'b, const N: usize> {
    buffer: Option<Buffer<'b, N>>,
    stream: StreamId,
    last: Option<Key>,
    mode: Option<Bind>,
    staged: Option<Status>,
    pending: Option<(Stamp, Status)>,
    free: Option<&'b mut [u32; N]>,
    next: Option<u64>,
    slot_id: usize,
    latest: Option<u64>,
    reset_pending: Option<u64>,
    user_reset: bool,
    offer: Option<core::num::NonZeroU64>,
    last_offer: u64,
    reboot_attempted: bool,
    halted: bool,
}
pub struct Acquisition<'q, 'b, const N: usize, D = Stream<N>> {
    decoder: D,
    predates_reply: bool,
    gate: Gate<'b, N>,
    queue: Receiver<'q, 'b, N>,
}
impl<'q, 'b, const N: usize> Acquisition<'q, 'b, N> {
    pub fn new(
        stream: StreamId,
        last: Option<Key>,
        slot: &'b mut [u32; N],
        queue: Receiver<'q, 'b, N>,
    ) -> Result<Self, Notice> {
        Self::with_decoder(stream, last, slot, queue, Stream::new())
    }
}
impl<'q, 'b, const N: usize, D: core::borrow::BorrowMut<Stream<N>>> Acquisition<'q, 'b, N, D> {
    pub fn with_decoder(
        stream: StreamId,
        last: Option<Key>,
        slot: &'b mut [u32; N],
        queue: Receiver<'q, 'b, N>,
        mut decoder: D,
    ) -> Result<Self, Notice> {
        decoder.borrow_mut().interrupt();
        if !queue.queues_empty()
            || N == 0
            || N > 8192
            || stream.0 == 0
            || last.is_some_and(|k| k.stream != stream)
        {
            return Err(Notice::Mismatch);
        }
        Ok(Self {
            decoder,
            predates_reply: false,
            gate: Gate {
                buffer: None,
                stream,
                last,
                mode: None,
                staged: None,
                pending: None,
                slot_id: slot.as_ptr() as usize,
                latest: last.map(|k| k.time.0),
                reset_pending: None,
                user_reset: false,
                offer: None,
                last_offer: 0,
                reboot_attempted: false,
                free: Some(slot),
                next: Some(0),
                halted: false,
            },
            queue,
        })
    }
    pub fn last(&self) -> Option<Key> {
        self.gate.last
    }
    pub fn text_in_progress(&self) -> bool {
        self.decoder.borrow().text_in_progress()
    }
    /// Opt in before binding. The second slot is never loaned to the writer.
    /// Call drain on writer notifications even in the absence of USB traffic.
    pub fn enable_buffer(&mut self, bins: &'b mut [u32; N]) -> Result<(), Notice> {
        let g = &mut self.gate;
        if g.halted {
            return Err(Notice::NeedsReopen);
        }
        if g.mode.is_some() || g.pending.is_some() || g.buffer.is_some() {
            return Err(Notice::Busy);
        }
        g.buffer = Some(Buffer {
            bins,
            waiting: None,
            valid: false,
            discarded: 0,
        });
        Ok(())
    }
    /// Waiting frames invalidated by detach, rebind or failure since enable_buffer.
    /// Replacements are reported separately by Coalesced. Saturates at u64::MAX.
    pub fn discarded_waiting(&self) -> u64 {
        self.gate.buffer.as_ref().map_or(0, |b| b.discarded)
    }
    pub fn detach(&mut self) {
        if self.gate.user_reset {
            // Never transfer an unconfirmed POST to another attachment.
            self.gate.user_reset = false;
            self.gate.reset_pending = None;
        }
        if let Some(b) = self.gate.buffer.as_mut() {
            b.discard();
        }
        self.decoder.borrow_mut().interrupt();
        self.gate.mode = None;
        self.gate.staged = None;
        self.gate.offer = None;
    }
    /// Called before issuing a command that may reboot the analyser.
    /// Revoke the offer and drop private data, but keep the loaned slot.
    /// Only an approved fresh origin can admit further measurements.
    pub fn interrupt_reboot(&mut self) {
        self.detach();
        self.gate.reboot_attempted = true;
    }
    /// No old sweep may still be owned by the writer. Require a prior
    /// clock and nonempty histogram against which to observe the clear.
    pub fn reset_reference(&self) -> Option<Key> {
        let g = &self.gate;
        let k = g.last?;
        let b = g.buffer.as_ref()?;
        (g.mode == Some(Bind::Continue) && !g.halted && g.pending.is_none()
            && b.waiting.is_none() && b.valid && k.time.0 > 1_000_000
            && k.epoch.0 < u64::MAX && k.row.0 < u64::MAX
            && b.bins.iter().any(|&n| n != 0)).then_some(k)
    }
    /// The sole USB owner calls this just before OUT, after a drained IN.
    /// Never feed bytes on failed/cancelled OUT. The previous raw bins
    /// remain in the private buffer until a new sweep proves regression.
    pub fn arm_user_reset(&mut self, previous: Key, issued_us: u64) -> Result<(), Notice> {
        if self.reset_reference() != Some(previous) {
            return Err(Notice::Mismatch);
        }
        self.bind(Bind::Reset { issued_us })?;
        self.gate.user_reset = true;
        Ok(())
    }
    /// Only after independent device selection and draining the new link.
    /// Hand the returned key and session to the explicit approval path.
    /// An offer by itself accepts no input. Detach revokes it.
    pub fn offer_baseline(&mut self, session: u64) -> Result<Key, Notice> {
        let g = &mut self.gate;
        if g.halted {
            return Err(Notice::NeedsReopen);
        }
        if g.mode.is_some() || g.pending.is_some() || g.offer.is_some() {
            return Err(Notice::Busy);
        }
        if g.reset_pending.is_some() || g.buffer.is_none() || session <= g.last_offer {
            return Err(Notice::Mismatch);
        }
        let last = g.last.ok_or(Notice::Mismatch)?;
        last.epoch.0.checked_add(1).ok_or(Notice::Exhausted)?;
        last.row.0.checked_add(1).ok_or(Notice::Exhausted)?;
        g.last_offer = session;
        g.offer = core::num::NonZeroU64::new(session);
        Ok(last)
    }
    /// The caller must bind its approval channel to this boot. Session
    /// numbers alone can recur after reboot. Do not use a wall clock token.
    pub fn approve_baseline(
        &mut self,
        previous: Key,
        next_epoch: Epoch,
        session: u64,
    ) -> Result<(), Notice> {
        // A delayed or duplicate request must not detach a live session.
        if self.gate.offer.map(|v| v.get()) != Some(session)
            || self.gate.last != Some(previous)
            || previous.epoch.0.checked_add(1) != Some(next_epoch.0)
        {
            return Err(Notice::Mismatch);
        }
        self.bind(Bind::Baseline(BaselinePermit(session)))
    }
    pub fn bind(&mut self, mode: Bind) -> Result<(), Notice> {
        self.detach();
        let g = &mut self.gate;
        if g.halted || (g.reboot_attempted && !matches!(mode, Bind::Baseline(_))) {
            return Err(Notice::NeedsReopen);
        }
        if g.pending.is_some() {
            return Err(Notice::Busy);
        }
        if let Some(issued_us) = g.reset_pending
            && mode != (Bind::Reset { issued_us })
        {
            return Err(Notice::Mismatch);
        }
        let seq = match (g.last, mode) {
            (None, Bind::Start) => 0,
            (Some(k), Bind::Continue) => k.seq.0.checked_add(1).ok_or(Notice::Exhausted)?,
            (Some(_), Bind::Baseline(_)) => {
                g.buffer.as_mut().ok_or(Notice::Mismatch)?.valid = false;
                g.latest = None;
                g.next = Some(0);
                0
            }
            (Some(k), Bind::Reset { issued_us }) => {
                k.epoch.0.checked_add(1).ok_or(Notice::Exhausted)?;
                if g.reset_pending.is_none() {
                    if let Some(buffer) = g.buffer.as_mut() {
                        buffer.valid = false;
                    }
                    g.latest = None;
                    g.next = Some(0);
                    g.reset_pending = Some(issued_us);
                }
                0
            }
            _ => return Err(Notice::Mismatch),
        };
        g.next = Some(g.next.ok_or(Notice::Exhausted)?.max(seq));
        g.reboot_attempted = false;
        g.mode = Some(mode);
        Ok(())
    }
    /// In buffered mode use drain instead so a returned slot can immediately
    /// carry the last complete frame and the writer receives a new wakeup.
    pub fn collect(&mut self) -> Option<Notice> {
        let receipt = self.queue.try_collect()?;
        let g = &mut self.gate;
        if receipt.frame.bins.as_ptr() as usize != g.slot_id || g.free.is_some() {
            g.halted = true;
            self.detach();
            return Some(Notice::Mismatch);
        }
        g.free = Some(receipt.frame.bins);
        let pending = g.pending.take();
        let outcome = match (pending, receipt.result) {
            (Some((stamp, status)), Ok(k))
                if stamp == receipt.frame.stamp
                    && k.stream == g.stream
                    && k.time == stamp.time
                    && k.seq == stamp.seq
                    && k.epoch == stamp.epoch
                    && Some(k.row.0) == g.last.map_or(0, |x| x.row.0).checked_add(1) =>
            {
                g.last = Some(k);
                g.user_reset = false;
                g.reset_pending = None;
                if g.mode.is_some() {
                    g.mode = Some(Bind::Continue)
                }
                return Some(Notice::Committed(k, status));
            }
            (_, Err(e)) => Notice::Failed(e),
            _ => Notice::Mismatch,
        };
        g.halted = true;
        self.detach();
        Some(outcome)
    }
    pub fn drain(&mut self, mut notice: impl FnMut(Notice)) {
        if let Some(n) = self.collect() {
            notice(n);
        }
        let g = &mut self.gate;
        if g.halted || g.pending.is_some() || g.mode != Some(Bind::Continue) {
            return;
        }
        let Some(buffer) = g.buffer.as_mut() else {
            return;
        };
        let Some((stamp, st)) = buffer.waiting else {
            return;
        };
        let Some(slot) = g.free.take() else {
            return;
        };
        slot.copy_from_slice(buffer.bins);
        match self.queue.try_submit(Frame { stamp, bins: slot }) {
            Ok(()) => {
                buffer.waiting = None;
                g.pending = Some((stamp, st));
                notice(Notice::Queued(stamp));
            }
            Err(frame) => {
                g.free = Some(frame.bins);
                notice(Notice::Busy);
            }
        }
    }
    pub fn packet(
        &mut self,
        p: Result<usb::Packet<'_>, usb::Fault>,
        now_us: u64,
        notice: impl FnMut(Notice),
        other: impl FnMut(u8, &[u8]),
    ) -> Result<(), usb::Fault> {
        self.observed_packet(p, now_us, notice, other, |_| {})
    }
    pub fn observed_packet(
        &mut self,
        p: Result<usb::Packet<'_>, usb::Fault>,
        now_us: u64,
        notice: impl FnMut(Notice),
        other: impl FnMut(u8, &[u8]),
        mut frame: impl FnMut(Option<u8>),
    ) -> Result<(), usb::Fault> {
        self.traced_packet(p, now_us, notice, other, |v| frame(v.map(|(cmd, _, _)| cmd)))
    }
    pub fn traced_packet(
        &mut self,
        p: Result<usb::Packet<'_>, usb::Fault>,
        now_us: u64,
        notice: impl FnMut(Notice),
        mut other: impl FnMut(u8, &[u8]),
        frame: impl FnMut(Option<(u8, &[u8], bool)>),
    ) -> Result<(), usb::Fault> {
        self.scoped_packet(p, now_us, notice, |cmd, b, _| other(cmd, b), frame)
    }
    /// Only a subsequent START can belong to the newly completed OUT.
    /// Never reset the decoder or a partially assembled histogram here.
    pub fn reply_boundary(&mut self) {
        self.predates_reply = true;
    }
    pub fn scoped_packet(
        &mut self,
        p: Result<usb::Packet<'_>, usb::Fault>,
        now_us: u64,
        mut notice: impl FnMut(Notice),
        mut other: impl FnMut(u8, &[u8], bool),
        mut frame: impl FnMut(Option<(u8, &[u8], bool)>),
    ) -> Result<(), usb::Fault> {
        // Transport failure invalidates the waiting sweep before consuming
        // any concurrent receipt. The already submitted frame still owns its slot.
        if p.is_err() && self.gate.buffer.is_some() {
            self.detach();
        }
        self.drain(&mut notice);
        let p = p.inspect_err(|_| self.detach())?;
        for &x in p.bytes {
            if x == crate::START {
                self.predates_reply = false;
            }
            let Some(e) = self
                .decoder
                .borrow_mut()
                .traced_byte(x, |c, b, done| frame(Some((c, b, done))))
            else {
                continue;
            };
            let g = &mut self.gate;
            match e {
                Event::Other(4, data) => {
                    g.staged = None;
                    let Some(st) = Status::parse(data) else {
                        self.decoder.borrow_mut().interrupt();
                        notice(Notice::Malformed);
                        continue;
                    };
                    // A new STAT begins a new interval. An old partial
                    // histogram cannot establish continuity for this status.
                    if self.decoder.borrow_mut().next != 0 {
                        self.decoder.borrow_mut().interrupt();
                        notice(Notice::Malformed);
                    }
                    if let Some(Bind::Reset { issued_us }) = g.mode
                        && (!g.user_reset || g.pending.is_none())
                        && now_us
                            .checked_sub(issued_us)
                            .is_none_or(|elapsed| u64::from(st.seconds) > elapsed / 1_000_000 + 5
                                || (g.user_reset && g.last.is_none_or(|k|
                                    u64::from(st.seconds) * 1_000_000 >= k.time.0)))
                    {
                        self.decoder.borrow_mut().interrupt();
                        notice(Notice::StaleReset);
                        continue;
                    }
                    if g.mode.is_some() {
                        let micros = u64::from(st.seconds) * 1_000_000;
                        if g.latest.is_some_and(|last| micros < last) {
                            self.detach();
                            notice(Notice::ClockRegression);
                            continue;
                        }
                        g.latest = Some(micros);
                        g.staged = Some(st)
                    }
                }
                Event::Other(cmd, b) => other(cmd, b, !self.predates_reply),
                Event::Dropped(fault) => {
                    if matches!(
                        fault,
                        crate::Fault::Interrupted
                            | crate::Fault::Escape
                            | crate::Fault::Overflow
                            | crate::Fault::Checksum
                    ) {
                        frame(None);
                    }
                    g.staged = None;
                    notice(Notice::Malformed)
                }
                Event::Sweep(b) => notice(g.submit(&mut self.queue, b)),
            }
        }
        Ok(())
    }
}
impl<'b, const N: usize> Gate<'b, N> {
    fn submit(&mut self, q: &mut Receiver<'_, 'b, N>, bins: &[u32; N]) -> Notice {
        if self.halted {
            return Notice::NeedsReopen;
        }
        let Some(mode) = self.mode else {
            return Notice::Detached;
        };
        let Some(seq) = self.next else {
            return Notice::Exhausted;
        };
        // Missing status, a zero clock or queue pressure before the raw
        // origin cannot consume its unique sequence zero.
        let origin = (matches!(mode, Bind::Baseline(_)) || self.user_reset) && self.pending.is_none();
        if !origin {
            self.next = seq.checked_add(1);
        }
        let Some(st) = self.staged.take() else {
            return Notice::MissingStatus;
        };
        let time = DeviceUs(u64::from(st.seconds) * 1_000_000);
        if self.user_reset && self.pending.is_none() {
            // Do not replace the pre-OUT reference with a zero-clock or
            // delayed old sweep. Require independent histogram evidence.
            let decreased = self.buffer.as_ref().is_some_and(|b|
                bins.iter().zip(b.bins.iter()).any(|(n, p)| n < p));
            if time.0 == 0 || !decreased {
                self.latest = None;
                return Notice::StaleReset;
            }
        }
        // Even two sweeps stamped in the same second may straddle a reset.
        // A successful copy seeds this comparison, not the caller's initial bytes.
        if let Some(buffer) = self.buffer.as_mut()
            && buffer.valid
            && bins.iter().zip(buffer.bins.iter()).any(|(n, p)| n < p)
        {
            self.halted = true;
            self.mode = None;
            buffer.discard();
            return Notice::Failed(Error::InvalidFrame(wf_native_design::Reject::Regression));
        }
        if let Some((pending, _)) = self.pending {
            let Some(buffer) = self.buffer.as_mut() else {
                return Notice::Busy;
            };
            let prev = buffer.waiting.map_or(pending, |(s, _)| s);
            // A waiting frame is still private: replace it atomically with its
            // own status and sequence. Never replace an in-flight frame.
            if time == prev.time && (buffer.waiting.is_none() || bins == buffer.bins) {
                buffer.observe(bins);
                return Notice::NoAdvance;
            }
            if time.0 < prev.time.0 {
                self.mode = None;
                buffer.discard();
                return Notice::ClockRegression;
            }
            // The pending first/reset frame must commit first. Its successor
            // is continuous in that same epoch, never a second start/reset.
            let stamp = Stamp {
                epoch: pending.epoch,
                seq: FrameSeq(seq),
                time,
                evidence: Evidence::Continuous,
            };
            buffer.observe(bins);
            return if buffer.waiting.replace((stamp, st)).is_some() {
                Notice::Coalesced(stamp)
            } else {
                Notice::Buffered(stamp)
            };
        }
        if self.buffer.as_ref().is_some_and(|b| b.waiting.is_some()) {
            return Notice::Busy;
        }
        let (epoch, evidence) = match (self.last, mode) {
            (None, Bind::Start) => (Epoch(0), Evidence::Start),
            (Some(k), Bind::Continue) => {
                if time.0 < k.time.0 {
                    self.mode = None;
                    return Notice::ClockRegression;
                }
                if time == k.time {
                    if let Some(buffer) = self.buffer.as_mut() {
                        buffer.observe(bins);
                    }
                    return Notice::NoAdvance;
                }
                (k.epoch, Evidence::Continuous)
            }
            (Some(k), Bind::Baseline(_)) => {
                let Some(e) = k.epoch.0.checked_add(1) else {
                    return Notice::Exhausted;
                };
                (Epoch(e), Evidence::Baseline)
            }
            (Some(k), Bind::Reset { .. }) => {
                let Some(e) = k.epoch.0.checked_add(1) else {
                    return Notice::Exhausted;
                };
                (Epoch(e), if self.user_reset { Evidence::UserReset } else { Evidence::ConfirmedReset })
            }
            _ => return Notice::Mismatch,
        };
        if time.0 == 0 {
            if let Some(buffer) = self.buffer.as_mut() {
                buffer.observe(bins);
            }
            return Notice::NoAdvance;
        }
        let stamp = Stamp {
            epoch,
            seq: FrameSeq(seq),
            time,
            evidence,
        };
        let Some(slot) = self.free.take() else {
            return Notice::Busy;
        };
        slot.copy_from_slice(bins);
        match q.try_submit(Frame { bins: slot, stamp }) {
            Ok(()) => {
                if let Some(buffer) = self.buffer.as_mut() {
                    buffer.observe(bins);
                }
                if origin {
                    self.next = Some(1);
                }
                self.pending = Some((stamp, st));
                Notice::Queued(stamp)
            }
            Err(f) => {
                self.free = Some(f.bins);
                Notice::Busy
            }
        }
    }
}

#[cfg(test)]
#[path = "../core/native-04/buffer_tests.rs"]
mod buffer_tests;
