//! net: TweakOS's network driver and network tool (TweakKernel 0.19.0
//! device access). A wired network chip, polled, with the smoltcp TCP/IP
//! stack (0BSD) on top, and rustls for HTTPS.
//!
//!   net, net up                 the connection (the network service starts it
//!                               and keeps it up between commands)
//!   net down                    stop the network service
//!   net dns NAME [--dns IP]     look a name up
//!   net get URL [-o FILE] [--ca FILE] [--dns IP]
//!                               download http:// or https:// URL (redirects
//!                               followed); prints the start of the body, or
//!                               saves all of it to FILE
//!   net wifi                    start the MT7922 Wi-Fi chip: firmware, MAC
//!   net wifi scan [--active]    list the Wi-Fi networks around
//!   net wifi connect NAME --password PASSWORD
//!                               join a WPA2 network and save it: with no
//!                               network cable, net uses it (net wifi forget)
//!   net config                  show the saved address settings
//!   net config --ip A.B.C.D/N --gw G [--dns D[,D2]]
//!                               save a static address (used instead of DHCP
//!                               from then on); `net config dhcp` forgets it
//!
//! `--dns IP` asks that server instead of DHCP's; `--ca FILE` trusts the PEM
//! certificates in FILE as well as the built-in roots (Mozilla's). `--ip`
//! and `--gw` on any command use a static address for that run only.
//!
//! Chips: Intel e1000 (QEMU), Realtek RTL8111/8168, and VirtIO net (KVM
//! virtual machines and VPSes).

#![no_std]
#![no_main]

extern crate alloc;

mod entropy;
mod http;
mod mt7922;
mod nic;
mod remote;
mod service;
mod sockd;
mod sshd;
mod tls;
mod virtio;

use alloc::boxed::Box;
use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;
use smoltcp::iface::{Config, Interface, SocketHandle, SocketSet};
use smoltcp::phy::{Device, DeviceCapabilities, Medium, RxToken, TxToken};
use smoltcp::socket::{dhcpv4, dns, tcp};
use smoltcp::time::Instant;
use smoltcp::wire::{
    DnsQueryType, EthernetAddress, HardwareAddress, IpAddress, IpCidr, IpEndpoint, Ipv4Address,
    Ipv4Cidr,
};
use tweak_rt::{fs, println, time};

fn now() -> Instant {
    Instant::from_millis((time::ticks() * 10) as i64)
}

struct Phy {
    nic: Box<dyn nic::Nic>,
    rx: Vec<u8>,
}

struct Rx(Vec<u8>);
struct Tx<'a>(&'a mut dyn nic::Nic);

impl RxToken for Rx {
    fn consume<R, F: FnOnce(&[u8]) -> R>(self, f: F) -> R {
        f(&self.0)
    }
}

impl TxToken for Tx<'_> {
    fn consume<R, F: FnOnce(&mut [u8]) -> R>(self, len: usize, f: F) -> R {
        let mut buf = vec![0u8; len];
        let r = f(&mut buf);
        // A full ring: wait briefly for the chip to catch up.
        for _ in 0..1000 {
            if self.0.send(&buf) {
                break;
            }
        }
        r
    }
}

impl Device for Phy {
    type RxToken<'a> = Rx;
    type TxToken<'a> = Tx<'a>;

    fn receive(&mut self, _t: Instant) -> Option<(Rx, Tx<'_>)> {
        loop {
            match self.nic.recv(&mut self.rx) {
                Some(0) => continue, // a dropped frame
                Some(n) => return Some((Rx(self.rx[..n].to_vec()), Tx(&mut *self.nic))),
                None => return None,
            }
        }
    }

    fn transmit(&mut self, _t: Instant) -> Option<Tx<'_>> {
        Some(Tx(&mut *self.nic))
    }

    fn capabilities(&self) -> DeviceCapabilities {
        let mut c = DeviceCapabilities::default();
        c.medium = Medium::Ethernet;
        c.max_transmission_unit = 1514;
        c
    }
}

struct Net {
    phy: Phy,
    iface: Interface,
    sockets: SocketSet<'static>,
    dns_servers: Vec<Ipv4Address>,
    gateway: Option<Ipv4Address>,
}

impl Net {
    fn poll(&mut self) {
        service::beat();
        self.iface.poll(now(), &mut self.phy, &mut self.sockets);
    }

