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

### Stage 2: the scan (`net wifi scan [--active]`)

After the firmware is up, as Linux's mt7921 init, start and add_interface:
EFUSE_BUFFER_MODE (calibration from the eFuse), the MAC registers
(mt7921_mac_init: RX length 1536, no RXD group 5), the RTS threshold,
"KeepFullPwr 1" (no deep sleep: the driver is polled), MAC_INIT_CTRL (band
0 on), the world channel domain, SET_RX_PATH (channel 1, the antennas the
PHY capability reports), TX power tables for both bands (each message
followed by a register read, as Linux paces them), then the station
interface (UNI DEV_INFO and BSS_INFO basic, 48-byte UNI header) and the RX
filter.

START_HW_SCAN lists the 13 2.4 GHz and 25 5 GHz world channels; passive by
default (listening for beacons), `--active` also sends probe requests.
Frames come in on RX2: the RXD (with groups 4, 1, 2, 3 when present) is
parsed by `mtfw::scan::rx_frame`, beacons and probe responses by
`mtfw::wlan`. The scan ends with the SCAN_DONE event (0x0D), whose beacon
counts are printed next to what the host received.

Result on the laptop (0.20.0): the passive scan lists the networks around,
with signal, channel and security. Stage 2 works on the MT7922.

### Stage 3: connecting (`net wifi connect NAME --password PASSWORD`)

As Linux's mt7921 + mac80211 do it for a station, trimmed to a legacy
(non-HT) WPA2-PSK association:

1. Scan, pick the strongest access point with that name; WPA2 or
   WPA2/WPA3 only (WPA3-only needs SAE, not written yet).
2. The AP's WLAN table entry (wcid 1, UNI STA_REC, state none), then the
   radio on its channel (UNI ROC JOIN, waiting for the grant event).
3. Open System authentication and the association request (SSID, the AP's
   rates, our RSN element) as host-built 802.11 frames on TX0: a 64-byte
   TXWI (TXD + TXP with a token) per frame, fixed lowest basic rate, the
   ALTX0 queue; completion by TX-free notifications.
4. After the association response: BSS_INFO (BSSID, beacon interval,
   DTIM, connected) and RLM (channel), the AP's STA_REC in state assoc, our
   own group entry (wcid 19), power save off.
5. The 4-way handshake in `mtfw::wpa`: EAPOL arrives as raw 802.11 data
   (RX header translation off), goes out as 802.3 with hardware header
   translation; message 4 unencrypted, then the pairwise key (wcid 1, key
   0) and the group key (wcid 19, its index) as STA_REC KEY_V2.

Every step prints; refusals print the 802.11 status code and what it means.

Stage 3 result on the laptop: joined a Verizon Fios router (WPA2,
channel 6): authenticated, associated, 4-way handshake done, pairwise and
group keys installed, on the first run.

### Stage 4: internet over Wi-Fi

`net wifi connect` saves the network in `/TweakOS/Config/wifi.conf`: its
name and its pre-shared key (the PMK derived from the password, never the
password itself). When `net` finds no network cable chip and the laptop
has an MT7922, it joins the saved network and uses it as its network chip
(`WifiNic`): Ethernet frames go out on TX0 with the hardware's 802.3 to
802.11 translation and CCMP encryption (wcid 1's pairwise key); data frames
from the AP come in decrypted, and are turned back into Ethernet frames for
smoltcp. Frames the chip did not decrypt (other than EAPOL) and frames with
cipher, ICV or MIC errors are dropped. `net wifi forget` deletes the
setting. Each `net` command joins afresh (a few seconds).

Not yet: CCMP replay checking (the PN in RXD group 1), group-key rekeys,
power save, HT/VHT rates (the link is legacy 802.11a/g, up to 54 Mbit/s).

Stage 4 result on the laptop: `net get https://example.com/` over Wi-Fi:
DHCP 192.168.1.155/24 from the Fios router, DNS, TLS (certificate valid),
HTTP/1.1 200 OK. TweakOS is on the internet through its own Wi-Fi driver.
Joining now rescans (actively) up to twice when a passive scan misses the
network.

## The network service: staying connected (0.20.0)

The connection lives in one long-running program, `net service`, as on any
other OS: it owns the network chip (the cable, or the saved Wi-Fi network
when there is no cable link) and the TCP/IP stack, keeps DHCP renewed,
and reconnects when the link drops. `init` starts it at boot when a Wi-Fi
network is saved; otherwise the first `net` command starts it. `net`,
`net up`, `net dns` and `net get` are clients: they hand the command to the
service and print what it says, so only the first one after boot waits
for the connection. `net down` stops it; `net config` and `net wifi ...`
stop it while they change settings or use the chip (`net wifi connect`
saves the network, then brings the service up on it).

The channel is userspace only: a named shared section `net.service`
(header, request, 252 KiB output ring) and a named mutex `net.client` (one
client at a time); stdout of the service goes into the ring through
tweak-rt's stdout hook. Both sides poll every tick; a client gives up when
the service's heartbeat stops (5 s while serving, 90 s while connecting).

## The remote link (`net remote`)

The network service can poll a private GitHub repository for commands:
`cmd/next.txt` holds an id line and then TweakShell command lines; the
service runs them in `tsh --stdio` (without blocking its other work),
uploads the output and exit status as `out/<id>.txt` through GitHub's
contents API, and remembers the id (`/TweakOS/Config/remote.last`) so a
command never runs twice. `@fetch <repo path> <file>` downloads a file
from the repository and renames it over `<file>`: programs update without
a new stick.

    net remote --token TOKEN [--repo OWNER/NAME]   (default kingtweak69/TweakOS-remote)
    net remote                                     show the setting
    net remote off

The token is a fine-grained GitHub token for that one repository
(Contents: read and write), kept in `/TweakOS/Config/remote.conf`. Anyone
who can write to the repository can run commands on the machine while the
service runs: keep the repository private and the token limited to it.
The QEMU acceptance runs the link against the host's stand-in for the API
(`qemu-netserve.py`) and checks the uploaded output.
