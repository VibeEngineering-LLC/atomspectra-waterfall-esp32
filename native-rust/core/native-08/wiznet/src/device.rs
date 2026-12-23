// WF08 local changes: bounded size reads, RX validation, TX backpressure. See ../../README.md.
use core::marker::PhantomData;

use embedded_hal_async::spi::SpiDevice;

use crate::chip::Chip;

const POLLS: usize = 32;
const SEND_OK: u8 = 0x10;
const TIMEOUT: u8 = 0x08;
const SIZE_READS: usize = 8;
const TX_ATTEMPTS: usize = 8;

#[repr(u8)]
enum Command {
    Open = 0x01,
    Send = 0x20,
    Receive = 0x40,
}

#[repr(u8)]
enum Interrupt {
    Receive = 0b00100_u8,
}

/// Wiznet chip in MACRAW mode
#[derive(Debug)]
pub(crate) struct WiznetDevice<C, SPI> {
    spi: SPI,
    pub(crate) reopen: bool,
    pub(crate) skipped: bool,
    _phantom: PhantomData<C>,
}

/// Error type when initializing a new Wiznet device
pub enum InitError<SE> {
    /// Error occurred when sending or receiving SPI data
    SpiError(SE),
    /// The chip did not accept OPEN or enter MACRAW in time.
    OpenTimeout,
    /// The chip returned a version that isn't expected or supported
    InvalidChipVersion {
        /// The version that is supported
        expected: u8,
        /// The version that was returned by the chip
        actual: u8,
    },
}

impl<SE> From<SE> for InitError<SE> {
    fn from(e: SE) -> Self {
        InitError::SpiError(e)
    }
}

impl<SE> core::fmt::Debug for InitError<SE>
where
    SE: core::fmt::Debug,
{
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        match self {
            InitError::OpenTimeout => f.write_str("OpenTimeout"),
            InitError::SpiError(e) => write!(f, "SpiError({:?})", e),
            InitError::InvalidChipVersion { expected, actual } => {
                write!(f, "InvalidChipVersion {{ expected: {}, actual: {} }}", expected, actual)
            }
        }
    }
}

impl<C: Chip, SPI: SpiDevice> WiznetDevice<C, SPI> {
    /// Create and initialize the driver
    pub async fn new(spi: SPI, mac_addr: [u8; 6]) -> Result<Self, InitError<SPI::Error>> {
        let mut this = Self {
            spi,
            reopen: false,
            skipped: false,
            _phantom: PhantomData,
        };

        // Reset device
        this.bus_write(C::COMMON_MODE, &[0x80]).await?;

        // Check the version of the chip
        let mut version = [0];
        this.bus_read(C::COMMON_VERSION, &mut version).await?;
        if version[0] != C::CHIP_VERSION {
            return Err(InitError::InvalidChipVersion {
                actual: version[0],
                expected: C::CHIP_VERSION,
            });
        }

        // Enable interrupt pin
        this.bus_write(C::COMMON_SOCKET_INTR, &[0x01]).await?;
        // Enable receive interrupt
        this.bus_write(C::SOCKET_INTR_MASK, &[Interrupt::Receive as u8]).await?;

        // Set MAC address
        this.bus_write(C::COMMON_MAC, &mac_addr).await?;

        // Set the raw socket RX/TX buffer sizes.
        C::release_other_sockets(&mut this.spi).await?;
        let buf_kbs = (C::BUF_SIZE / 1024) as u8;
        this.bus_write(C::SOCKET_TXBUF_SIZE, &[buf_kbs]).await?;
        this.bus_write(C::SOCKET_RXBUF_SIZE, &[buf_kbs]).await?;

        // MACRAW mode with MAC filtering.
        this.bus_write(C::SOCKET_MODE, &[C::SOCKET_MODE_VALUE]).await?;
        if !this.command(Command::Open).await? {
            return Err(InitError::OpenTimeout);
        }
        if C::MACRAW_STATUS.is_some() {
            for _ in 0..POLLS {
                let mut status = [0];
                if let Some(addr) = C::MACRAW_STATUS {
                    this.bus_read(addr, &mut status).await?;
                }
                if status[0] == 0x42 {
                    return Ok(this);
                }
                embassy_time::Timer::after_millis(1).await;
            }
            return Err(InitError::OpenTimeout);
        }

        Ok(this)
    }