    /// The chip, its link, then an address: the static one, or by DHCP
    /// (up to 20 s).
    fn up(st: Option<&Static>) -> Result<Net, String> {
        let mut n = nic::open()?;
        let mac = n.mac();
        println!(
            "net: {} mac {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
            n.name(),
            mac[0],
            mac[1],
            mac[2],
            mac[3],
            mac[4],
            mac[5]
        );
        // With a saved Wi-Fi network, give a cable 3 s, then use Wi-Fi.
        let wifi = n.name() != mt7922::NAME && mt7922::present() && mt7922::has_saved();
        let end = time::ticks() + if wifi { 300 } else { 600 };
        let mut link = n.link();
        while !link.0 && time::ticks() < end {
            time::sleep_ticks(10);
            link = n.link();
        }
        let (n, mac, link) = if !link.0 && wifi {
            println!("net: no cable on the {}; using Wi-Fi", n.name());
            drop(n);
            let mut w: Box<dyn nic::Nic> = Box::new(mt7922::open_saved()?);
            let mac = w.mac();
            let link = w.link();
            (w, mac, link)
        } else {
            (n, mac, link)
        };
        if !link.0 {
            return Err("no link: is the cable plugged in (and the other end on)?".into());
        }
        if link.1 > 0 {
            println!("net: link up, {} Mbit/s", link.1);
        } else {
            println!("net: link up");
        }
        let mut phy = Phy {
            nic: n,
            rx: vec![0u8; 2048],
        };
        let config = Config::new(HardwareAddress::Ethernet(EthernetAddress(mac)));
        let iface = Interface::new(config, &mut phy, now());
        let mut sockets = SocketSet::new(Vec::new());
        if let Some(st) = st {
            let mut net = Net {
                phy,
                iface,
                sockets,
                dns_servers: st.dns.clone(),
                gateway: st.gw,
            };
            let addr = st.ip;
            net.iface.update_ip_addrs(|a| {
                a.clear();
                let _ = a.push(IpCidr::Ipv4(addr));
            });
            if st.gw_auto {
                let (cidr, g) = net.find_gateway(addr)?;
                net.gateway = Some(g);
                // Remember it: later starts need no search.
                let found = Static {
                    ip: cidr,
                    gw: Some(g),
                    dns: st.dns.clone(),
                    gw_auto: false,
                };
                if let Err(e) = save_conf(&found) {
                    println!("net: (could not save the gateway: {})", e);
                }
                println!(
                    "net: gateway {} answers; saved address {} gateway {}",
                    g, cidr, g
                );
                return Ok(net);
            }
            if let Some(g) = st.gw {
                if !addr.contains_addr(&g) {
                    println!("net: warning: gateway {} is outside {}", g, addr);
                }
                let _ = net.iface.routes_mut().add_default_ipv4_route(g);
            }
            println!(
                "net: static address {} gateway {} dns {}",
                addr,
                st.gw.map(|g| format!("{}", g)).unwrap_or("none".into()),
                if st.dns.is_empty() {
                    String::from("none")
                } else {
                    st.dns
                        .iter()
                        .map(|d| format!("{}", d))
                        .collect::<Vec<_>>()
                        .join(" ")
                }
            );
            return Ok(net);
        }
        let dhcp = sockets.add(dhcpv4::Socket::new());
        let mut net = Net {
            phy,
            iface,
            sockets,
            dns_servers: Vec::new(),
            gateway: None,
        };
        let end = time::ticks() + 2000;
        loop {
            net.poll();
            let ev = net.sockets.get_mut::<dhcpv4::Socket>(dhcp).poll();
            if let Some(dhcpv4::Event::Configured(cfg)) = ev {
                let (addr, gw) = (cfg.address, cfg.router);
                let dns: Vec<Ipv4Address> = cfg.dns_servers.iter().copied().collect();
                net.iface.update_ip_addrs(|a| {
                    a.clear();
                    let _ = a.push(IpCidr::Ipv4(addr));
                });
                if let Some(g) = gw {
                    let _ = net.iface.routes_mut().add_default_ipv4_route(g);
                }
                println!(
                    "net: DHCP address {} gateway {} dns {}",
                    addr,
                    gw.map(|g| format!("{}", g)).unwrap_or("none".into()),
                    if dns.is_empty() {
                        String::from("none")
                    } else {
                        dns.iter()
                            .map(|d| format!("{}", d))
                            .collect::<Vec<_>>()
                            .join(" ")
                    }
                );
                net.dns_servers = dns;
                net.gateway = gw;
                return Ok(net);
            }
            if time::ticks() >= end {
                return Err(
                    "no DHCP answer in 20 s (is the other side sharing its connection?)".into(),
                );
            }
            time::sleep_ticks(1);
        }
    }

