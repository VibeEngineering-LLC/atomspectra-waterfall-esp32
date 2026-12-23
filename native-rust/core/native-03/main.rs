#![no_std]
#![no_main]
#![forbid(unsafe_code)]
// Link test only. No reserved flash address and no persistent writes.
use esp_hal::timer::timg::TimerGroup;
use wf_native_io::{board, usb};
esp_bootloader_esp_idf::esp_app_desc!();
#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {
        core::hint::spin_loop()
    }
}
#[esp_rtos::main]
async fn main(_spawner: embassy_executor::Spawner) {
    let p = esp_hal::init(esp_hal::Config::default());
    esp_rtos::start(TimerGroup::new(p.TIMG0).timer0);
    let mut host = board::host(p.USB_FS, p.GPIO20, p.GPIO19);
    let mut flash = esp_storage::FlashStorage::new(p.FLASH);
    let mut probe = [0; 4];
    let _ = core::hint::black_box(embedded_storage::nor_flash::ReadNorFlash::read(
        &mut flash, 0, &mut probe,
    ));
    let _sd = core::hint::black_box(board::card(p.SPI2, p.GPIO7, p.GPIO6, p.GPIO5, p.GPIO4));
    let mut b = [0; 64];
    let mut retry = false;
    loop {
        let result = if core::mem::take(&mut retry) {
            usb::retry(&mut host).await
        } else {
            usb::connect(&mut host).await
        };
        if let Ok(mut port) = result {
            loop {
                match port.receive(&mut b).await {
                    Ok(pkt) => {
                        core::hint::black_box(pkt);
                    }
                    Err(usb::Fault::Line(_) | usb::Fault::Size) => continue,
                    Err(usb::Fault::Transport) => {
                        retry = true;
                        break;
                    }
                    Err(_) => break,
                }
            }
        }
    }
}
