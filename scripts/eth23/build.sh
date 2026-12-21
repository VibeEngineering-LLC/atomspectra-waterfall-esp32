#!/usr/bin/env bash
# Run from the repository root in a fresh, disposable ESP-IDF 5.4.4 container.
set -euo pipefail
p=scripts/eth23
cdc=managed_components/espressif__usb_host_cdc_acm
if [ ! -f "$cdc/cdc_acm_host.c" ]; then
    idf.py -DIDF_TARGET=esp32s3 reconfigure
fi
usb="$IDF_PATH/components/usb/usb_host.c"
echo "90c363001ce460d2d1648db89f2db4a7aab126446ce2f6840e27c462a009f83f  $usb" | sha256sum -c -
echo "88bd7d7ffa42f6f5c76f7ec9880f7cbc63a4aabb6e480dc6af0a72a7277b6617  $cdc/cdc_acm_host.c" | sha256sum -c -
patch -F0 "$usb" < "$p/usb_host.c.patch"
patch -F0 "$cdc/cdc_acm_host.c" < "$p/cdc_acm_host.c.patch"
cp main/in21.h "$p/in21.inc" "$cdc/"
for pair in littlefs:joltwallet__littlefs mdns:espressif__mdns usb_host_cdc_acm:espressif__usb_host_cdc_acm; do
    name=${pair%:*}
    if [ ! -e "components/$name" ]; then ln -s "../managed_components/${pair#*:}" "components/$name"; fi
done
export IDF_COMPONENT_MANAGER=0
idf.py -DIDF_TARGET=esp32s3 build
cd build
python -m esptool --chip esp32s3 merge_bin -o waveshare-s3-eth.factory.bin @flash_args
cp atomspectra_gw.bin waveshare-s3-eth.ota.bin
sha256sum waveshare-s3-eth.*.bin > SHA256SUMS.txt