    fn resolve(&mut self, host: &str) -> Result<Ipv4Address, String> {
        if let Ok(a) = host.parse::<Ipv4Address>() {
            return Ok(a);
        }
        if self.dns_servers.is_empty() {
            return Err("no DNS server from DHCP".into());
        }
        let servers: Vec<IpAddress> = self
            .dns_servers
            .iter()
            .map(|&a| IpAddress::Ipv4(a))
            .collect();
        let dns = self.sockets.add(dns::Socket::new(&servers, vec![None]));
        // The socket goes when the lookup is done: the network service
        // makes many lookups in one stack.
        let r = self.lookup(dns, host, false);
        self.sockets.remove(dns);
        r
    }

    /// `--gw auto`: tries the first (and for /24 the last) address of the
    /// address's network at the usual sizes, pinging 1.1.1.1 and 8.8.8.8
    /// through each; the first that answers is the gateway.
    fn find_gateway(&mut self, addr: Ipv4Cidr) -> Result<(Ipv4Cidr, Ipv4Address), String> {
        let ip = u32::from_be_bytes(addr.address().octets());
        let mut tried = Vec::new();
        let mut candidates: Vec<(u8, u32)> = Vec::new();
        // The usual sizes (Contabo: /18), the given one first: the first
        // address of each, and for /24 also .254 and .2 (QEMU's).
        for prefix in [addr.prefix_len(), 24, 18, 22, 20, 16] {
            if !(8..=30).contains(&prefix) {
                continue;
            }
            let mask = u32::MAX << (32 - prefix);
            let base = ip & mask;
            let mut gs = alloc::vec![base + 1];
            if prefix == 24 {
                gs.push((base | !mask) - 1);
                gs.push(base + 2);
            }
            for g in gs {
                if g != ip && !candidates.iter().any(|c| c.1 == g) {
                    candidates.push((prefix, g));
                }
            }
        }
        println!(
            "net: looking for the gateway ({} candidates)...",
            candidates.len()
        );
        // Pass 1: the internet through each candidate (only a real gateway
        // forwards it; a neighbour that merely answers pings does not).
        // Pass 2, for networks that block outside pings: the candidate itself.
        for pass in 0..2 {
            for &(prefix, g) in &candidates {
                let cidr = Ipv4Cidr::new(addr.address(), prefix);
                let gw = Ipv4Address::from_bits(g);
                self.iface.update_ip_addrs(|a| {
                    a.clear();
                    let _ = a.push(IpCidr::Ipv4(cidr));
                });
                self.iface.routes_mut().remove_default_ipv4_route();
                let _ = self.iface.routes_mut().add_default_ipv4_route(gw);
                let answered = if pass == 0 {
                    self.ping(Ipv4Address::new(1, 1, 1, 1), 150)
                } else {
                    self.ping(gw, 40)
                };
                if answered {
                    if pass == 1 {
                        println!(
                            "net: (no pings through any candidate; {} answers itself)",
                            gw
                        );
                    }
                    return Ok((cidr, gw));
                }
                if pass == 0 {
                    tried.push(format!("{}", gw));
                }
            }
        }
        self.iface.routes_mut().remove_default_ipv4_route();
        Err(format!(
            "no gateway answered (tried {}); ask the host for the gateway and use --gw",
            tried.join(" ")
        ))
    }

    /// One ICMP echo to `to`; true if it answers within `ticks`.
    fn ping(&mut self, to: Ipv4Address, ticks: u64) -> bool {
        use smoltcp::socket::icmp;
        let rx = icmp::PacketBuffer::new(vec![icmp::PacketMetadata::EMPTY; 4], vec![0u8; 512]);
        let tx = icmp::PacketBuffer::new(vec![icmp::PacketMetadata::EMPTY; 4], vec![0u8; 512]);
        let h = self.sockets.add(icmp::Socket::new(rx, tx));
        let ident = 0x7457u16;
        let mut ok = false;
        if self
            .sockets
            .get_mut::<icmp::Socket>(h)
            .bind(icmp::Endpoint::Ident(ident))
            .is_ok()
        {
            // Echo request: type 8, code 0, checksum, ident, sequence, data.
            let mut pkt = [
                8u8,
                0,
                0,
                0,
                (ident >> 8) as u8,
                ident as u8,
                0,
                1,
                b'T',
                b'w',
                b'e',
                b'a',
                b'k',
                b'O',
                b'S',
                b'!',
            ];
            let mut sum: u32 = 0;
            for c in pkt.chunks(2) {
                sum += u16::from_be_bytes([c[0], c[1]]) as u32;
            }
            while sum > 0xFFFF {
                sum = (sum & 0xFFFF) + (sum >> 16);
            }
            let ck = !(sum as u16);
            pkt[2] = (ck >> 8) as u8;
            pkt[3] = ck as u8;
            // Resent every 0.15 s: the first one is dropped while the stack
            // looks up the next hop's hardware address (ARP).
            let end = time::ticks() + ticks;
            let mut next_send = 0;
            while time::ticks() < end && !ok {
                if time::ticks() >= next_send {
                    let _ = self
                        .sockets
                        .get_mut::<icmp::Socket>(h)
                        .send_slice(&pkt, IpAddress::Ipv4(to));
                    next_send = time::ticks() + 15;
                }
                self.poll();
                let s = self.sockets.get_mut::<icmp::Socket>(h);
                while let Ok((data, from)) = s.recv() {
                    if from == IpAddress::Ipv4(to)
                        && data.len() >= 8
                        && data[0] == 0
                        && data[4..6] == pkt[4..6]
                    {
                        ok = true;
                    }
                }
                time::sleep_ticks(1);
            }
        }
        self.sockets.remove(h);
        ok
    }

