//! The network service's side of `net.sockets` (tweak_rt::sock): runs the
//! TCP connections, UDP sockets and name lookups other programs ask for.

use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;
use core::sync::atomic::Ordering;

use smoltcp::iface::SocketHandle;
use smoltcp::socket::{tcp, udp};
use smoltcp::wire::{IpAddress, IpEndpoint};
use tweak_rt::shm::{Mutex, Shared};
use tweak_rt::sock::*;
use tweak_rt::time;

const CONNECT_TICKS: u64 = 20 * time::HZ;
const LIFE_CHECK_TICKS: u64 = time::HZ;
const LINGER_TICKS: u64 = 5 * time::HZ;
/// Datagrams waiting inside the stack, each way.
const UDP_QUEUE: usize = 64;

pub struct Sockd {
    _shm: Shared,
    base: *mut u8,
    conn: [Option<SocketHandle>; SLOTS],
    deadline: [u64; SLOTS],
    shut_sent: [bool; SLOTS],
    /// UDP sockets: the handle and the port.
    udp: [Option<(SocketHandle, u16)>; SLOTS],
    closing_udp: Vec<(SocketHandle, u64)>,
    /// Connections the clients let go of, closing politely (FIN) first.
    closing: Vec<(SocketHandle, u64)>,
    next_life: u64,
}

impl Sockd {
    /// Creates the section (when no other service has it).
    pub fn new() -> Option<Sockd> {
        let shm = Shared::create(NAME, SIZE).ok()?;
        let base = shm.ptr();
        field(base, H_SLOTS).store(SLOTS as u32, Ordering::Relaxed);
        field(base, H_SLOT_SIZE).store(SLOT_SIZE as u32, Ordering::Relaxed);
        field(base, H_VERSION).store(VERSION, Ordering::Relaxed);
        field(base, H_MAGIC).store(MAGIC, Ordering::Release);
        Some(Sockd {
            _shm: shm,
            base,
            conn: [None; SLOTS],
            deadline: [0; SLOTS],
            shut_sent: [false; SLOTS],
            udp: [None; SLOTS],
            closing_udp: Vec::new(),
            closing: Vec::new(),
            next_life: 0,
        })
    }

    fn fail(&mut self, i: usize, msg: &str) {
        let s = slot_base(self.base, i);
        set_message(s, msg);
        field(s, S_STATE).store(FAILED, Ordering::Release);
    }

    /// The network went away: every connection fails, requests wait.
    pub fn network_lost(&mut self) {
        for i in 0..SLOTS {
            self.conn[i] = None;
            self.udp[i] = None;
            let st = field(slot_base(self.base, i), S_STATE).load(Ordering::Acquire);
            if st == BUSY || st == OPEN {
                self.fail(i, "the network connection was lost");
            }
        }
        self.closing.clear();
        self.closing_udp.clear();
        for f in [H_ADDR, H_GATEWAY, H_DNS, H_PREFIX] {
            field(self.base, f).store(0, Ordering::Release);
        }
    }

