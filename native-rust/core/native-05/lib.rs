#![no_std]
#![forbid(unsafe_code)]
use embedded_storage::nor_flash::MultiwriteNorFlash;
use wf_native_design::{
    StreamId,
    journal::{Io, crc},
};
use wf_native_io::media::Region;

pub const N: usize = 8192;
pub const TABLE: &[u8; 3072] = include_bytes!("layout/table.bin");
pub const OFFSET: u32 = 0x8000;
pub const BASE: u32 = 0x220000;
pub const LEN: u32 = 0x200000;
const _: () = {
    let i = 4 * 32;
    assert!(TABLE[i] == 0xaa && TABLE[i + 1] == 0x50 && TABLE[i + 2] == 1 && TABLE[i + 3] == 0x40);
    assert!(u32::from_le_bytes([TABLE[i + 4], TABLE[i + 5], TABLE[i + 6], TABLE[i + 7]]) == BASE);
    assert!(u32::from_le_bytes([TABLE[i + 8], TABLE[i + 9], TABLE[i + 10], TABLE[i + 11]]) == LEN);
};
pub const HEADER: u32 = 4096;
/// First sector of the dedicated area binds this journal to a physical
/// analyser and an independently issued journal generation. No auto-format.
pub fn checked_region<F: MultiwriteNorFlash>(
    f: F,
    encrypted: bool,
) -> Result<(Region<F>, StreamId), Io> {
    checked_layout(f,encrypted,b"WFJ1S3\0\0")
}
/// Separate opt-in profile. A single-bank WFJ1 must never be recycled.
pub fn checked_rotation<F:MultiwriteNorFlash>(f:F,encrypted:bool)->Result<(Region<F>,StreamId),Io>{
    if F::ERASE_SIZE!=4096{return Err(Io)}
    checked_layout(f,encrypted,b"WFJ2S3\0\0")
}
fn checked_layout<F:MultiwriteNorFlash>(mut f:F,encrypted:bool,magic:&[u8;8])->Result<(Region<F>,StreamId),Io>{
    if encrypted || f.capacity() != 16 * 1024 * 1024 {
        return Err(Io);
    }
    let mut b = [0; 128];
    for (i, expected) in TABLE.as_chunks::<128>().0.iter().enumerate() {
        f.read(OFFSET + 128 * i as u32, &mut b).map_err(|_| Io)?;
        if b != *expected {
            return Err(Io);
        }
    }
    f.read(BASE, &mut b).map_err(|_| Io)?;
    if &b[..8] != magic
        || b[16..20] != (!crc(!0, &b[..16])).to_le_bytes()
        || b[20..].iter().any(|&x| x != 255)
    {
        return Err(Io);
    }
    let key = u64::from_le_bytes(b[8..16].try_into().map_err(|_| Io)?);
    if key as u32 == u32::MAX || key >> 32 == 0 || key >> 32 == u32::MAX as u64 {
        return Err(Io);
    }
    for i in 1..HEADER / 128 {
        f.read(BASE + 128 * i, &mut b).map_err(|_| Io)?;
        if b != [255; 128] {
            return Err(Io);
        }
    }
    Ok((
        Region::reserved(f, BASE + HEADER, LEN - HEADER)?,
        StreamId(key),
    ))
}
/// Keep only the last candidate suffix. Call finish after text goes quiet.
/// Never accept an eight-digit prefix of a longer serial line.
pub struct Identity {
    bytes: [u8; 400],
    starts: [bool; 400],
    leading: [u8; 5],
    next: usize,
    used: usize,
}
impl Identity {
    pub const fn new() -> Self {
        Self {
            bytes: [0; 400],
            starts: [false; 400],
            leading: [0; 5],
            next: 0,
            used: 0,
        }
    }
    pub fn feed(&mut self, data: &[u8]) {
        for (i, &b) in data.iter().enumerate() {
            self.starts[self.next] = i == 0;
            self.bytes[self.next] = b;
            self.next = (self.next + 1) % 400;
            // Remember the only legal identification prefix through ring
            // wrap. 406 exceeds the longest allowed reply including ACK.
            if let Some(x) = self.leading.get_mut(self.used) {
                *x = b;
            }
            self.used = (self.used + 1).min(406)
        }
    }
    pub fn finish(&self) -> Option<u32> {
        self.checked(None)
    }
    /// One complete identification reply, after a status-only receive.
    /// The caller tracks silence since the last complete text frame.
    pub fn finish_identification(&self, quiet_ms: u64) -> Option<u32> {
        self.checked(Some(quiet_ms))
    }
    /// Length selected by the terminator, not evidence of a valid dump.
    /// Probe uses the same suffix after validation, including at ring wrap.
    pub fn suffix_len(&self) -> usize {
        let last = self.bytes[(self.next + 399) % 400];
        match last {
            b'\n' if self.bytes[(self.next + 398) % 400] == b'\r' => 400,
            b'\n' | b'\r' => 399,
            _ => 398,
        }
    }
    fn checked(&self, identification: Option<u64>) -> Option<u32> {
        let mut b = [0; 400];
        let n = self.suffix_len();
        if self.used < n {
            return None;
        }
        let origin = (self.next + 400 - n) % 400;
        let marked = |pos: usize| self.starts[(origin + pos) % 400];
        for (i, v) in b[..n].iter_mut().enumerate() {
            *v = self.bytes[(origin + i) % 400]
        }
        // An interrupted serial followed by the first 1..7 digits of
        // another dump can mimic a complete serial, even in two probes.
        // CR or LF after just 1..7 digits rules out a new register.
        if n == 398 {
            for pos in 391..398 {
                if marked(pos) {
                    return None;
                }
            }
        }
        // A lone LF is a valid serial terminator, but not the CRLF
        // required by any competing register. A lone CR can be a prefix.
        let final_lf = n == 399 && b[398] == b'\n';
        if let Some(quiet) = identification {
            let prefix = self.leading.get(..self.used - n)?;
            if !matches!(prefix, b"" | b"-ok\n" | b"-ok\r\n")
                || quiet < 200
                || (n == 398 && quiet < 1000)
            {
                return None;
            }
            // A matching prefix stays ambiguous even after full quiet.
            for k in 11..30 {
                let pos = 10 * k;
                if !marked(pos) {
                    continue;
                }
                if b[pos..pos + 100] == b[..100] || (pos + 110 > n && quiet < 1000) {
                    return None;
                }
            }
        }
        let mut c = !0u32;
        for (i, line) in b[..390].as_chunks::<10>().0.iter().enumerate() {
            if line[8..] != [13, 10] || line[..8].iter().any(|x| matches!(x, 10 | 13)) {
                return None;
            }
            // A short ACK followed by the start of another reply could
            // otherwise complete a filler row across a CMD_TEXT cut.
            if i > 10 && line[5..8] == *b"-ok" {
                return None;
            }
            if i < 10 {
                if !line[..8].iter().all(u8::is_ascii_hexdigit) {
                    return None;
                }
                c = crc(c, &line[..8]);
            }
            if i == 10 && hex(&line[..8])? != !c {
                return None;
            }
        }
        // A second CRC window is ambiguous regardless of CMD_TEXT cuts.
        // The verified CRLF grid permits only aligned starts. Include
        // overlaps and a CRC occupying the eight undelimited serial bytes.
        let mut first = 1;
        for k in 1..=29 {
            let start = 10 * k;
            let end = start + 100;
            let Some(expected) = hex(&b[end..end + 8]) else {
                // Skip starts whose ten registers include this non-hex row.
                first = k + 11;
                continue;
            };
            if k < first {
                continue;
            }
            // Reuse the preceding sum on runs of identical register rows.
            if b[start..end] != b[start - 10..end - 10] {
                c = !0;
                for row in b[start..end].chunks_exact(10) {
                    c = crc(c, &row[..8]);
                }
            }
            if expected == !c {
                return None;
            }
        }
        // A marked all-hex suffix of up to ten lines can start a
        // different dump. Neither quiet nor a second vote resolves it.
        // Keep the ordinary finish gate conservative even with lone LF.
        if identification.is_none() || !final_lf {
            for k in first.max(30)..40 {
                if marked(10 * k) {
                    return None;
                }
            }
        }
        let id = hex(&b[390..398])?;
        (id != u32::MAX).then_some(id)
    }
}
fn hex(b: &[u8]) -> Option<u32> {
    if !b.iter().all(u8::is_ascii_hexdigit) {
        return None;
    }
    u32::from_str_radix(core::str::from_utf8(b).ok()?, 16).ok()
}
impl Default for Identity {
    fn default() -> Self {
        Self::new()
    }
}

/// Wait for a USB transfer without cancelling it when a storage receipt arrives.
/// Caller rechecks the actual queue on every wake and before consuming a packet.
pub async fn wait_with_receipts<T>(
    transfer: impl core::future::Future<Output = T>,
    done: &embassy_sync::signal::Signal<
        embassy_sync::blocking_mutex::raw::CriticalSectionRawMutex,
        (),
    >,
    mut collect: impl FnMut(),
) -> T {
    use embassy_futures::select::{Either, select};
    let mut future = core::pin::pin!(transfer);
    loop {
        match select(done.wait(), future.as_mut()).await {
            Either::First(()) => collect(),
            Either::Second(out) => return out,
        }
    }
}

#[cfg(test)]
mod tests;