    /// As resolve, without printing (the remote link's polling).
    fn resolve_quiet(&mut self, host: &str) -> Result<Ipv4Address, String> {
        if let Ok(a) = host.parse::<Ipv4Address>() {
            return Ok(a);
        }
        let servers: Vec<IpAddress> = self
            .dns_servers
            .iter()
            .map(|&a| IpAddress::Ipv4(a))
            .collect();
        if servers.is_empty() {
            return Err("no DNS server".into());
        }
        let dns = self.sockets.add(dns::Socket::new(&servers, vec![None]));
        let r = self.lookup(dns, host, true);
        self.sockets.remove(dns);
        r
    }

    fn lookup(
        &mut self,
        dns: SocketHandle,
        host: &str,
        quiet: bool,
    ) -> Result<Ipv4Address, String> {
        let q = {
            let (s, cx) = (
                self.sockets.get_mut::<dns::Socket>(dns),
                self.iface.context(),
            );
            s.start_query(cx, host, DnsQueryType::A)
                .map_err(|e| format!("DNS: {:?}", e))?
        };
        let end = time::ticks() + 1000;
        loop {
            self.poll();
            match self.sockets.get_mut::<dns::Socket>(dns).get_query_result(q) {
                Ok(addrs) => {
                    // IPv4 only (proto-ipv4): every answer is an A record.
                    let Some(IpAddress::Ipv4(v4)) = addrs.first().copied() else {
                        return Err(format!("DNS: no IPv4 address for {}", host));
                    };
                    if !quiet {
                        println!("net: {} is {}", host, v4);
                    }
                    return Ok(v4);
                }
                Err(dns::GetQueryResultError::Pending) => {}
                Err(e) => return Err(format!("DNS: {:?}", e)),
            }
            if time::ticks() >= end {
                return Err("DNS: no answer in 10 s".into());
            }
            time::sleep_ticks(1);
        }
    }

    /// A TCP connection (up to 15 s to connect).
    fn connect(&mut self, addr: Ipv4Address, port: u16) -> Result<Tcp<'_>, String> {
        let sock = tcp::Socket::new(
            tcp::SocketBuffer::new(vec![0; 256 * 1024]),
            tcp::SocketBuffer::new(vec![0; 64 * 1024]),
        );
        let h = self.sockets.add(sock);
        let mut r = [0u8; 2];
        let _ = getrandom::getrandom(&mut r);
        let local = 49152 + (u16::from_le_bytes(r) ^ time::ticks() as u16) % 16384;
        {
            let (s, cx) = (self.sockets.get_mut::<tcp::Socket>(h), self.iface.context());
            s.connect(cx, IpEndpoint::new(IpAddress::Ipv4(addr), port), local)
                .map_err(|e| format!("connect: {:?}", e))?;
        }
        let t = Tcp { net: self, h };
        let end = time::ticks() + 1500;
        loop {
            t.net.poll();
            let s = t.net.sockets.get_mut::<tcp::Socket>(h);
            match s.state() {
                tcp::State::Established => return Ok(t),
                tcp::State::Closed => return Err(format!("{}:{}: connection refused", addr, port)),
                _ => {}
            }
            if time::ticks() >= end {
                return Err(format!("{}:{}: no answer in 15 s", addr, port));
            }
            time::sleep_ticks(1);
        }
    }
}

/// A byte stream: TCP, or TLS over TCP.
pub trait Stream {
    fn send_all(&mut self, data: &[u8]) -> Result<(), String>;
    /// Some bytes, or 0 when the peer has closed.
    fn recv(&mut self, buf: &mut [u8]) -> Result<usize, String>;
}