    /// One pass over the slots.
    pub fn tick(&mut self, n: &mut crate::Net) {
        field(self.base, H_BEAT).fetch_add(1, Ordering::Relaxed);
        let check_life = time::ticks() >= self.next_life;
        if check_life {
            self.next_life = time::ticks() + LIFE_CHECK_TICKS;
            self.publish_addresses(n);
        }
        for i in 0..SLOTS {
            let s = slot_base(self.base, i);
            let mut st = field(s, S_STATE).load(Ordering::Acquire);
            if st == FREE {
                continue;
            }
            // A program that exited or crashed: its slots go.
            if check_life && st != CLAIMED {
                let owner = field(s, S_OWNER).load(Ordering::Acquire);
                if Mutex::open(&format!("net.sockowner.{}", owner)).is_err() {
                    st = CLOSING;
                }
            }
            match st {
                REQUEST => self.start(n, i),
                BUSY => self.connecting(n, i),
                OPEN if self.udp[i].is_some() => self.pump_udp(n, i),
                OPEN => self.pump(n, i),
                CLOSING => {
                    if self.udp[i].is_some() {
                        // What was sent just before closing still goes out.
                        self.pump_udp(n, i);
                    }
                    if let Some((h, _)) = self.udp[i].take() {
                        self.closing_udp.push((h, time::ticks() + time::HZ));
                    }
                    if let Some(h) = self.conn[i].take() {
                        n.sockets.get_mut::<tcp::Socket>(h).close();
                        self.closing.push((h, time::ticks() + LINGER_TICKS));
                    }
                    field(s, S_STATE).store(FREE, Ordering::Release);
                }
                _ => {}
            }
        }
        // Closed connections leave the socket set once their FIN is done.
        let now = time::ticks();
        self.closing_udp.retain(|&(h, until)| {
            let done = n.sockets.get::<udp::Socket>(h).send_queue() == 0 || now >= until;
            if done {
                n.sockets.remove(h);
            }
            !done
        });
        self.closing.retain(|&(h, until)| {
            let st = n.sockets.get::<tcp::Socket>(h).state();
            if st == tcp::State::Closed || st == tcp::State::TimeWait || now >= until {
                n.sockets.get_mut::<tcp::Socket>(h).abort();
                n.sockets.remove(h);
                false
            } else {
                true
            }
        });
    }

    fn start(&mut self, n: &mut crate::Net, i: usize) {
        let s = slot_base(self.base, i);
        field(s, S_STATE).store(BUSY, Ordering::Release);
        if field(s, S_OP).load(Ordering::Acquire) == OP_UDP {
            return self.start_udp(n, i);
        }
        let len = (field(s, S_HOST_LEN).load(Ordering::Acquire) as usize).min(HOST_MAX);
        let host =
            String::from_utf8_lossy(unsafe { core::slice::from_raw_parts(s.add(S_HOST), len) })
                .into_owned();
        let addr = match n.resolve_quiet(&host) {
            Ok(a) => a,
            Err(e) => return self.fail(i, &format!("{}: {}", host, e)),
        };
        field(s, S_ADDR).store(u32::from_le_bytes(addr.octets()), Ordering::Release);
        match field(s, S_OP).load(Ordering::Acquire) {
            OP_RESOLVE => field(s, S_STATE).store(DONE, Ordering::Release),
            OP_CONNECT => {
                let port = field(s, S_PORT).load(Ordering::Acquire) as u16;
                let mut sock = tcp::Socket::new(
                    tcp::SocketBuffer::new(vec![0; 128 * 1024]),
                    tcp::SocketBuffer::new(vec![0; 64 * 1024]),
                );
                sock.set_nagle_enabled(false);
                let h = n.sockets.add(sock);
                let mut r = [0u8; 2];
                let _ = getrandom::getrandom(&mut r);
                let local = 49152 + (u16::from_le_bytes(r) ^ time::ticks() as u16) % 16384;
                let (sk, cx) = (n.sockets.get_mut::<tcp::Socket>(h), n.iface.context());
                if let Err(e) = sk.connect(cx, IpEndpoint::new(IpAddress::Ipv4(addr), port), local)
                {
                    n.sockets.remove(h);
                    return self.fail(i, &format!("{}:{}: {:?}", host, port, e));
                }
                self.conn[i] = Some(h);
                self.deadline[i] = time::ticks() + CONNECT_TICKS;
                self.shut_sent[i] = false;
            }
            _ => self.fail(i, "unknown request"),
        }
    }

