//! WFR2, little endian. The caller supplies a dedicated erased byte range.
//! No erase or format operation is part of this interface.
use crate::{DeviceUs, Epoch, Error, Evidence, FrameSeq, Key, RowId, Stamp, StreamId};
#[derive(Clone, Copy, Debug)]
pub struct Io;
pub trait Storage {
    /// Dedicated NOR or its exact replica. Interrupted programs can leave
    /// a subset of requested 1->0 changes. Completed writes stay stable.
    fn nor_torn_bits(&self) -> bool {
        false
    }
    fn capacity(&self) -> usize;
    fn read(&mut self, at: usize, out: &mut [u8]) -> Result<(), Io>;
    fn program(&mut self, at: usize, data: &[u8]) -> Result<(), Io>;
    fn sync(&mut self) -> Result<(), Io>;
}
impl From<Io> for Error {
    fn from(_: Io) -> Self {
        Self::Io
    }
}

const H: usize = 56;
const SEAL: [u8; 4] = *b"DONE";
pub const PAGE: usize = 256;
const fn span(bytes: usize) -> usize {
    (68 + bytes).div_ceil(PAGE) * PAGE
}
/// Upper bound for a single input frame.
pub const fn stride(channels: usize) -> usize {
    span(4 * channels)
}

pub(crate) enum State {
    Empty,
    Torn,
    Valid(Stamp, RowId, u32),
}
pub(crate) fn erased(s: &mut impl Storage, mut at: usize, mut n: usize) -> Result<bool, Error> {
    let mut b = [0; 256];
    while n > 0 {
        let len = n.min(b.len());
        s.read(at, &mut b[..len])?;
        if b[..len].iter().any(|&x| x != 255) {
            return Ok(false);
        }
        at += len;
        n -= len;
    }
    Ok(true)
}
pub fn crc(mut c: u32, b: &[u8]) -> u32 {
    for x in b {
        c ^= *x as u32;
        for _ in 0..8 {
            c = if c & 1 == 1 {
                (c >> 1) ^ 0xedb88320
            } else {
                c >> 1
            };
        }
    }
    c
}
fn checked(s: &mut impl Storage, at: usize, data: &[u8]) -> Result<(), Error> {
    let mut b = [0; 256];
    s.program(at, data)?;
    s.read(at, &mut b[..data.len()])?;
    if b[..data.len()] != *data {
        return Err(Error::Corrupt);
    }
    Ok(())
}
fn header(n: usize, key: Key, e: Evidence, previous: u32) -> Result<[u8; H], Error> {
    let mut h = [0; H];
    h[..4].copy_from_slice(b"WFR2");
    h[4..8].copy_from_slice(&(n as u32).to_le_bytes());
    for (dst, v) in h[8..48].chunks_exact_mut(8).zip([
        key.stream.0,
        key.row.0,
        key.epoch.0,
        key.seq.0,
        key.time.0,
    ]) {
        dst.copy_from_slice(&v.to_le_bytes());
    }
    h[48..52].copy_from_slice(&previous.to_le_bytes());
    h[52] = match e {
        Evidence::Start => 1,
        Evidence::Continuous => 2,
        Evidence::ConfirmedReset => 3,
        Evidence::Baseline => 4,
        Evidence::UserReset => 5,
        _ => return Err(Error::Ambiguous),
    };
    Ok(h)
}
pub(crate) fn layout<const N: usize>(
    bins: &[u32; N],
    base: &[u32; N],
    e: Evidence,
) -> (usize, u16) {
    if e == Evidence::Continuous {
        let changed = bins.iter().zip(base).filter(|(x, y)| x != y).count();
        if 6 * changed < 4 * N {
            return (span(6 * changed), changed as u16);
        }
    }
    (stride(N), u16::MAX)
}
pub(crate) fn write<const N: usize>(
    s: &mut impl Storage,
    at: usize,
    key: Key,
    e: Evidence,
    prev: u32,
    bins: &[u32; N],
    base: &[u32; N],
    count: u16,
) -> Result<u32, Error> {
    let mut h = header(N, key, e, prev)?;
    h[54..].copy_from_slice(&count.to_le_bytes());
    // Byte 53 is the prepared flag. Until it is programmed, CRC bytes
    // may still be erased, even when their bit pattern matches a valid CRC.
    if s.nor_torn_bits() {
        // Establish format, geometry and stream before any other header data.
        checked(s, at, &h[..16])?;
        checked(s, at + 16, &h[16..53])?;
    } else {
        checked(s, at, &h[..53])?;
    }
    checked(s, at + 54, &h[54..])?;
    let mut c = crc(!0, &h);
    checked(s, at + H, &(!c).to_le_bytes())?;
    checked(s, at + 53, &[0])?;
    let mut offset = at + 64;
    let mut buf = [0; 240];
    let mut used = 0;
    for (idx, &v) in bins.iter().enumerate() {
        if count != u16::MAX {
            if base[idx] == v {
                continue;
            }
            buf[used..used + 2].copy_from_slice(&(idx as u16).to_le_bytes());
            used += 2;
        }
        buf[used..used + 4].copy_from_slice(&v.to_le_bytes());
        used += 4;
        if used == buf.len() {
            c = crc(c, &buf);
            checked(s, offset, &buf)?;
            offset += used;
            used = 0;
        }
    }
    if used != 0 {
        c = crc(c, &buf[..used]);
        checked(s, offset, &buf[..used])?;
        offset += used;
    }
    checked(s, offset, &(!c).to_le_bytes())?;
    s.sync()?;
    checked(s, at + 60, &SEAL)?;
    s.sync()?;
    Ok(!c)
}
pub(crate) fn load<const N: usize>(
    s: &mut impl Storage,
    at: usize,
    id: StreamId,
    prev: u32,
    bins: &mut [u32; N],
    base: &[u32; N],
) -> Result<(State, usize), Error> {
    let mut raw = [0; 64];
    s.read(at, &mut raw)?;
    if raw == [255; 64] {
        return Ok((State::Empty, 0));
    }
    let h = &raw[..H];
    let seal = &raw[60..];
    let mut expected = [0; 16];
    expected[..4].copy_from_slice(b"WFR2");
    expected[4..8].copy_from_slice(&(N as u32).to_le_bytes());
    expected[8..].copy_from_slice(&id.0.to_le_bytes());
    let mut c = crc(!0, h);
    let nor = s.nor_torn_bits();
    if nor && seal == [255; 4] && h[53] != 0 {
        let possible = if h[53] == 255 {
            h[..16] == expected
                || (raw[16..].iter().all(|&b| b == 255)
                    && h[..16].iter().zip(expected).all(|(&x, y)| x & y == y))
        } else {
            // Only the prepared flag may be incomplete after header CRC.
            let mut prepared = raw;
            prepared[53] = 0;
            h[..16] == expected
                && h[48..52] == prev.to_le_bytes()
                && raw[56..60] == (!crc(!0, &prepared[..H])).to_le_bytes()
        };
        if possible && erased(s, at + 64, PAGE - 64)? {
            return Ok((State::Torn, PAGE));
        }
        return Err(Error::Corrupt);
    }
    if h[53] == 255 {
        if seal == [255; 4]
            && (1..=16).any(|k| {
                raw[..k] == expected[..k] && (k == 16 || raw[k..].iter().all(|&b| b == 255))
            })
            && erased(s, at + 64, PAGE - 64)?
        {
            return Ok((State::Torn, PAGE));
        }
        return Err(Error::Corrupt);
    }
    if raw[56..60] != (!c).to_le_bytes() {
        return Err(Error::Corrupt);
    }
    if h[..16] != expected || h[53] != 0 {
        return Err(Error::Format);
    }
    if h[48..52] != prev.to_le_bytes() {
        return Err(Error::Corrupt);
    }
    let get = |i: usize| u64::from_le_bytes(h[i..i + 8].try_into().unwrap());
    let evidence = match h[52] {
        1 => Evidence::Start,
        2 => Evidence::Continuous,
        3 => Evidence::ConfirmedReset,
        4 => Evidence::Baseline,
        5 => Evidence::UserReset,
        _ => return Err(Error::Format),
    };
    let count = u16::from_le_bytes([h[54], h[55]]);
    let sparse = count != u16::MAX;
    let bytes = if sparse {
        if evidence != Evidence::Continuous || count as usize * 6 >= N * 4 {
            return Err(Error::Corrupt);
        }
        count as usize * 6
    } else {
        N * 4
    };
    let size = span(bytes);
    if size > s.capacity() - at {
        return Err(Error::Corrupt);
    }
    let partial = nor && seal != SEAL && seal != [255; 4];
    if partial {
        if !seal.iter().zip(SEAL).all(|(&x, y)| x & y == y) {
            return Err(Error::Corrupt);
        }
        // Programming the seal requires a complete, checked payload.
    } else if seal != SEAL {
        let count = seal.iter().take_while(|&&b| b != 255).count();
        if count >= 4 || seal[..count] != SEAL[..count] || seal[count..].iter().any(|&b| b != 255) {
            return Err(Error::Corrupt);
        }
        return Ok((State::Torn, size));
    }
    if sparse {
        bins.copy_from_slice(base)
    }
    let mut offset = at + 64;
    let mut left = bytes;
    let mut next = 0;
    while left > 0 {
        let mut b = [0; 240];
        let data = &mut b[..left.min(240)];
        s.read(offset, data)?;
        c = crc(c, data);
        for item in data.chunks_exact(if sparse { 6 } else { 4 }) {
            let idx = if sparse {
                u16::from_le_bytes([item[0], item[1]]) as usize
            } else {
                next
            };
            if idx < next || idx >= N {
                return Err(Error::Corrupt);
            }
            bins[idx] = u32::from_le_bytes(item[item.len() - 4..].try_into().unwrap());
            next = idx + 1;
        }
        offset += data.len();
        left -= data.len();
    }
    let mut tail = [0; 4];
    s.read(offset, &mut tail)?;
    if tail != (!c).to_le_bytes() {
        return Err(Error::Corrupt);
    }
    if partial {
        return Ok((State::Torn, size));
    }
    Ok((
        State::Valid(
            Stamp {
                epoch: Epoch(get(24)),
                seq: FrameSeq(get(32)),
                time: DeviceUs(get(40)),
                evidence,
            },
            RowId(get(16)),
            !c,
        ),
        size,
    ))
}
#[test]
fn crc_check_value() {
    assert_eq!(!crc(!0, b"123456789"), 0xcbf43926);
}