/// Seconds without progress before a transfer gives up.
const IDLE_TICKS: u64 = 30 * time::HZ;

struct Tcp<'a> {
    net: &'a mut Net,
    h: SocketHandle,
}

impl Stream for Tcp<'_> {
    fn send_all(&mut self, mut data: &[u8]) -> Result<(), String> {
        let mut idle_end = time::ticks() + IDLE_TICKS;
        while !data.is_empty() {
            self.net.poll();
            let s = self.net.sockets.get_mut::<tcp::Socket>(self.h);
            if !s.may_send() {
                return Err("the connection closed while sending".into());
            }
            let n = if s.can_send() {
                s.send_slice(data).map_err(|e| format!("send: {:?}", e))?
            } else {
                0
            };
            data = &data[n..];
            crate::service::background(self.net);
            if n > 0 {
                idle_end = time::ticks() + IDLE_TICKS;
            } else if time::ticks() >= idle_end {
                return Err("send: no progress in 30 s".into());
            } else {
                time::sleep_ticks(1);
            }
        }
        self.net.poll();
        Ok(())
    }

    fn recv(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        let end = time::ticks() + IDLE_TICKS;
        loop {
            self.net.poll();
            crate::service::background(self.net);
            let s = self.net.sockets.get_mut::<tcp::Socket>(self.h);
            if s.can_recv() {
                let n = s.recv_slice(buf).map_err(|e| format!("recv: {:?}", e))?;
                if n > 0 {
                    return Ok(n);
                }
            }
            if !s.may_recv() {
                return Ok(0);
            }
            if time::ticks() >= end {
                return Err("no data in 30 s".into());
            }
            time::sleep_ticks(1);
        }
    }
}

impl Drop for Tcp<'_> {
    fn drop(&mut self) {
        self.net.sockets.get_mut::<tcp::Socket>(self.h).close();
        for _ in 0..20 {
            self.net.poll();
            if self.net.sockets.get::<tcp::Socket>(self.h).state() == tcp::State::Closed {
                break;
            }
            time::sleep_ticks(1);
        }
        self.net.sockets.get_mut::<tcp::Socket>(self.h).abort();
        self.net.poll();
        self.net.sockets.remove(self.h);
    }
}

/// Where a download's body goes.
enum Sink {
    /// The screen: the first lines of a text body.
    Screen { shown: Vec<u8> },
    File {
        file: fs::File,
        path: String,
        /// Body bytes not yet written: the file grows 1 MiB at a time
        /// (one TweakFS write per 16 KiB read made big downloads crawl).
        pending: Vec<u8>,
    },
}

impl Sink {
    /// Writes what is still buffered.
    fn flush(&mut self) -> Result<(), String> {
        if let Sink::File {
            file,
            path,
            pending,
        } = self
            && !pending.is_empty()
        {
            file.append(pending)
                .map_err(|e| format!("{}: {}", path, e.as_str()))?;
            pending.clear();
        }
        Ok(())
    }

    fn write(&mut self, data: &[u8], total: u64) -> Result<(), String> {
        match self {
            Sink::Screen { shown } => {
                let room = 2048usize.saturating_sub(shown.len());
                shown.extend_from_slice(&data[..room.min(data.len())]);
                Ok(())
            }
            Sink::File {
                file,
                path,
                pending,
            } => {
                pending.extend_from_slice(data);
                if pending.len() >= 1 << 20 {
                    file.append(pending)
                        .map_err(|e| format!("{}: {}", path, e.as_str()))?;
                    pending.clear();
                }
                let mib = 1 << 20;
                if total / mib != (total - data.len() as u64) / mib {
                    println!("net: {} MiB", total / mib);
                }
                Ok(())
            }
        }
    }
}

/// One request on a stream: returns the response head; the body goes to
/// `sink` unless it is a redirect.
fn exchange(
    stream: &mut dyn Stream,
    url: &http::Url,
    sink: &mut Sink,
) -> Result<(http::Head, u64), String> {
    stream.send_all(&url.request())?;
    let mut resp = http::Response::new();
    let mut buf = vec![0u8; 16384];
    let mut early: Vec<u8> = Vec::new();
    let mut keep = true;
    loop {
        let n = stream.recv(&mut buf)?;
        if n == 0 {
            break;
        }
        if resp.head.is_none() {
            resp.feed(&buf[..n], &mut |b| {
                early.extend_from_slice(b);
                Ok(())
            })?;
            if let Some(h) = &resp.head {
                println!("net: {}", h.status_line);
                keep = !is_redirect(h);
                if keep && !early.is_empty() {
                    sink.write(&early, early.len() as u64)?;
                }
            }
        } else {
            let before = resp.body_bytes;
            resp.feed(&buf[..n], &mut |b| {
                if keep {
                    sink.write(b, before + b.len() as u64)
                } else {
                    Ok(())
                }
            })?;
        }
        if resp.complete() {
            break;
        }
    }
    let complete = resp.complete();
    let head = resp
        .head
        .take()
        .ok_or("the server closed the connection without a response")?;
    let got = resp.body_bytes;
    if let Some(len) = head.content_length
        && got < len
        && keep
    {
        return Err(format!(
            "the connection closed after {} of {} bytes",
            got, len
        ));
    }
    if head.chunked && !complete && keep {
        return Err(format!(
            "the connection closed after {} bytes, before the last chunk",
            got
        ));
    }
    Ok((head, got))
}

