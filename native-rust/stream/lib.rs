#![no_std]
#![forbid(unsafe_code)]
use wf_native_design::{Key, Recorder, Stamp, journal::Storage};
use wf_native_io::usb;
const START: u8 = 0xfe;
const ESC: u8 = 0xfd;
const END: u8 = 0xa5;
const fn reserved(x: u8) -> bool {
    matches!(x, START | ESC | END)
}
fn crc(mut c: u16, b: u8) -> u16 {
    c ^= b as u16;
    for _ in 0..8 {
        c = if c & 1 == 1 {
            (c >> 1) ^ 0xa001
        } else {
            c >> 1
        }
    }
    c
}
#[derive(Debug, PartialEq, Eq, Clone, Copy)]
pub enum Fault {
    Interrupted,
    Escape,
    Overflow,
    Checksum,
    Geometry,
    Gap,
}
pub fn encode<'a>(cmd: u8, data: &[u8], out: &'a mut [u8]) -> Result<&'a [u8], Fault> {
    let mut n = 0;
    let mut push = |b| {
        *out.get_mut(n).ok_or(Fault::Overflow)? = b;
        n += 1;
        Ok::<(), Fault>(())
    };
    push(255)?;
    push(START)?;
    let bytes = core::iter::once(cmd).chain(data.iter().copied());
    let sum = bytes.clone().fold(0xffff, crc);
    for x in bytes.chain(sum.to_le_bytes()) {
        if reserved(x) {
            push(ESC)?;
            push(!x)?
        } else {
            push(x)?
        }
    }
    push(END)?;
    Ok(&out[..n])
}
#[derive(Clone, Copy, PartialEq)]
enum State {
    Idle,
    Packet,
    Escape,
}
pub struct Stream<const N: usize> {
    buf: [u8; 4096],
    len: usize,
    crc: u16,
    state: State,
    bins: [u32; N],
    next: usize,
}
pub enum Event<'a, const N: usize> {
    Dropped(Fault),
    Other(u8, &'a [u8]),
    Sweep(&'a [u32; N]),
}
impl<const N: usize> Default for Stream<N> {
    fn default() -> Self {
        Self::new()
    }
}
impl<const N: usize> Stream<N> {
    pub const fn new() -> Self {
        Self {
            buf: [0; 4096],
            len: 0,
            crc: 0,
            state: State::Idle,
            bins: [0; N],
            next: 0,
        }
    }
    /// Also call on a change of measurement epoch or queue loss.
    pub fn interrupt(&mut self) {
        self.next = 0;
        self.len = 0;
        self.state = State::Idle
    }
    /// A frame with no command byte yet could also be a text reply.
    /// Histogram fragments do not prevent issuing read-only requests.
    pub fn text_in_progress(&self) -> bool {
        self.state != State::Idle && (self.len == 0 || self.buf[0] == 3)
    }
    pub fn packet(
        &mut self,
        p: Result<usb::Packet<'_>, usb::Fault>,
        mut emit: impl FnMut(Event<'_, N>),
    ) -> Result<(), usb::Fault> {
        let packet = p.inspect_err(|_| self.interrupt())?;
        for &x in packet.bytes {
            if let Some(e) = self.byte(x) {
                emit(e)
            }
        }
        Ok(())
    }
    fn fail(&mut self, f: Fault) -> Option<Event<'_, N>> {
        self.interrupt();
        Some(Event::Dropped(f))
    }
    pub fn byte(&mut self, b: u8) -> Option<Event<'_, N>> {
        self.observed_byte(b, |_| {})
    }
    pub fn observed_byte(&mut self, b: u8, valid: impl FnOnce(u8)) -> Option<Event<'_, N>> {
        self.traced_byte(b, |cmd, _, _| valid(cmd))
    }
    /// Report each CRC-valid frame once. The final flag is true only for a
    /// completed contiguous sweep, before submitting it to the write queue.
    pub fn traced_byte(&mut self, b: u8, valid: impl FnOnce(u8, &[u8], bool)) -> Option<Event<'_, N>> {
        if b == START {
            let lost = self.state != State::Idle;
            if lost {
                self.next = 0
            }
            self.state = State::Packet;
            self.len = 0;
            self.crc = 0xffff;
            return lost.then_some(Event::Dropped(Fault::Interrupted));
        }
        if self.state == State::Idle {
            return None;
        }
        let x = if self.state == State::Escape {
            if !reserved(!b) {
                return self.fail(Fault::Escape);
            }
            self.state = State::Packet;
            !b
        } else if b == ESC {
            self.state = State::Escape;
            return None;
        } else if b == END {
            self.state = State::Idle;
            if self.len < 3 || self.crc != 0 {
                return self.fail(Fault::Checksum);
            }
            return self.finish(valid);
        } else {
            b
        };
        if self.len == self.buf.len() {
            return self.fail(Fault::Overflow);
        }
        self.buf[self.len] = x;
        self.len += 1;
        self.crc = crc(self.crc, x);
        None
    }
    fn finish(&mut self, valid: impl FnOnce(u8, &[u8], bool)) -> Option<Event<'_, N>> {
        if self.buf[0] != 1 {
            valid(self.buf[0], &self.buf[1..self.len - 2], false);
            return Some(Event::Other(self.buf[0], &self.buf[1..self.len - 2]));
        }
        let data = &self.buf[1..self.len - 2];
        if N == 0 || N > 8192 || data.len() < 6 || !(data.len() - 2).is_multiple_of(4) {
            valid(1, data, false);
            return self.fail(Fault::Geometry);
        }
        let off = u16::from_le_bytes([data[0], data[1]]) as usize;
        let end = off + (data.len() - 2) / 4;
        if end > N {
            valid(1, data, false);
            return self.fail(Fault::Geometry);
        }
        let restarted = off == 0 && self.next != 0;
        if off != 0 && off != self.next {
            valid(1, data, false);
            return self.fail(Fault::Gap);
        }
        for (bin, v) in self.bins[off..end]
            .iter_mut()
            .zip(data[2..].as_chunks::<4>().0)
        {
            *bin = u32::from_le_bytes(*v);
        }
        self.next = end;
        valid(1, data, end == N && !restarted);
        if restarted && end == N {
            return self.fail(Fault::Interrupted);
        }
        if end == N {
            self.next = 0;
            return Some(Event::Sweep(&self.bins));
        }
        restarted.then_some(Event::Dropped(Fault::Interrupted))
    }
}
/// A validated external clock and epoch decision are required. Never infer reset from a decrease.
pub fn persist<S: Storage, const N: usize>(
    r: &mut Recorder<'_, S, N>,
    stamp: Stamp,
    bins: &[u32; N],
) -> Result<Key, wf_native_design::Error> {
    r.commit(stamp, bins)
}
pub mod acquisition;
#[path = "../core/native-04/instrument.rs"]
pub mod instrument;
#[cfg(test)]
#[path = "../core/native-04/tests.rs"]
mod tests;
#[cfg(test)]
mod observation {
    use super::*;
    #[test]
    fn each_checked_fragment_once() {
        let mut stream = Stream::<2>::new();
        let mut scratch = [0; 64];
        let mut seen = [0; 4];
        let mut i = 0;
        let mut ready = false;
        for (cmd, body) in [
            (4, &[0u8; 10][..]),
            (1, &[0, 0, 2, 0, 0, 0]),
            (1, &[1, 0, 3, 0, 0, 0]),
            (3, b"ok"),
        ] {
            for &b in encode(cmd, body, &mut scratch).unwrap() {
                if let Some(Event::Sweep(bins)) = stream.observed_byte(b, |c| {
                    seen[i] = c;
                    i += 1;
                }) {
                    assert_eq!(*bins, [2, 3]);
                    ready = true;
                }
            }
        }
        assert_eq!(seen, [4, 1, 1, 3]);
        assert!(ready);
        for b in [START, 3, 0, 0, END] {
            stream.observed_byte(b, |_| panic!("invalid CRC"));
        }
    }
}
