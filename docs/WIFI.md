# Wi-Fi: MediaTek MT7922 (`net wifi`)

The laptop's Wi-Fi is a MediaTek MT7922 (PCI 14c3:0616, the MT7921
family). TweakOS drives it natively, polled, in `net`, following what
Linux's mt76 driver does (mt7921e; BSD-3-Clause-Clear). The pure parts
(register map, firmware files, MCU messages) are in `native/mtfw` with host
tests; the chip itself is in `native/net/src/mt7922.rs`.

## Licence

The register map and layouts derived from mt76 keep its copyright notice
and 3-clause BSD licence: `native/mtfw/LICENSE-mt76`, which `make usb` also
puts on the stick as `/TweakOS/Share/Licenses/mt76.txt`.

## Firmware

MediaTek's firmware, from linux-firmware:

    sh scripts/fetch-mediatek-firmware.sh

puts `WIFI_MT7922_patch_mcu_1_1_hdr.bin` (the ROM patch),
`WIFI_RAM_CODE_MT7922_1.bin` (the firmware) and `LICENCE.mediatek` in
`build/firmware/mediatek`. MediaTek's licence allows redistributing them
with MediaTek devices, so `make usb` (and TweakDesktop's `usb.sh`) put them
in `/TweakOS/Firmware/mediatek` on the stick whenever they are there.

## Stages

| stage | command | result |
|---|---|---|
| 1 | `net wifi` | the chip powered up, firmware running, MAC address |
| 2 | `net wifi scan` | the networks around |
| 3 | `net wifi connect NAME` | joined, WPA2-PSK |
| 4 | `net get ...` | DHCP, DNS, HTTPS over Wi-Fi |

### Stage 1: the chip starts

1. Ownership: firmware-own then driver-own (CONN_ON_LPCTL), the chip id
   (0x7922) and revision through the L1 remap window, the WF subsystem reset.
2. WFDMA: rings TX0 (frames), TX16 (firmware download), TX17 (MCU
   commands), RX0 and RX4 (MCU events), RX2 (frames), at Linux's sizes,
   with Linux's prefetch settings.
3. Firmware: the ROM patch under the patch semaphore (PATCH_START_REQ, the
   bytes in 4 KiB FW_SCATTER chunks on TX16, PATCH_FINISH_REQ), then the
   RAM firmware's five regions (TARGET_ADDRESS_LEN_REQ each) and
   FW_START_REQ at the override address. Running when CONN_ON_MISC's low
   bits read 3.
4. GET_NIC_CAPAB: the reply's TLV 7 is the MAC address.

`net wifi` prints each step; on a failure it prints `wifi: stopped:` with
the registers that tell where.