fn is_redirect(h: &http::Head) -> bool {
    matches!(h.status, 301 | 302 | 303 | 307 | 308) && h.location.is_some()
}

struct GetOptions {
    out: Option<String>,
    ca: Option<String>,
}

fn get(net: &mut Net, url: &str, opts: &GetOptions) -> Result<(), String> {
    let mut url = http::Url::parse(url)?;
    let mut sink = match &opts.out {
        Some(path) => {
            let file = fs::File::create(path).map_err(|e| format!("{}: {}", path, e.as_str()))?;
            Sink::File {
                file,
                path: path.clone(),
                pending: Vec::new(),
            }
        }
        None => Sink::Screen { shown: Vec::new() },
    };
    let mut tls_config = None;
    for _ in 0..6 {
        let addr = net.resolve(&url.host)?;
        let tcp = net.connect(addr, url.port)?;
        println!(
            "net: connected to {}:{}{}",
            addr,
            url.port,
            if url.https { " (TLS)" } else { "" }
        );
        let (head, bytes) = if url.https {
            if tls_config.is_none() {
                let ca = match &opts.ca {
                    Some(p) => Some(
                        fs::File::open(p)
                            .and_then(|f| f.read_all())
                            .map_err(|e| format!("{}: {}", p, e.as_str()))?,
                    ),
                    None => None,
                };
                tls_config = Some(tls::config(ca.as_deref())?);
            }
            let config = tls_config.clone().unwrap();
            let mut t = tls::Tls::connect(config, &url.host, tcp)?;
            println!(
                "net: TLS handshake done, certificate valid for {}",
                url.host
            );
            exchange(&mut t, &url, &mut sink)?
        } else {
            let mut tcp = tcp;
            exchange(&mut tcp, &url, &mut sink)?
        };
        if is_redirect(&head) {
            let loc = head.location.as_deref().unwrap_or("");
            url = url.join(loc)?;
            println!(
                "net: redirected to {}://{}:{}{}",
                if url.https { "https" } else { "http" },
                url.host,
                url.port,
                url.path
            );
            continue;
        }
        sink.flush()?;
        match &sink {
            Sink::Screen { shown } => {
                let text = String::from_utf8_lossy(shown);
                for l in text.lines().take(12) {
                    println!("net| {}", l);
                }
                println!("net: {} bytes received", bytes);
            }
            Sink::File { path, .. } => println!("net: saved {} bytes to {}", bytes, path),
        }
        return if head.status < 400 {
            Ok(())
        } else {
            Err(format!("the server answered {}", head.status))
        };
    }
    Err("too many redirects".into())
}

/// A static address (`net config`, or `--ip`/`--gw` for one run).
#[derive(Clone)]
struct Static {
    ip: Ipv4Cidr,
    gw: Option<Ipv4Address>,
    dns: Vec<Ipv4Address>,
    /// `--gw auto`: find the gateway (and the network size) by trying.
    gw_auto: bool,
}

const NET_CONF: &str = "/TweakOS/Config/net.conf";

fn parse_dns(v: &str) -> Result<Vec<Ipv4Address>, String> {
    v.split(',')
        .map(|d| {
            d.trim()
                .parse()
                .map_err(|_| format!("not an IPv4 address: {}", d))
        })
        .collect()
}