    /// The machine's addresses, for programs that list network adapters.
    fn publish_addresses(&self, n: &crate::Net) {
        let v =
            |a: Option<smoltcp::wire::Ipv4Address>| a.map_or(0, |a| u32::from_le_bytes(a.octets()));
        let prefix = n.iface.ip_addrs().first().map_or(0, |c| c.prefix_len());
        field(self.base, H_ADDR).store(v(n.iface.ipv4_addr()), Ordering::Release);
        field(self.base, H_GATEWAY).store(v(n.gateway), Ordering::Release);
        field(self.base, H_DNS).store(v(n.dns_servers.first().copied()), Ordering::Release);
        field(self.base, H_PREFIX).store(prefix as u32, Ordering::Release);
    }

    fn udp_port_used(&self, port: u16) -> bool {
        self.udp.iter().flatten().any(|&(_, p)| p == port)
    }

    fn start_udp(&mut self, n: &mut crate::Net, i: usize) {
        let s = slot_base(self.base, i);
        let mut port = field(s, S_PORT).load(Ordering::Acquire) as u16;
        if port == 0 {
            let mut r = [0u8; 2];
            let _ = getrandom::getrandom(&mut r);
            let at = u16::from_le_bytes(r) % 16384;
            // 64 slots, 16384 ports: one is free.
            port = (0..SLOTS as u16 + 1)
                .map(|k| 49152 + (at + k) % 16384)
                .find(|&p| !self.udp_port_used(p))
                .unwrap_or(49152);
        } else if self.udp_port_used(port) {
            return self.fail(i, &format!("udp port {}: address in use", port));
        }
        let buf = || {
            udp::PacketBuffer::new(
                vec![udp::PacketMetadata::EMPTY; UDP_QUEUE],
                vec![0; UDP_QUEUE * 1024],
            )
        };
        let mut sock = udp::Socket::new(buf(), buf());
        if let Err(e) = sock.bind(port) {
            return self.fail(i, &format!("udp port {}: {:?}", port, e));
        }
        self.udp[i] = Some((n.sockets.add(sock), port));
        field(s, S_PORT).store(port as u32, Ordering::Release);
        field(s, S_ADDR).store(
            field(self.base, H_ADDR).load(Ordering::Acquire),
            Ordering::Release,
        );
        field(s, S_STATE).store(OPEN, Ordering::Release);
    }

    /// Hands a datagram to a socket on this machine; whether one has the port.
    fn deliver_local(&self, from: [u8; 4], from_port: u16, port: u16, data: &[u8]) {
        for (i, u) in self.udp.iter().enumerate() {
            if u.is_some_and(|(_, p)| p == port) {
                let s = slot_base(self.base, i);
                let (h, t) = (field(s, S_RX_HEAD), field(s, S_RX_TAIL));
                dgram_put(rx_data(s), RX, h, t, from, from_port, data);
            }
        }
    }

    fn pump_udp(&mut self, n: &mut crate::Net, i: usize) {
        let Some((h, my_port)) = self.udp[i] else {
            return;
        };
        let s = slot_base(self.base, i);
        let me = field(self.base, H_ADDR)
            .load(Ordering::Acquire)
            .to_le_bytes();
        let mut buf = [0u8; DGRAM_MAX];
        // Client -> network (or another socket here).
        while n.sockets.get::<udp::Socket>(h).can_send() {
            let (th, tt) = (field(s, S_TX_HEAD), field(s, S_TX_TAIL));
            match dgram_take(tx_data(s), TX, th, tt, &mut buf) {
                Ok(None) => break,
                Err(()) => {
                    if let Some((h, _)) = self.udp[i].take() {
                        n.sockets.remove(h);
                    }
                    return self.fail(i, "the send ring is damaged");
                }
                Ok(Some((len, to, port))) => {
                    if to[0] == 127 || (to == me && me != [0; 4]) {
                        let from = if to[0] == 127 { [127, 0, 0, 1] } else { me };
                        self.deliver_local(from, my_port, port, &buf[..len]);
                        continue;
                    }
                    let end = IpEndpoint::new(IpAddress::v4(to[0], to[1], to[2], to[3]), port);
                    // Unsendable (no route, port 0) or no room: lost, as UDP
                    // allows.
                    let _ = n
                        .sockets
                        .get_mut::<udp::Socket>(h)
                        .send_slice(&buf[..len], end);
                }
            }
        }
        // Network -> client. A full ring drops the datagram.
        let sk = n.sockets.get_mut::<udp::Socket>(h);
        while let Ok((data, meta)) = sk.recv() {
            let IpAddress::Ipv4(a) = meta.endpoint.addr;
            let (rh, rt) = (field(s, S_RX_HEAD), field(s, S_RX_TAIL));
            dgram_put(rx_data(s), RX, rh, rt, a.octets(), meta.endpoint.port, data);
        }
    }

