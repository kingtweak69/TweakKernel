//! URLs and HTTP/1.x responses, parsed as bytes arrive (pure: no I/O), so a
//! download streams to disk instead of piling up in memory.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

#[derive(Debug, Clone, PartialEq)]
pub struct Url {
    pub https: bool,
    pub host: String,
    pub port: u16,
    pub path: String,
}

impl Url {
    /// `http://host[:port][/path]`, `https://...`, or a bare `host[:port][/path]` (http).
    pub fn parse(s: &str) -> Result<Url, String> {
        let (https, rest) = if let Some(r) = s.strip_prefix("https://") {
            (true, r)
        } else if let Some(r) = s.strip_prefix("http://") {
            (false, r)
        } else if s.contains("://") {
            return Err(format!("unsupported URL scheme: {}", s));
        } else {
            (false, s)
        };
        let (hostport, path) = match rest.find('/') {
            Some(i) => (&rest[..i], &rest[i..]),
            None => (rest, "/"),
        };
        let (host, port) = match hostport.rsplit_once(':') {
            Some((h, p)) => (
                h,
                p.parse::<u16>().map_err(|_| format!("bad port in {}", s))?,
            ),
            None => (hostport, if https { 443 } else { 80 }),
        };
        if host.is_empty() {
            return Err(format!("no host in {}", s));
        }
        Ok(Url {
            https,
            host: host.to_string(),
            port,
            path: path.to_string(),
        })
    }

    /// A redirect target, absolute or relative to this URL.
    pub fn join(&self, location: &str) -> Result<Url, String> {
        if location.starts_with("http://") || location.starts_with("https://") {
            return Url::parse(location);
        }
        let mut u = self.clone();
        if location.starts_with('/') {
            u.path = location.to_string();
        } else {
            let dir = &self.path[..self.path.rfind('/').map(|i| i + 1).unwrap_or(1)];
            u.path = format!("{}{}", dir, location);
        }
        Ok(u)
    }

    pub fn request(&self) -> Vec<u8> {
        let default = if self.https { 443 } else { 80 };
        let host = if self.port == default {
            self.host.clone()
        } else {
            format!("{}:{}", self.host, self.port)
        };
        format!(
            "GET {} HTTP/1.1\r\nHost: {}\r\nUser-Agent: TweakOS-net/0.19\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n\r\n",
            self.path, host
        )
        .into_bytes()
    }
}

#[derive(Debug, Default)]
pub struct Head {
    pub status: u16,
    pub status_line: String,
    pub location: Option<String>,
    pub content_length: Option<u64>,
    pub chunked: bool,
    pub content_type: Option<String>,
}

#[derive(Debug, PartialEq)]
enum Chunk {
    Size,
    Data(u64),
    DataEnd,
    Trailer,
    Done,
}

/// Feed the response bytes as they come; body bytes go to the sink.
pub struct Response {
    head_buf: Vec<u8>,
    pub head: Option<Head>,
    chunk: Chunk,
    line: Vec<u8>,
    pub body_bytes: u64,
}

impl Response {
    pub fn new() -> Response {
        Response {
            head_buf: Vec::new(),
            head: None,
            chunk: Chunk::Size,
            line: Vec::new(),
            body_bytes: 0,
        }
    }

    /// True once the body is complete (by length or the last chunk);
    /// otherwise the body ends when the connection closes.
    pub fn complete(&self) -> bool {
        match &self.head {
            Some(h) if h.chunked => self.chunk == Chunk::Done,
            Some(Head {
                content_length: Some(n),
                ..
            }) => self.body_bytes >= *n,
            _ => false,
        }
    }

    pub fn feed(
        &mut self,
        data: &[u8],
        sink: &mut dyn FnMut(&[u8]) -> Result<(), String>,
    ) -> Result<(), String> {
        if self.head.is_none() {
            self.head_buf.extend_from_slice(data);
            let Some(end) = self.head_buf.windows(4).position(|w| w == b"\r\n\r\n") else {
                if self.head_buf.len() > 65536 {
                    return Err("HTTP headers too large".into());
                }
                return Ok(());
            };
            let text = String::from_utf8_lossy(&self.head_buf[..end]).into_owned();
            let rest = self.head_buf[end + 4..].to_vec();
            self.head = Some(parse_head(&text)?);
            self.head_buf.clear();
            return self.body(&rest, sink);
        }
        self.body(data, sink)
    }

    fn body(
        &mut self,
        mut data: &[u8],
        sink: &mut dyn FnMut(&[u8]) -> Result<(), String>,
    ) -> Result<(), String> {
        let chunked = self.head.as_ref().map(|h| h.chunked).unwrap_or(false);
        if !chunked {
            let take = match self.head.as_ref().and_then(|h| h.content_length) {
                Some(n) => (n.saturating_sub(self.body_bytes) as usize).min(data.len()),
                None => data.len(),
            };
            self.body_bytes += take as u64;
            return if take > 0 {
                sink(&data[..take])
            } else {
                Ok(())
            };
        }
        while !data.is_empty() {
            match self.chunk {
                Chunk::Size | Chunk::DataEnd | Chunk::Trailer => {
                    let nl = data.iter().position(|&b| b == b'\n');
                    let (part, more) = match nl {
                        Some(i) => (&data[..=i], &data[i + 1..]),
                        None => (data, &[][..]),
                    };
                    self.line.extend_from_slice(part);
                    data = more;
                    if nl.is_none() {
                        break;
                    }
                    let line = String::from_utf8_lossy(&self.line).trim().to_string();
                    self.line.clear();
                    self.chunk = match self.chunk {
                        Chunk::Size => {
                            let hex = line.split(';').next().unwrap_or("").trim();
                            let n = u64::from_str_radix(hex, 16)
                                .map_err(|_| format!("bad chunk size {:?}", hex))?;
                            if n == 0 {
                                Chunk::Trailer
                            } else {
                                Chunk::Data(n)
                            }
                        }
                        Chunk::DataEnd => Chunk::Size,
                        _ => {
                            if line.is_empty() {
                                Chunk::Done
                            } else {
                                Chunk::Trailer
                            }
                        }
                    };
                }
                Chunk::Data(n) => {
                    let take = (n as usize).min(data.len());
                    sink(&data[..take])?;
                    self.body_bytes += take as u64;
                    data = &data[take..];
                    self.chunk = if take as u64 == n {
                        Chunk::DataEnd
                    } else {
                        Chunk::Data(n - take as u64)
                    };
                }
                Chunk::Done => break,
            }
        }
        Ok(())
    }
}

fn parse_head(text: &str) -> Result<Head, String> {
    let mut lines = text.split("\r\n");
    let status_line = lines.next().unwrap_or("").to_string();
    let mut parts = status_line.splitn(3, ' ');
    let proto = parts.next().unwrap_or("");
    if !proto.starts_with("HTTP/") {
        return Err(format!("not an HTTP response: {:?}", status_line));
    }
    let status = parts
        .next()
        .and_then(|s| s.parse().ok())
        .ok_or("no HTTP status")?;
    let mut h = Head {
        status,
        status_line,
        ..Head::default()
    };
    for l in lines {
        let Some((k, v)) = l.split_once(':') else {
            continue;
        };
        let v = v.trim();
        match k.trim().to_ascii_lowercase().as_str() {
            "location" => h.location = Some(v.to_string()),
            "content-length" => h.content_length = v.parse().ok(),
            "transfer-encoding" => h.chunked = v.to_ascii_lowercase().contains("chunked"),
            "content-type" => h.content_type = Some(v.to_string()),
            _ => {}
        }
    }
    Ok(h)
}
