//! HTTPS: rustls (Apache-2.0/MIT/ISC) with ring's cryptography, through
//! rustls's unbuffered API, which needs no std I/O: we hand it the bytes
//! the TCP socket gave us and send what it asks us to send. The trusted
//! roots are Mozilla's (webpki-roots, CDLA-Permissive-2.0), plus any CA
//! named with `--ca`; certificate dates are checked against the kernel's
//! wall clock (the RTC read at boot).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::sync::Arc;
use alloc::vec;
use alloc::vec::Vec;
use core::time::Duration;

use rustls::client::UnbufferedClientConnection;
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::unbuffered::{
    AppDataRecord, ConnectionState, EncodeError, EncryptError, InsufficientSizeError,
    UnbufferedStatus,
};
use rustls::{ClientConfig, RootCertStore};

use crate::Stream;

#[derive(Debug)]
struct Clock;

impl rustls::time_provider::TimeProvider for Clock {
    fn current_time(&self) -> Option<UnixTime> {
        tweak_rt::time::wall_ns().map(|ns| UnixTime::since_unix_epoch(Duration::from_nanos(ns)))
    }
}

/// The client configuration: Mozilla's roots plus the PEM certificates in
/// `extra_ca` (a file's bytes), TLS 1.2 and 1.3.
pub fn config(extra_ca: Option<&[u8]>) -> Result<Arc<ClientConfig>, String> {
    if !crate::entropy::available() {
        return Err("TLS: this CPU has no hardware random number generator (RDRAND/RDSEED)".into());
    }
    if tweak_rt::time::wall_ns().is_none() {
        return Err(
            "TLS: the kernel has no wall clock, so certificate dates cannot be checked".into(),
        );
    }
    let mut roots = RootCertStore {
        roots: webpki_roots::TLS_SERVER_ROOTS.into(),
    };
    if let Some(pem) = extra_ca {
        let mut added = 0;
        for cert in CertificateDer::pem_slice_iter(pem) {
            let cert = cert.map_err(|e| format!("--ca: {:?}", e))?;
            roots.add(cert).map_err(|e| format!("--ca: {}", e))?;
            added += 1;
        }
        if added == 0 {
            return Err("--ca: no PEM certificate in the file".into());
        }
    }
    let provider = Arc::new(rustls::crypto::ring::default_provider());
    let config = ClientConfig::builder_with_details(provider, Arc::new(Clock))
        .with_safe_default_protocol_versions()
        .map_err(|e| format!("TLS: {}", e))?
        .with_root_certificates(roots)
        .with_no_client_auth();
    Ok(Arc::new(config))
}

enum Progress {
    /// The connection did something; ask again.
    Again,
    /// Handshake done, nothing to do until the peer sends more.
    Idle,
    /// Our application data is encrypted and sent.
    Sent,
    /// The handshake needs more bytes from the peer.
    NeedBytes,
    Closed,
}

/// A TLS connection over another stream.
pub struct Tls<S: Stream> {
    conn: UnbufferedClientConnection,
    sock: S,
    incoming: Vec<u8>,
    in_used: usize,
    outgoing: Vec<u8>, // encoded records not yet sent
    plain: Vec<u8>,
    plain_pos: usize,
}

fn tls_err(e: impl core::fmt::Display) -> String {
    format!("TLS: {}", e)
}

/// Appends what `f` writes to `out`, growing `out` when rustls asks for room.
fn append_with<E: core::fmt::Display>(
    out: &mut Vec<u8>,
    mut f: impl FnMut(&mut [u8]) -> Result<usize, E>,
    too_small: impl Fn(&E) -> Option<InsufficientSizeError>,
) -> Result<(), String> {
    let used = out.len();
    out.resize(used + 4096, 0);
    let n = match f(&mut out[used..]) {
        Ok(n) => n,
        Err(e) => {
            let Some(InsufficientSizeError { required_size }) = too_small(&e) else {
                out.truncate(used);
                return Err(tls_err(e));
            };
            out.resize(used + required_size, 0);
            f(&mut out[used..]).map_err(tls_err)?
        }
    };
    out.truncate(used + n);
    Ok(())
}

