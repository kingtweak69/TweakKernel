# TweakSSH development

The network service owns the NIC and smoltcp stack. Do not open a second
NIC driver from a separate daemon. The first milestone is an opt-in,
one-connection TCP reachability test:

    net ssh-probe 2222

From a separate machine connect to the guest on TCP 2222 and read the
fixed response. The probe exits after one acknowledged response or 30
seconds. It exposes no shell, files, credentials, or SSH protocol.
QEMU's BIOS/virtio-net VPS test forwards loopback TCP 22222 to guest 2222.

Next: integrate an established SSH protocol implementation with this
network service, provision persistent host keys and explicit authorized
public keys, then add authenticated command execution and file transfer.
Do not enable port 22 or execute remote commands before authentication
and interoperability tests pass.

The existing HTTPS downloader can stage an updated native net binary:

    net get https://YOUR-TRUSTED-HOST/net -o /Users/net.new

Verify the artifact and preserve the old binary before installation.
Do not replace the running network service remotely without a recovery
console or a tested rollback path.