/// The saved settings: `ip=`, `gw=` and `dns=` lines.
fn load_conf() -> Result<Option<Static>, String> {
    let Ok(text) = fs::read_to_string(NET_CONF) else {
        return Ok(None);
    };
    let (mut ip, mut gw, mut dns, mut gw_auto) = (None, None, Vec::new(), false);
    for line in text.lines() {
        let Some((k, v)) = line.split_once('=') else {
            continue;
        };
        let v = v.trim();
        match k.trim() {
            "ip" => {
                ip = Some(
                    v.parse::<Ipv4Cidr>()
                        .map_err(|_| format!("{}: bad ip= {}", NET_CONF, v))?,
                )
            }
            "gw" if v == "auto" => gw_auto = true,
            "gw" => {
                gw = Some(
                    v.parse::<Ipv4Address>()
                        .map_err(|_| format!("{}: bad gw= {}", NET_CONF, v))?,
                )
            }
            "dns" => dns = parse_dns(v).map_err(|e| format!("{}: {}", NET_CONF, e))?,
            _ => {}
        }
    }
    Ok(ip.map(|ip| Static {
        ip,
        gw,
        dns,
        gw_auto,
    }))
}

fn save_conf(st: &Static) -> Result<(), String> {
    let mut text = format!("ip={}\n", st.ip);
    if st.gw_auto {
        text.push_str("gw=auto\n");
    } else if let Some(g) = st.gw {
        text.push_str(&format!("gw={}\n", g));
    }
    if !st.dns.is_empty() {
        text.push_str(&format!(
            "dns={}\n",
            st.dns
                .iter()
                .map(|d| format!("{}", d))
                .collect::<Vec<_>>()
                .join(",")
        ));
    }
    let mut f = fs::File::create(NET_CONF).map_err(|e| format!("{}: {}", NET_CONF, e.as_str()))?;
    f.append(text.as_bytes())
        .map_err(|e| format!("{}: {}", NET_CONF, e.as_str()))
}

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().collect();
    let mut pos: Vec<&str> = Vec::new();
    let mut opts = GetOptions {
        out: None,
        ca: None,
    };
    let mut dns: Option<Vec<Ipv4Address>> = None;
    let mut ip: Option<Ipv4Cidr> = None;
    let mut gw: Option<Ipv4Address> = None;
    let mut gw_auto = false;
    let usage = "usage: net | net up | net down | net wifi [scan] | net dns NAME | net get URL [-o FILE] [--ca FILE] | net config [dhcp | --ip A/N --gw G --dns D]\n\
                 (every command also takes --dns IP[,IP2], --ip A.B.C.D/N and --gw IP)";
    let mut i = 1;
    while i < args.len() {
        let value = args.get(i + 1).copied();
        match args[i] {
            "-o" | "--ca" | "--dns" | "--ip" | "--gw" => {
                let Some(v) = value else {
                    println!("net: {} needs a value", args[i]);
                    return 2;
                };
                match args[i] {
                    "-o" => opts.out = Some(v.into()),
                    "--ca" => opts.ca = Some(v.into()),
                    "--ip" => match v.parse::<Ipv4Cidr>() {
                        Ok(a) => ip = Some(a),
                        // A bare address: /24 to start (--gw auto tries others).
                        Err(_) if v.parse::<Ipv4Address>().is_ok() => {
                            ip = Some(Ipv4Cidr::new(v.parse().unwrap(), 24))
                        }
                        Err(_) => {
                            println!(
                                "net: --ip needs an address with its prefix length, like 203.0.113.5/24"
                            );
                            return 2;
                        }
                    },
                    "--gw" if v == "auto" => gw_auto = true,
                    "--gw" => match v.parse() {
                        Ok(a) => gw = Some(a),
                        Err(_) => {
                            println!("net: --gw needs an IPv4 address (or auto)");
                            return 2;
                        }
                    },
                    _ => match parse_dns(v) {
                        Ok(a) => dns = Some(a),
                        Err(e) => {
                            println!("net: --dns: {}", e);
                            return 2;
                        }
                    },
                }
                i += 2;
            }
            a => {
                pos.push(a);
                i += 1;
            }
        }
    }
    if pos.first().copied() == Some("wifi") {
        // The service owns the chip: stop it for these commands.
        let was_running = service::stop(false);
        let r = match pos.get(1).copied() {
            None => mt7922::status(),
            Some("scan") => mt7922::scan(args.contains(&"--active")),
            Some("forget") => mt7922::forget(),
            Some("connect") => {
                let pw = args
                    .iter()
                    .position(|a| *a == "--password")
                    .and_then(|i| args.get(i + 1).copied());
                match (pos.get(2).copied(), pw) {
                    (Some(name), Some(pw)) if name != "--password" => {
                        match mt7922::connect(name, pw) {
                            Ok(()) => return service::request(&["up"]),
                            Err(e) => Err(e),
                        }
                    }
                    _ => Err("usage: net wifi connect NAME --password PASSWORD".into()),
                }
            }
            Some(_) => {
                Err("usage: net wifi [scan [--active] | connect NAME --password PASSWORD]".into())
            }
        };
        if was_running && pos.get(1).copied() != Some("forget") {
            println!("wifi: (the network service was stopped for this; net brings it back)");
        }
        return match r {
            Ok(()) => 0,
            Err(e) => {
                println!("wifi: stopped: {}", e);
                1
            }
        };
    }
    match pos.first().copied() {
        Some("service") => return service::serve(args.contains(&"--retry")),
        Some("remote") if args.contains(&"--token-url") => {
            // The service downloads the token file (it owns the network).
            let i = args.iter().position(|a| *a == "--token-url").unwrap();
            let Some(url) = args.get(i + 1).copied() else {
                println!("net: usage: net remote --token-url URL [--repo OWNER/NAME]");
                return 2;
            };
            let repo = args
                .iter()
                .position(|a| *a == "--repo")
                .and_then(|j| args.get(j + 1).copied());
            let mut req = alloc::vec!["remote-token-url", url];
            if let Some(r) = repo {
                req.push(r);
            }
            return service::request(&req);
        }
        Some("remote") => {
            let rest: Vec<&str> = args
                .iter()
                .skip_while(|a| **a != "remote")
                .skip(1)
                .copied()
                .collect();
            return match remote::setup(&rest) {
                Ok(()) => {
                    // The running service rereads the setting (0.20.2: no
                    // restart, so SSH sessions stay); a stopped one starts.
                    if !rest.is_empty() {
                        return service::request(&["remote-reload"]);
                    }
                    0
                }
                Err(e) => {
                    println!("net: {}", e);
                    1
                }
            };
        }
        Some("down") => {
            service::stop(true);
            return 0;
        }
        _ => {}
    }
    if pos.first().copied() == Some("config") {
        // New settings take effect when the service next starts.
        if pos.get(1).is_some() || ip.is_some() {
            service::stop(false);
        }
        let r = match (pos.get(1).copied(), ip) {
            (Some("dhcp"), _) => match fs::remove(NET_CONF) {
                Ok(()) | Err(tweak_rt::Error::NoEnt) => {
                    println!("net: DHCP from now on");
                    Ok(())
                }
                Err(e) => Err(format!("{}: {}", NET_CONF, e.as_str())),
            },
            (None, Some(ip)) => {
                let st = Static {
                    ip,
                    gw,
                    dns: dns.clone().unwrap_or_default(),
                    gw_auto,
                };
                save_conf(&st).map(|_| {
                    println!(
                        "net: saved to {}: address {} gateway {}",
                        NET_CONF,
                        st.ip,
                        if st.gw_auto {
                            String::from("auto (found when the network starts)")
                        } else {
                            st.gw.map(|g| format!("{}", g)).unwrap_or("none".into())
                        }
                    )
                })
            }
            (None, None) => match load_conf() {
                Ok(Some(st)) => {
                    println!(
                        "net: static address {} gateway {} dns {}",
                        st.ip,
                        st.gw.map(|g| format!("{}", g)).unwrap_or("none".into()),
                        st.dns
                            .iter()
                            .map(|d| format!("{}", d))
                            .collect::<Vec<_>>()
                            .join(" ")
                    );
                    Ok(())
                }
                Ok(None) => {
                    println!("net: DHCP (no {})", NET_CONF);
                    Ok(())
                }
                Err(e) => Err(e),
            },
            _ => Err(usage.into()),
        };
        return match r {
            Ok(()) => 0,
            Err(e) => {
                println!("net: {}", e);
                1
            }
        };
    }
    let st = match ip {
        Some(ip) => Some(Static {
            ip,
            gw,
            dns: Vec::new(),
            gw_auto,
        }),
        None => match load_conf() {
            Ok(s) => s,
            Err(e) => {
                println!("net: {}", e);
                return 1;
            }
        },
    };
    let up = || {
        Net::up(st.as_ref()).map(|mut n| {
            if let Some(d) = dns.clone() {
                n.dns_servers = d;
            }
            n
        })
    };
    // The connection lives in the network service; --ip/--gw for one run
    // still bring the chip up here.
    if ip.is_none() && gw.is_none() {
        return service::request(&args[1..]);
    }
    service::stop(false);
    let result = match (pos.first().copied(), pos.get(1).copied()) {
        (None, _) => up().map(|_| ()),
        (Some("dns"), Some(name)) => up().and_then(|mut n| n.resolve(name).map(|_| ())),
        (Some("get"), Some(url)) => up().and_then(|mut n| get(&mut n, url, &opts)),
        _ => Err(usage.into()),
    };
    match result {
        Ok(()) => 0,
        Err(e) => {
            println!("net: {}", e);
            1
        }
    }
}

tweak_rt::entry!(main);
