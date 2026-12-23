use super::*;
use crate::{MTU, Runner, State, ch, chip::W5500};
use ch::driver::Driver;
use core::{
    convert::Infallible,
    future::Future,
    task::{Context, Waker},
};
use embassy_futures::block_on;
use embedded_hal::spi::{ErrorKind, ErrorType, Operation};
#[derive(Default)]
struct Spi {
    followup: bool,
    malformed: bool,
    cr_stuck: bool,
    no_ack: bool,
    ir: u8,
    released: u8,
    allocated: u8,
    cr_reads: usize,
    send_count: usize,
    size: u16,
    len: u16,
    reads: usize,
    writes: usize,
    unstable: bool,
    fail: bool,
    ptr: Option<u16>,
}
impl ErrorType for Spi {
    type Error = ErrorKind;
}
impl SpiDevice for Spi {
    async fn transaction(&mut self, ops: &mut [Operation<'_, u8>]) -> Result<(), ErrorKind> {
        if self.fail {
            return Err(ErrorKind::Other);
        }
        let [Operation::Write(a), Operation::Write(c), op] = ops else {
            panic!()
        };
        let addr = u16::from_be_bytes([a[0], a[1]]);
        match (c[0], addr, op) {
            (8, 0x26 | 0x20, Operation::TransferInPlace(out)) => {
                self.reads += 1;
                assert!(self.reads <= SIZE_READS * TX_ATTEMPTS, "unbounded polling");
                let size = self.size ^ (self.unstable as u16 & self.reads as u16);
                out.copy_from_slice(&size.to_be_bytes());
            }
            (8, 0x28 | 0x24, Operation::TransferInPlace(out)) => {
                out.copy_from_slice(&0xffffu16.to_be_bytes())
            }
            (24, 0xffff, Operation::TransferInPlace(out)) => {
                out.copy_from_slice(&self.len.to_be_bytes())
            }
            (24, 1, Operation::TransferInPlace(out)) => out.fill(17),
            (12, 0x28 | 0x24, Operation::Write(b)) => {
                self.ptr = Some(u16::from_be_bytes([b[0], b[1]]));
                self.writes += 1;
            }
            (12, 1, Operation::Write(b)) => {
                self.writes += 1;
                if b[0] == 0x40 && self.followup {
                    self.len = if self.malformed { 1 } else { 62 };
                    self.size = 62;
                }
                if b[0] == 0x20 {
                    self.send_count += 1;
                    assert_eq!(self.ir & (SEND_OK | TIMEOUT), 0);
                    if !self.no_ack {
                        self.ir |= SEND_OK;
                    }
                }
            }
            (12, 2, Operation::Write(b)) => {
                self.writes += 1;
                self.ir &= !b[0];
            }
            (8, 1, Operation::TransferInPlace(out)) => {
                self.cr_reads += 1;
                out[0] = u8::from(self.cr_stuck);
            }
            (8, 2, Operation::TransferInPlace(out)) => out[0] = self.ir,
            (8, 3, Operation::TransferInPlace(out)) => out[0] = 0x42,
            (20, 0xffff, Operation::Write(_)) => self.writes += 1,
            (0, 0x39, Operation::TransferInPlace(out)) => out[0] = 4,
            (4, 0 | 0x18 | 9, Operation::Write(_)) | (12, 0 | 0x2c, Operation::Write(_)) => {}
            (12, 0x1e | 0x1f, Operation::Write(b)) => {
                assert_eq!(self.released, 0xfe);
                assert_eq!(*b, &[16]);
                self.allocated += 1;
            }
            (c, 0x1e, Operation::Write(b)) if c % 32 == 12 && c > 12 => {
                assert_eq!(*b, &[0, 0]);
                self.released |= 1 << (c / 32);
            }
            _ => panic!("unexpected operation"),
        }
        Ok(())
    }
}
fn mac(size: u16, len: u16) -> WiznetDevice<W5500, Spi> {
    WiznetDevice {
        spi: Spi {
            size,
            len,
            ..Default::default()
        },
        reopen: false,
        skipped: false,
        _phantom: PhantomData,
    }
}
#[test]
fn invalid_rx_never_writes_or_slices() {
    for (size, len) in [
        (0, 0),
        (1, 0),
        (2, 2),
        (60, 0),
        (60, 1),
        (60, 2),
        (60, 61),
        (60, 65535),
        (16385, 60),
    ] {
        let mut dev = mac(size, len);
        let mut frame = [9; MTU];
        assert_eq!(block_on(dev.read_frame(&mut frame)), Ok(0));
        assert_eq!(dev.spi.writes, 0);
        assert_eq!(frame, [9; MTU]);
    }
}
#[test]
fn full_mtu_wrap() {
    let mut dev = mac(1516, 1516);
    let mut frame = [0; MTU];
    assert_eq!(block_on(dev.read_frame(&mut frame)), Ok(MTU));
    assert_eq!(frame, [17; MTU]);
    assert_eq!(dev.spi.ptr, Some(1515));
    assert_eq!(block_on(dev.write_frame(&frame)), Ok(MTU));
    assert_eq!(dev.spi.ptr, Some(1513));
    assert_eq!(dev.spi.reads, 4);
}
#[test]
fn unstable_sizes_and_stalled_tx_are_bounded() {
    let mut dev = mac(80, 60);
    dev.spi.unstable = true;
    assert_eq!(block_on(dev.read_frame(&mut [0; MTU])), Ok(0));
    assert_eq!(dev.spi.reads, SIZE_READS);
    for (unstable, size, reads) in [(true, 80, SIZE_READS), (false, 59, 2), (false, 65535, 2)] {
        let mut dev = mac(size, 0);
        dev.spi.unstable = unstable;
        assert_eq!(block_on(dev.write_frame(&[5; 60])), Ok(0));
        assert_eq!(dev.spi.reads, TX_ATTEMPTS * reads);
        assert_eq!(dev.spi.writes, 0);
    }
}
struct Pin;
struct Once(bool);
impl embedded_hal::digital::ErrorType for Pin {
    type Error = Infallible;
}
impl embedded_hal::digital::OutputPin for Pin {
    fn set_high(&mut self) -> Result<(), Infallible> {
        Ok(())
    }
    fn set_low(&mut self) -> Result<(), Infallible> {
        Ok(())
    }
}
impl embedded_hal_async::digital::Wait for Pin {
    async fn wait_for_low(&mut self) -> Result<(), Infallible> {
        Ok(())
    }
    async fn wait_for_high(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
    async fn wait_for_rising_edge(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
    async fn wait_for_falling_edge(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
    async fn wait_for_any_edge(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
}
#[test]
fn stuck_interrupt_yields_and_only_valid_frames_reach_stack() {
    for (size, len, fail, publish) in [
        (0, 0, false, false),
        (60, 1, false, false),
        (60, 60, true, false),
        (60, 60, false, true),
    ] {
        let mut state = State::<1, 1>::new();
        let (ch, mut device) = ch::new(
            &mut state.ch_state,
            ch::driver::HardwareAddress::Ethernet([2; 6]),
        );
        let mut mac = mac(size, len);
        mac.spi.fail = fail;
        let runner = Runner {
            mac,
            ch,
            int: Pin,
            _reset: Pin,
        };
        let mut task = core::pin::pin!(runner.run());
        let mut cx = Context::from_waker(Waker::noop());
        assert!(task.as_mut().poll(&mut cx).is_pending());
        assert_eq!(device.receive(&mut cx).is_some(), publish);
    }
}
#[test]
fn sockets_released_before_allocation() {
    let dev = block_on(WiznetDevice::<W5500, _>::new(Spi::default(), [2; 6])).unwrap();
    assert_eq!(dev.spi.allocated, 2);
    assert_eq!(dev.spi.cr_reads, 1);
}
#[test]
fn oversized_frame_consumed_with_no_delivery() {
    let mut dev = mac(1600, 1517);
    let mut frame = [9; MTU];
    assert_eq!(block_on(dev.read_frame(&mut frame)), Ok(0));
    assert!(dev.skipped);
    assert_eq!(dev.spi.ptr, Some(1516));
    assert_eq!(dev.spi.cr_reads, 1);
    assert_eq!(frame, [9; MTU]);
}
#[test]
fn stuck_command_requires_reset() {
    let mut dev = mac(1516, 1516);
    dev.spi.cr_stuck = true;
    assert_eq!(block_on(dev.read_frame(&mut [0; MTU])), Ok(0));
    assert!(dev.reopen);
    assert_eq!(dev.spi.cr_reads, POLLS);
    assert_eq!(block_on(dev.write_frame(&[1; 60])), Ok(0));
    assert_eq!(dev.spi.send_count, 0);
}
#[test]
fn clear_old_send_ok_and_quarantine_late_ack() {
    let mut dev = mac(1516, 0);
    dev.spi.ir = SEND_OK | 4;
    dev.spi.no_ack = true;
    assert_eq!(block_on(dev.write_frame(&[1; 60])), Ok(0));
    assert_eq!(dev.spi.ir, 4);
    assert!(dev.reopen);
    dev.spi.ir |= SEND_OK;
    assert_eq!(block_on(dev.write_frame(&[2; 60])), Ok(0));
    assert_eq!(dev.spi.send_count, 1);
}
impl embedded_hal_async::digital::Wait for Once {
    async fn wait_for_low(&mut self) -> Result<(), Infallible> {
        assert!(!self.0);
        self.0 = true;
        Ok(())
    }
    async fn wait_for_high(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
    async fn wait_for_rising_edge(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
    async fn wait_for_falling_edge(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
    async fn wait_for_any_edge(&mut self) -> Result<(), Infallible> {
        unreachable!()
    }
}
#[test]
fn oversized_then_valid_without_second_irq() {
    let mut state = State::<1, 1>::new();
    let (ch, mut device) = ch::new(
        &mut state.ch_state,
        ch::driver::HardwareAddress::Ethernet([2; 6]),
    );
    let mut mac = mac(1579, 1517);
    mac.spi.followup = true;
    let runner = Runner {
        mac,
        ch,
        int: Once(false),
        _reset: Pin,
    };
    let mut task = core::pin::pin!(runner.run_checked());
    let mut cx = Context::from_waker(Waker::noop());
    assert!(task.as_mut().poll(&mut cx).is_pending());
    assert!(device.receive(&mut cx).is_none());
    for _ in 0..10 {
        std::thread::sleep(std::time::Duration::from_millis(2));
        assert!(task.as_mut().poll(&mut cx).is_pending());
        if device.receive(&mut cx).is_some() {
            return;
        }
    }
    panic!("missed queued frame")
}
extern crate std;
#[test]
fn repeated_empty_interrupt_exits_checked_runner() {
    let mut state = State::<1, 1>::new();
    let (ch, _device) = ch::new(
        &mut state.ch_state,
        ch::driver::HardwareAddress::Ethernet([2; 6]),
    );
    let runner = Runner {
        mac: mac(0, 0),
        ch,
        int: Pin,
        _reset: Pin,
    };
    block_on(runner.run_checked());
}
impl embedded_hal::digital::ErrorType for Once {
    type Error = Infallible;
}

#[test]
fn corrupt_followup_restarts_without_irq() {
    let mut state = State::<2, 1>::new();
    let (ch, mut dev) = ch::new(
        &mut state.ch_state,
        ch::driver::HardwareAddress::Ethernet([2; 6]),
    );
    let mut mac = mac(124, 62);
    mac.spi.followup = true;
    mac.spi.malformed = true;
    let mut run = core::pin::pin!(
        Runner {
            mac,
            ch,
            int: Once(false),
            _reset: Pin
        }
        .run_checked()
    );
    let mut cx = Context::from_waker(Waker::noop());
    assert!(run.as_mut().poll(&mut cx).is_pending());
    assert!(dev.receive(&mut cx).is_some());
    for _ in 0..5 {
        if run.as_mut().poll(&mut cx).is_ready() {
            return;
        }
    }
    panic!("stalled behind invalid length");
}
