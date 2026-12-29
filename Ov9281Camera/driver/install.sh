#!/bin/sh
# Run on the UNO Q in this directory: build and install the OV9281 driver for
# the running kernel and add the camera to the boot device tree. Reboot after.
# Run it again after a kernel update or `arduino-linux-config hw enable/reload`.
set -eu

kernel=$(uname -r)
dtb=/boot/efi/dtb/qcom/qrb2210-arduino-imola.dtb

make -C "/lib/modules/$kernel/build" M="$PWD" modules
sudo install -D -m 644 ov9282.ko "/lib/modules/$kernel/updates/ov9282.ko"
sudo depmod "$kernel"

if fdtget "$dtb" /soc@0/cci@5c1b000/i2c-bus@0/camera@60 compatible >/dev/null 2>&1; then
    echo "Device tree already has the camera"
else
    dtc -q -@ -I dts -O dtb -o ov9281-csi0.dtbo ov9281-csi0.dtso
    fdtoverlay -i "$dtb" -o new.dtb ov9281-csi0.dtbo
    sudo cp "$dtb" "$dtb.before-ov9281"
    sudo cp new.dtb "$dtb.new"
    sudo sync
    sudo mv "$dtb.new" "$dtb"
    sudo sync
    cmp new.dtb "$dtb"
fi
echo "Done, reboot to use the camera"
