//! First TweakSSH milestone: bounded, opt-in inbound TCP reachability test.
//! This is NOT an SSH server. No authentication, shell or file access is exposed.
use alloc::{format, string::String, vec};
use smoltcp::socket::tcp;
use tweak_rt::{println, time};

const REPLY: &[u8] = b"TweakSSH transport probe\r\n";
const WAIT: u64 = 30 * time::HZ;

pub(crate) fn probe(net: &mut crate::Net, port: u16) -> Result<(), String> {
    if port == 0 {
        return Err("port must be nonzero".into());
    }
    let socket = tcp::Socket::new(
        tcp::SocketBuffer::new(vec![0; 4096]),
        tcp::SocketBuffer::new(vec![0; 4096]),
    );
    let h = net.sockets.add(socket);
    let result = (|| {
        net.sockets
            .get_mut::<tcp::Socket>(h)
            .listen(port)
            .map_err(|e| format!("listen: {:?}", e))?;
        println!("TweakSSH probe: listening on TCP {} for 30 seconds", port);
        let deadline = time::ticks() + WAIT;
        let mut sent = 0;

        while time::ticks() < deadline {
            net.poll();
            let s = net.sockets.get_mut::<tcp::Socket>(h);
            if s.can_send() && sent < REPLY.len() {
                sent += s
                    .send_slice(&REPLY[sent..])
                    .map_err(|e| format!("probe send: {:?}", e))?;
            }
            if s.state() == tcp::State::Closed {
                return Err("probe connection closed before reply".into());
            }
            if sent == REPLY.len() && s.send_queue() == 0 {
                s.close();
                for _ in 0..20 {
                    net.poll();
                    time::sleep_ticks(1);
                }
                println!("TweakSSH probe: inbound connection succeeded");
                return Ok(());
            }
            time::sleep_ticks(1);
        }
        Err("probe timed out; no completed inbound connection".into())
    })();
    net.sockets.get_mut::<tcp::Socket>(h).abort();
    net.poll();
    net.sockets.remove(h);
    result
}
