use crate::{
    acquisition::{Acquisition, Bind, Notice},
    encode, usb,
};
use embassy_usb_driver::host::UsbHostController;
/// Only the unparameterised commands. Timed or silent starts require
/// separate acquisition intent and must never be retried as plain Start.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Command {
    Info,
    Start,
    Stop,
    Show,
    Reset,
}
impl Command {
    pub fn wire(self, out: &mut [u8; 19]) -> &[u8] {
        let text = match self {
            Self::Info => b"-inf\0",
            Self::Start => b"-sta\0",
            Self::Stop => b"-sto\0",
            Self::Show => b"-sho\0",
            Self::Reset => b"-rst\0",
        };
        // Prefix, eight potentially escaped bytes (cmd, text, CRC), suffix.
        encode(3, text, out).expect("19-byte bound for fixed command")
    }
}
/// Exclusive owner of a connection. A dropped connection invalidates pending
/// parser state but does not cancel a frame already owned by the journal.
pub struct Instrument<'s, 'a, 'd, 'q, 'b, C: UsbHostController<'d>, const N: usize> {
    port: usb::Port<'a, 'd, C>,
    rx: &'s mut Acquisition<'q, 'b, N>,
}
impl<'s, 'a, 'd, 'q, 'b, C: UsbHostController<'d>, const N: usize>
    Instrument<'s, 'a, 'd, 'q, 'b, C, N>
{
    pub fn new(port: usb::Port<'a, 'd, C>, rx: &'s mut Acquisition<'q, 'b, N>) -> Self {
        rx.detach();
        Self { port, rx }
    }
    pub fn bind(&mut self, b: Bind) -> Result<(), Notice> {
        self.rx.bind(b)
    }
    pub fn collect(&mut self) -> Option<Notice> {
        self.rx.collect()
    }
    /// Successful USB transmission alone is not evidence of a reset.
    pub async fn command(&mut self, cmd: Command) -> Result<(), usb::Fault> {
        if cmd == Command::Reset {
            self.rx.detach()
        }
        self.port
            .send(cmd.wire(&mut [0; 19]))
            .await
            .inspect_err(|_| self.rx.detach())
    }
    /// Forward the original UART bytes to a nonblocking TCP producer. Never
    /// wait for network or storage from the raw, notice or other callback.
    pub async fn receive(
        &mut self,
        now: impl FnOnce() -> u64,
        mut raw: impl FnMut(&[u8]),
        notice: impl FnMut(Notice),
        other: impl FnMut(u8, &[u8]),
    ) -> Result<(), usb::Fault> {
        let mut b = [0; 64];
        let p = self.port.receive(&mut b).await;
        let t = now();
        if let Ok(pkt) = &p
            && !pkt.bytes.is_empty()
        {
            raw(pkt.bytes)
        }
        self.rx.packet(p, t, notice, other)
    }
}
impl<'d, C: UsbHostController<'d>, const N: usize> Drop for Instrument<'_, '_, 'd, '_, '_, C, N> {
    fn drop(&mut self) {
        self.rx.detach()
    }
}
