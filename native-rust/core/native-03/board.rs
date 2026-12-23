use crate::media::Region;
use embedded_hal::spi::SpiBus;
use embedded_hal_bus::spi::ExclusiveDevice;
use embedded_sdmmc::SdCard;
use esp_hal::{
    Blocking,
    delay::Delay,
    gpio::{Level, Output, OutputConfig},
    peripherals::*,
    spi::master::{Config, Spi},
    time::Rate,
    usb::otg::{Usb, embassy_usb_host::Driver},
};
use esp_storage::FlashStorage;
use wf_native_design::journal::Io;
pub fn host<'d>(usb: USB_FS<'d>, dp: GPIO20<'d>, dm: GPIO19<'d>) -> Driver<'d> {
    Driver::new(Usb::new_fs(usb, dp, dm))
}
pub fn journal<'d>(flash: FLASH<'d>, base: u32, len: u32) -> Result<Region<FlashStorage<'d>>, Io> {
    if esp_storage::flash_encryption() {
        return Err(Io);
    }
    Region::reserved(FlashStorage::new(flash).multicore_auto_park(), base, len)
}
type Card<'d> = SdCard<ExclusiveDevice<Spi<'d, Blocking>, Output<'d>, Delay>, Delay>;
pub fn card<'d>(
    spi: SPI2<'d>,
    sck: GPIO7<'d>,
    mosi: GPIO6<'d>,
    miso: GPIO5<'d>,
    cs: GPIO4<'d>,
) -> Result<Card<'d>, Io> {
    let cs = Output::new(cs, Level::High, OutputConfig::default());
    let mut bus = Spi::new(spi, Config::default().with_frequency(Rate::from_khz(400)))
        .map_err(|_| Io)?
        .with_sck(sck)
        .with_mosi(mosi)
        .with_miso(miso);
    SpiBus::write(&mut bus, &[0xff; 10]).map_err(|_| Io)?;
    SpiBus::flush(&mut bus).map_err(|_| Io)?;
    let dev = ExclusiveDevice::new(bus, cs, Delay::new()).map_err(|_| Io)?;
    let sd = SdCard::new(dev, Delay::new());
    sd.num_bytes().map_err(|_| Io)?;
    sd.spi(|dev| {
        dev.bus_mut()
            .apply_config(&Config::default().with_frequency(Rate::from_mhz(4)))
    })
    .map_err(|_| Io)?;
    Ok(sd)
}
