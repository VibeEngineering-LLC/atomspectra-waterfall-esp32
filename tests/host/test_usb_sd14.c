#include "../../main/usb_sd14.h"
#include <assert.h>
#include <string.h>
#include <stdio.h>

int main(void) {
    usb_sd14_diag_t d = {0};
    unsigned legacy = 0;
    for (unsigned n = 0; n < 256; n++) {
        legacy += usb_sd14_status(&d, (uint8_t)n, false, 12345678901ULL, 3, 17007);
        assert(!usb_sd14_status(&d, (uint8_t)n, true, 12345678902ULL, 4, 0));
    }
    assert(legacy == 240 && d.ftdi_status_only == 256 && d.ftdi_status_only_errors == 240);
    assert(d.ftdi_oe == 256 && d.ftdi_pe == 256 && d.ftdi_fe == 256 && d.ftdi_fifo == 256);
    assert(d.ftdi_last_error_us == 12345678902ULL && d.ftdi_last_error_flash_phase == 4);
    assert(d.ftdi_last_error_gap_us == 0 && d.ftdi_last_error_mask == 0x8e);
    assert(usb_sd14_status(&d, 2, false, 12345679902ULL, 1, 999));
    assert(d.ftdi_oe == 257 && d.ftdi_pe == 256 && d.ftdi_last_error_gap_us == 999);
    assert(!usb_sd14_gap(&d, 0, 45000, 1024));
    assert(!usb_sd14_gap(&d, 45000, 57000, 2));
    assert(!usb_sd14_gap(&d, 45000, 145000, 1024));
    assert(usb_sd14_gap(&d, 45000, 144999, 1024) == 99999);
    assert(usb_sd14_gap(&d, 144999, 161999, 10) == 17000);
    assert(d.rx_burst_gap_samples == 2 && d.rx_burst_gap_max_us == 99999);
    assert(d.rx_burst_gap_last_us == 17000);
    char h[48];
    for (int n = 0; n <= 17; n++) {
        for (int i = 0; i < 16; i++) h[i] = (char)(i * 17);
        usb_sd14_hex(h, (size_t)n);
        assert(strlen(h) == (n >= 16 ? 47u : (size_t)n * 3));
        assert(strncmp(h, "00 11 22 33 44 55 66 77 88 99 aa bb cc dd ee ff", strlen(h)) == 0);
    }
    puts("usb_sd14 OK");
    return 0;
}