impl<S: Stream> Tls<S> {
    /// Connects: the handshake, including the certificate check for `host`.
    pub fn connect(config: Arc<ClientConfig>, host: &str, sock: S) -> Result<Tls<S>, String> {
        let name = ServerName::try_from(host.to_string())
            .map_err(|_| format!("TLS: bad server name {:?}", host))?;
        let conn = UnbufferedClientConnection::new(config, name).map_err(tls_err)?;
        let mut t = Tls {
            conn,
            sock,
            incoming: vec![0; 32 * 1024],
            in_used: 0,
            outgoing: Vec::new(),
            plain: Vec::new(),
            plain_pos: 0,
        };
        loop {
            match t.process(None)? {
                Progress::Idle => return Ok(t),
                Progress::NeedBytes => {
                    if t.read_more()? == 0 {
                        return Err(
                            "TLS: the server closed the connection during the handshake".into()
                        );
                    }
                }
                Progress::Closed => {
                    return Err("TLS: the server closed the connection during the handshake".into());
                }
                Progress::Again | Progress::Sent => {}
            }
        }
    }

    fn read_more(&mut self) -> Result<usize, String> {
        if self.in_used == self.incoming.len() {
            let n = self.incoming.len() * 2;
            self.incoming.resize(n, 0);
        }
        let n = self.sock.recv(&mut self.incoming[self.in_used..])?;
        self.in_used += n;
        Ok(n)
    }

    /// One step of rustls's state machine. `app`: data to send once the
    /// handshake is done.
    fn process(&mut self, app: Option<&[u8]>) -> Result<Progress, String> {
        let UnbufferedStatus { mut discard, state } = self
            .conn
            .process_tls_records(&mut self.incoming[..self.in_used]);
        let state = state.map_err(tls_err)?;
        let progress = match state {
            ConnectionState::ReadTraffic(mut s) => {
                while let Some(r) = s.next_record() {
                    let AppDataRecord {
                        discard: d,
                        payload,
                    } = r.map_err(tls_err)?;
                    discard += d;
                    self.plain.extend_from_slice(payload);
                }
                Progress::Again
            }
            ConnectionState::EncodeTlsData(mut s) => {
                // Handshake messages queue up until TransmitTlsData.
                append_with(
                    &mut self.outgoing,
                    |out| s.encode(out),
                    |e| match e {
                        EncodeError::InsufficientSize(i) => Some(*i),
                        _ => None,
                    },
                )?;
                Progress::Again
            }
            ConnectionState::TransmitTlsData(s) => {
                self.sock.send_all(&self.outgoing)?;
                self.outgoing.clear();
                s.done();
                Progress::Again
            }
            ConnectionState::BlockedHandshake => Progress::NeedBytes,
            ConnectionState::WriteTraffic(mut w) => match app {
                Some(data) => {
                    append_with(
                        &mut self.outgoing,
                        |out| w.encrypt(data, out),
                        |e| match e {
                            EncryptError::InsufficientSize(i) => Some(*i),
                            _ => None,
                        },
                    )?;
                    self.sock.send_all(&self.outgoing)?;
                    self.outgoing.clear();
                    Progress::Sent
                }
                None => Progress::Idle,
            },
            ConnectionState::PeerClosed | ConnectionState::Closed => Progress::Closed,
            _ => return Err("TLS: unexpected connection state".into()),
        };
        if discard != 0 {
            self.incoming.copy_within(discard..self.in_used, 0);
            self.in_used -= discard;
        }
        Ok(progress)
    }
}

impl<S: Stream> Stream for Tls<S> {
    fn send_all(&mut self, data: &[u8]) -> Result<(), String> {
        loop {
            match self.process(Some(data))? {
                Progress::Sent => return Ok(()),
                Progress::Closed => return Err("TLS: the connection is closed".into()),
                Progress::NeedBytes => {
                    if self.read_more()? == 0 {
                        return Err("TLS: the server closed the connection".into());
                    }
                }
                Progress::Again | Progress::Idle => {}
            }
        }
    }

    /// Decrypted bytes, or 0 at the end (close_notify or the TCP close).
    fn recv(&mut self, buf: &mut [u8]) -> Result<usize, String> {
        loop {
            if self.plain_pos < self.plain.len() {
                let n = buf.len().min(self.plain.len() - self.plain_pos);
                buf[..n].copy_from_slice(&self.plain[self.plain_pos..self.plain_pos + n]);
                self.plain_pos += n;
                if self.plain_pos == self.plain.len() {
                    self.plain.clear();
                    self.plain_pos = 0;
                }
                return Ok(n);
            }
            match self.process(None)? {
                Progress::Closed => return Ok(0),
                Progress::Idle | Progress::NeedBytes => {
                    if self.read_more()? == 0 {
                        return Ok(0);
                    }
                }
                Progress::Again | Progress::Sent => {}
            }
        }
    }
}
