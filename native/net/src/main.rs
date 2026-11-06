//! net: TweakOS's network driver and first network tool (TweakKernel
//! 0.19.0 device access). A wired network chip, polled, with the smoltcp
//! TCP/IP stack (0BSD) on top.
//!
//!   net                          the chip, the link, and an address by DHCP
//!   net get HOST [PORT] [PATH]   DHCP, DNS when HOST is a name, then an HTTP
//!                                GET; prints the status line and the start
//!                                of the body
//!
//! Chips: Intel e1000 (QEMU) and Realtek RTL8111/8168.

#![no_std]
#![no_main]

extern crate alloc;

mod nic;

use alloc::boxed::Box;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;
use alloc::format;
use smoltcp::iface::{Config, Interface, SocketSet};
use smoltcp::phy::{Device, DeviceCapabilities, Medium, RxToken, TxToken};
use smoltcp::socket::{dhcpv4, dns, tcp};
use smoltcp::time::Instant;
use smoltcp::wire::{DnsQueryType, EthernetAddress, HardwareAddress, IpAddress, IpCidr, IpEndpoint, Ipv4Address};
use tweak_rt::{println, time};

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
        self.iface.poll(now(), &mut self.phy, &mut self.sockets);
    }

    /// The chip, its link, then an address by DHCP (up to 20 s).
    fn up() -> Result<Net, String> {
        let mut n = nic::open()?;
        let mac = n.mac();
        println!(
            "net: {} mac {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
            n.name(), mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]
        );
        let end = time::ticks() + 600;
        let mut link = n.link();
        while !link.0 && time::ticks() < end {
            time::sleep_ticks(10);
            link = n.link();
        }
        if !link.0 {
            return Err("no link: is the cable plugged in (and the other end on)?".into());
        }
        println!("net: link up, {} Mbit/s", link.1);
        let mut phy = Phy { nic: n, rx: vec![0u8; 2048] };
        let config = Config::new(HardwareAddress::Ethernet(EthernetAddress(mac)));
        let iface = Interface::new(config, &mut phy, now());
        let mut sockets = SocketSet::new(Vec::new());
        let dhcp = sockets.add(dhcpv4::Socket::new());
        let mut net = Net { phy, iface, sockets, dns_servers: Vec::new(), gateway: None };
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
                    if dns.is_empty() { String::from("none") } else { dns.iter().map(|d| format!("{}", d)).collect::<Vec<_>>().join(" ") }
                );
                net.dns_servers = dns;
                net.gateway = gw;
                return Ok(net);
            }
            if time::ticks() >= end {
                return Err("no DHCP answer in 20 s (is the other side sharing its connection?)".into());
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
        let servers: Vec<IpAddress> = self.dns_servers.iter().map(|&a| IpAddress::Ipv4(a)).collect();
        let dns = self.sockets.add(dns::Socket::new(&servers, vec![None]));
        let q = {
            let (s, cx) = (self.sockets.get_mut::<dns::Socket>(dns), self.iface.context());
            s.start_query(cx, host, DnsQueryType::A).map_err(|e| format!("DNS: {:?}", e))?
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
                    println!("net: {} is {}", host, v4);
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

    fn http_get(&mut self, host: &str, port: u16, path: &str) -> Result<(), String> {
        let addr = self.resolve(host)?;
        let sock = tcp::Socket::new(tcp::SocketBuffer::new(vec![0; 65536]), tcp::SocketBuffer::new(vec![0; 4096]));
        let h = self.sockets.add(sock);
        {
            let (s, cx) = (self.sockets.get_mut::<tcp::Socket>(h), self.iface.context());
            s.connect(cx, IpEndpoint::new(IpAddress::Ipv4(addr), port), 49152 + (time::ticks() % 10000) as u16)
                .map_err(|e| format!("connect: {:?}", e))?;
        }
        let request = format!("GET {} HTTP/1.0\r\nHost: {}\r\nUser-Agent: TweakOS-net\r\nConnection: close\r\n\r\n", path, host);
        let mut sent = false;
        let mut got: Vec<u8> = Vec::new();
        let end = time::ticks() + 1500;
        loop {
            self.poll();
            let s = self.sockets.get_mut::<tcp::Socket>(h);
            if !sent && s.can_send() {
                s.send_slice(request.as_bytes()).map_err(|e| format!("send: {:?}", e))?;
                sent = true;
                println!("net: connected to {}:{}, request sent", addr, port);
            }
            if s.can_recv() {
                let _ = s.recv(|b| {
                    got.extend_from_slice(b);
                    (b.len(), ())
                });
            }
            if sent && !s.is_open() || got.len() > 32768 {
                break;
            }
            if s.state() == tcp::State::Closed && !sent {
                return Err("connection refused or reset".into());
            }
            if time::ticks() >= end {
                if got.is_empty() {
                    return Err("no answer in 15 s".into());
                }
                break;
            }
            time::sleep_ticks(1);
        }
        let text = String::from_utf8_lossy(&got);
        let mut lines = text.split("\r\n");
        println!("net: {}", lines.next().unwrap_or("(empty reply)"));
        if let Some(i) = text.find("\r\n\r\n") {
            for l in text[i + 4..].lines().take(6) {
                println!("net| {}", l);
            }
        }
        println!("net: {} bytes received", got.len());
        Ok(())
    }
}

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().collect();
    let result = match args.get(1).copied() {
        None => Net::up().map(|_| ()),
        Some("get") => match args.get(2) {
            Some(host) => {
                let port = args.get(3).and_then(|p| p.parse().ok()).unwrap_or(80);
                let path = args.get(4).copied().unwrap_or("/");
                Net::up().and_then(|mut n| n.http_get(host, port, path))
            }
            None => Err("usage: net get HOST [PORT] [PATH]".into()),
        },
        Some(_) => Err("usage: net | net get HOST [PORT] [PATH]".into()),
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