    async fn bus_read(&mut self, address: C::Address, data: &mut [u8]) -> Result<(), SPI::Error> {
        C::bus_read(&mut self.spi, address, data).await
    }

    async fn bus_write(&mut self, address: C::Address, data: &[u8]) -> Result<(), SPI::Error> {
        C::bus_write(&mut self.spi, address, data).await
    }

    async fn reset_interrupt(&mut self, code: Interrupt) -> Result<(), SPI::Error> {
        let data = [code as u8];
        self.bus_write(C::SOCKET_INTR_CLR, &data).await
    }

    async fn get_tx_write_ptr(&mut self) -> Result<u16, SPI::Error> {
        let mut data = [0u8; 2];
        self.bus_read(C::SOCKET_TX_DATA_WRITE_PTR, &mut data).await?;
        Ok(u16::from_be_bytes(data))
    }

    async fn set_tx_write_ptr(&mut self, ptr: u16) -> Result<(), SPI::Error> {
        let data = ptr.to_be_bytes();
        self.bus_write(C::SOCKET_TX_DATA_WRITE_PTR, &data).await
    }

    async fn get_rx_read_ptr(&mut self) -> Result<u16, SPI::Error> {
        let mut data = [0u8; 2];
        self.bus_read(C::SOCKET_RX_DATA_READ_PTR, &mut data).await?;
        Ok(u16::from_be_bytes(data))
    }

    async fn set_rx_read_ptr(&mut self, ptr: u16) -> Result<(), SPI::Error> {
        let data = ptr.to_be_bytes();
        self.bus_write(C::SOCKET_RX_DATA_READ_PTR, &data).await
    }

    async fn command(&mut self, command: Command) -> Result<bool, SPI::Error> {
        self.bus_write(C::SOCKET_COMMAND, &[command as u8]).await?;
        if C::MACRAW_STATUS.is_none() {
            return Ok(true);
        }
        for _ in 0..POLLS {
            let mut cr = [0];
            self.bus_read(C::SOCKET_COMMAND, &mut cr).await?;
            if cr[0] == 0 {
                return Ok(true);
            }
            embassy_time::Timer::after_millis(1).await;
        }
        Ok(false)
    }

    async fn clear_send(&mut self) -> Result<bool, SPI::Error> {
        self.bus_write(C::SOCKET_INTR_CLR, &[SEND_OK | TIMEOUT]).await?;
        let mut ir = [0];
        self.bus_read(C::SOCKET_INTR, &mut ir).await?;
        Ok(ir[0] & (SEND_OK | TIMEOUT) == 0)
    }

    async fn sent(&mut self) -> Result<bool, SPI::Error> {
        for _ in 0..POLLS {
            let mut ir = [0];
            self.bus_read(C::SOCKET_INTR, &mut ir).await?;
            if ir[0] & TIMEOUT != 0 {
                return Ok(false);
            }
            if ir[0] & SEND_OK != 0 {
                return self.clear_send().await;
            }
            embassy_time::Timer::after_millis(1).await;
        }
        Ok(false)
    }

    // W5500 v1.1.0 pp.54-55: two consecutive equal 16-bit samples.
    // A changing value or invalid capacity fails this attempt without advancing a pointer.
    async fn stable_size(&mut self, rx: bool) -> Result<usize, SPI::Error> {
        let mut previous = None;
        for _ in 0..SIZE_READS {
            let mut bytes = [0; 2];
            let addr = if rx {
                C::SOCKET_RECVD_SIZE
            } else {
                C::SOCKET_TX_FREE_SIZE
            };
            self.bus_read(addr, &mut bytes).await?;
            let size = u16::from_be_bytes(bytes);
            if previous == Some(size) {
                return Ok(if size <= C::BUF_SIZE { usize::from(size) } else { 0 });
            }
            previous = Some(size);
        }
        Ok(0)
    }

