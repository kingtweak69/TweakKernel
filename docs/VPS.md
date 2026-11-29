# TweakOS on a VPS (Contabo and other KVM hosts)

From 0.20.0 the TweakOS Native image (the stick image, `tweakos-usb.img`)
also boots on virtual servers. It works where the host is KVM/QEMU, as at
Contabo, Hetzner and most VPS sellers:

| The host gives | TweakOS uses |
|---|---|
| PC BIOS (SeaBIOS) | the BIOS loader in the image (boot/bios/) |
| UEFI | the UEFI loader, as on a laptop |
| a virtio-scsi or virtio-blk disk (modern or legacy) | the kernel's VirtIO disk driver |
| an NVMe or USB disk | the existing drivers |
| a virtio-net card (modern VirtIO 1.0) | `net`'s VirtIO driver |
| an e1000 or RTL8168 card | `net`'s existing drivers |
| a VGA console over VNC | the VESA framebuffer, the PS/2 keyboard and the PS/2 mouse |

The same image still boots laptops by UEFI. The BIOS parts are extra: code
in the GPT's protective MBR, and a 4 MiB "BIOS boot" partition after the
root that holds the loader's second stage and a copy of the kernel.

## How the BIOS boot works

1. The BIOS runs the boot code in the first sector (`mbr.S`). It reads
   stage 2 from the BIOS boot partition with the BIOS's extended disk
   reads.
2. Stage 2 (`stage2.S`), still in real mode, reads the memory map (E820)
   and copies the kernel ELF to 32 MiB through "unreal" mode. Then it
   picks the largest 32-bit VESA mode up to 1280x1024 and sets it.
3. It enters long mode with the first 4 GiB identity-mapped, and with
   no-execute enabled as UEFI firmware leaves it. `bios.c` then loads the
   kernel's segments, builds the same page tables and the same
   `TweakHandoff` as the UEFI loader, and jumps.

The kernel logs `firmware: PC BIOS` and otherwise cannot tell the
difference. `make qemu`'s tenth boot checks the whole path, on QEMU's
i440fx machine with SeaBIOS, a virtio-scsi disk and a virtio-net card.

## Putting it on a Contabo VPS

**This erases the VPS's disk.** Copy off anything you need first.

1. **Build the image.** Either TweakKernel's `make usb` (the shell) or
   TweakDesktop's `targets/tweakkernel/usb.sh` (the desktop). Convert it
   to qcow2, which is compressed and much smaller:

       qemu-img convert -c -O qcow2 tweakos-usb.img tweakos.qcow2

2. **Put the file at a direct download link.** Contabo downloads custom
   images from a URL. Any host that serves the file itself (not a
   preview page) will do.
3. **Add it in Contabo's control panel.** Custom Images is a paid add-on.
   Add an image with the URL, a name and an OS type. Contabo asks that
   custom images have virtio-scsi and virtio-net drivers; TweakOS has
   both now.
4. **Reinstall the VPS with the custom image.** Contabo's guide says
   cloud-init must be on in the VPS overview. TweakOS ignores cloud-init's
   configuration disk; it only looks for its own disk.
5. **Open the VNC console.** The panel shows its address and password.
   TweakOS boots to its shell (or the desktop) there; there is no SSH yet.
6. **Get on the network.** Run `net`. If DHCP answers, you're done. If
   not, set the address the panel shows for the VPS:

       net config --ip 203.0.113.5/24 --gw 203.0.113.1 --dns 1.1.1.1,8.8.8.8

   The settings are saved in `/TweakOS/Config/net.conf`, and every `net`
   command uses them from then on; `net config dhcp` removes them.
   Then try `net get https://example.com/`.

## Limits

- **Disk space.** The TweakFS root is the image's (192 MiB unless the
  image was built with `TWEAK_ROOT_MIB`), however big the VPS's disk is.
  It does not grow yet.
- **Gateways.** The gateway must be inside the address's subnet. Some
  hosts give a /32 address with an off-subnet gateway; `net` warns and
  the gateway will not answer ARP.
- **Network.** IPv4 only. No incoming connections or servers yet; `net`
  makes outgoing connections only.
- **CPU.** One CPU, polled drivers: correct, not fast.
- **Devices.** Legacy-only virtio-net (no PCI capabilities, from very old
  hypervisors) is not supported; `net` says so.

## The whole disk (0.20.1)

The image is small (a 192 MiB TweakOS root), and the VPS disk is not
(Contabo: 400 GB). On the first boot the kernel notices the disk is bigger
than the image: it moves the GPT's backup copy to the end of the disk,
extends the TweakOS partition (the last one; since 0.20.1 the BIOS boot
partition sits before it) to the end, and grows TweakFS to fill it. The
serial log says `vol: vscsi0 part 3 grown to ... MiB` and `tweakfs grown
from 192 to ... MiB: done`. Nothing has to be done by hand, and it takes
no time: the new space is only marked free, not written. The acceptance
run's VPS boot does this on a 2 GiB disk and checks the result with
`tweakfs.py check` and `scripts/gptcheck.py`.

## SSH (0.20.1)

The network service runs an SSH server on port 22 once
`/TweakOS/Config/ssh/authorized_keys` exists: `ssh tweak@<address>` (any
user name) logs into TweakShell, and `ssh tweak@<address> COMMAND` runs one
command and returns its exit status. It is TweakOS's own implementation
(`native/net/src/sshd.rs`), one modern suite: curve25519-sha256 key
exchange with OpenSSH's strict key exchange (the Terrapin fix), an
ssh-ed25519 host key made on first start
(`/TweakOS/Config/ssh/host_ed25519.pk8`; `net ssh` shows its fingerprint),
chacha20-poly1305@openssh.com, and login by ssh-ed25519 public key only.
No passwords: a public address gets password-guessing bots within minutes.

To set it up, make a key where you will log in from (`ssh-keygen -t
ed25519`; Windows 10 and 11 have `ssh` and `ssh-keygen` built in) and put
the `.pub` line into authorized_keys: on the image with TweakDesktop's
`TWEAKOS_CONFIG_DIR` (as `ssh/authorized_keys`), or later through the
remote link. The server starts within 30 s of the network.

Images can also carry `net.conf` and `remote.tokenurl` this way, so a VPS
comes online by itself on first boot: init starts the network service when
any of these settings exist, and with `--retry` it keeps trying every 30 s.