    fn connecting(&mut self, n: &mut crate::Net, i: usize) {
        let Some(h) = self.conn[i] else {
            return; // a resolve that is being answered
        };
        let s = slot_base(self.base, i);
        let st = n.sockets.get::<tcp::Socket>(h).state();
        if st == tcp::State::Established {
            field(s, S_STATE).store(OPEN, Ordering::Release);
            return;
        }
        let why = if st == tcp::State::Closed {
            "connection refused"
        } else if time::ticks() >= self.deadline[i] {
            "no answer in 20 s"
        } else {
            return;
        };
        self.conn[i] = None;
        n.sockets.remove(h);
        let port = field(s, S_PORT).load(Ordering::Acquire);
        let a = field(s, S_ADDR).load(Ordering::Acquire).to_le_bytes();
        self.fail(
            i,
            &format!("{}.{}.{}.{}:{}: {}", a[0], a[1], a[2], a[3], port, why),
        );
    }

    fn pump(&mut self, n: &mut crate::Net, i: usize) {
        let Some(h) = self.conn[i] else {
            return self.fail(i, "lost connection");
        };
        let s = slot_base(self.base, i);
        let sk = n.sockets.get_mut::<tcp::Socket>(h);
        // Client -> network.
        let head = field(s, S_TX_HEAD).load(Ordering::Acquire);
        let mut tail = field(s, S_TX_TAIL).load(Ordering::Acquire);
        while head != tail && sk.can_send() {
            let at = tail as usize % TX;
            let run = (head.wrapping_sub(tail) as usize).min(TX - at);
            let data = unsafe { core::slice::from_raw_parts(tx_data(s).add(at), run) };
            match sk.send_slice(data) {
                Ok(0) | Err(_) => break,
                Ok(k) => tail = tail.wrapping_add(k as u32),
            }
        }
        field(s, S_TX_TAIL).store(tail, Ordering::Release);
        let flags = field(s, S_FLAGS).load(Ordering::Acquire);
        if flags & F_TX_SHUT != 0 && head == tail && !self.shut_sent[i] {
            sk.close();
            self.shut_sent[i] = true;
        }
        // Network -> client.
        let mut rhead = field(s, S_RX_HEAD).load(Ordering::Acquire);
        let rtail = field(s, S_RX_TAIL).load(Ordering::Acquire);
        loop {
            let free = RX - rhead.wrapping_sub(rtail) as usize;
            if free == 0 || !sk.can_recv() {
                break;
            }
            let at = rhead as usize % RX;
            let run = free.min(RX - at);
            let buf = unsafe { core::slice::from_raw_parts_mut(rx_data(s).add(at), run) };
            match sk.recv_slice(buf) {
                Ok(0) | Err(_) => break,
                Ok(k) => rhead = rhead.wrapping_add(k as u32),
            }
        }
        field(s, S_RX_HEAD).store(rhead, Ordering::Release);
        if !sk.may_recv() && !sk.can_recv() {
            field(s, S_FLAGS).fetch_or(F_RX_EOF, Ordering::AcqRel);
        }
        if sk.state() == tcp::State::Closed && flags & F_RX_EOF == 0 && !sk.can_recv() {
            // Reset by the peer (or closed both ways): the end of the stream.
            field(s, S_FLAGS).fetch_or(F_RX_EOF, Ordering::AcqRel);
        }
    }
}