    /// Read bytes from the RX buffer.
    async fn read_bytes(&mut self, read_ptr: &mut u16, buffer: &mut [u8]) -> Result<(), SPI::Error> {
        if C::AUTO_WRAP {
            self.bus_read(C::rx_addr(*read_ptr), buffer).await?;
        } else {
            let addr = *read_ptr % C::BUF_SIZE;
            if addr as usize + buffer.len() <= C::BUF_SIZE as usize {
                self.bus_read(C::rx_addr(addr), buffer).await?;
            } else {
                let n = C::BUF_SIZE - addr;
                self.bus_read(C::rx_addr(addr), &mut buffer[..n as usize]).await?;
                self.bus_read(C::rx_addr(0), &mut buffer[n as usize..]).await?;
            }
        }

        *read_ptr = (*read_ptr).wrapping_add(buffer.len() as u16);

        Ok(())
    }

    /// Read an ethernet frame from the device. Returns the number of bytes read.
    pub async fn read_frame(&mut self, frame: &mut [u8]) -> Result<usize, SPI::Error> {
        self.skipped = false;
        if self.reopen {
            return Ok(0);
        }
        let rx_size = self.stable_size(true).await?;
        if rx_size <= 2 {
            self.reopen = rx_size != 0;
            return Ok(0);
        }

        let mut read_ptr = self.get_rx_read_ptr().await?;

        // First two bytes gives the size of the received ethernet frame
        let expected_frame_size: usize = {
            let mut frame_bytes = [0u8; 2];
            self.read_bytes(&mut read_ptr, &mut frame_bytes).await?;
            let size = usize::from(u16::from_be_bytes(frame_bytes));
            if size <= 2 || size > rx_size {
                // IRQ may already have been acknowledged on the preceding frame.
                self.reopen = true;
                return Ok(0);
            }
            size - 2
        };

        let delivered = if let Some(payload) = frame.get_mut(..expected_frame_size) {
            self.read_bytes(&mut read_ptr, payload).await?;
            expected_frame_size
        } else {
            // The complete oversize frame fits in RSR. Drop it, never truncate.
            read_ptr = read_ptr.wrapping_add(expected_frame_size as u16);
            0
        };
        self.reopen = true;
        self.reset_interrupt(Interrupt::Receive).await?;
        self.set_rx_read_ptr(read_ptr).await?;
        if !self.command(Command::Receive).await? {
            return Ok(0);
        }
        self.reopen = false;
        self.skipped = delivered == 0;
        Ok(delivered)
    }

    /// Write an ethernet frame to the device. Returns number of bytes written
    pub async fn write_frame(&mut self, frame: &[u8]) -> Result<usize, SPI::Error> {
        if self.reopen || frame.is_empty() || frame.len() > usize::from(C::BUF_SIZE) {
            return Ok(0);
        }
        for attempt in 1..=TX_ATTEMPTS {
            if self.stable_size(false).await? >= frame.len() {
                break;
            }
            if attempt == TX_ATTEMPTS {
                return Ok(0);
            }
            embassy_futures::yield_now().await;
        }
        let write_ptr = self.get_tx_write_ptr().await?;

        if C::AUTO_WRAP {
            self.bus_write(C::tx_addr(write_ptr), frame).await?;
        } else {
            let addr = write_ptr % C::BUF_SIZE;
            if addr as usize + frame.len() <= C::BUF_SIZE as usize {
                self.bus_write(C::tx_addr(addr), frame).await?;
            } else {
                let n = C::BUF_SIZE - addr;
                self.bus_write(C::tx_addr(addr), &frame[..n as usize]).await?;
                self.bus_write(C::tx_addr(0), &frame[n as usize..]).await?;
            }
        }

        // A lost acknowledgement leaves the socket quarantined until hardware reset.
        self.reopen = true;
        if C::MACRAW_STATUS.is_some() && !self.clear_send().await? {
            return Ok(0);
        }
        self.set_tx_write_ptr(write_ptr.wrapping_add(frame.len() as u16))
            .await?;
        if !self.command(Command::Send).await? {
            return Ok(0);
        }
        if C::MACRAW_STATUS.is_some() && !self.sent().await? {
            return Ok(0);
        }
        self.reopen = false;
        Ok(frame.len())
    }

    pub async fn is_link_up(&mut self) -> bool {
        let mut link = [0];
        self.bus_read(C::COMMON_PHY_CFG, &mut link).await.is_ok() && link[0] & 1 == 1
    }
}

#[cfg(test)]
mod tests;
