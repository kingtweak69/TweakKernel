//! The remote link: the network service polls a private GitHub repository
//! for commands, runs them in TweakShell and uploads the output, so the
//! machine can be driven (and its programs updated) from elsewhere.
//!
//!   cmd/next.txt     "<id>\n<command line>\n..."  (written by the controller)
//!   out/<id>.txt     the output and exit status   (written by this machine)
//!
//! Lines starting with `@` are built in:
//!   @fetch <repo path> <file>   download a file from the repository (an
//!                               update: written beside, then renamed over)
//!
//! Set up with `net remote --token TOKEN [--repo OWNER/NAME]`, or
//! `net remote --token-url URL` (a file holding just the token); the token
//! (a fine-grained GitHub token for that one repository, Contents read and
//! write) is kept in /TweakOS/Config/remote.conf. `net remote off` stops it.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use tweak_rt::pipe;
use tweak_rt::process::{Child, Command};
use tweak_rt::{fs, println, time};

pub const CONF: &str = "/TweakOS/Config/remote.conf";
const LAST: &str = "/TweakOS/Config/remote.last";
const DEFAULT_REPO: &str = "kingtweak69/TweakOS-remote";
const POLL_TICKS: u64 = 500; // 5 s
const JOB_TICKS: u64 = 90_000; // 15 minutes (Chromium-based programs take minutes to start)
const OUT_MAX: usize = 400 * 1024;
/// 0.21.1 chat: `say` (tsh) leaves a message in OUTBOX; the link uploads
/// it as chat/in/NAME, moves it to SENT, and once chat/out/NAME appears in
/// the repository saves the answer in INBOX for `say` and `inbox` to show.
const CHAT_OUTBOX: &str = "/TweakOS/Chat/outbox";
const CHAT_SENT: &str = "/TweakOS/Chat/sent";
const CHAT_INBOX: &str = "/TweakOS/Chat/inbox";

pub struct Config {
    pub repo: String,
    pub token: String,
    /// The API server (api.github.com:443; the QEMU test uses its own).
    pub api_host: String,
    pub api_port: u16,
    /// Extra CA certificates (PEM file), for the QEMU test's server.
    pub ca: Option<String>,
}

pub fn load() -> Option<Config> {
    let text = fs::read_to_string(CONF).ok()?;
    let mut repo = String::from(DEFAULT_REPO);
    let mut token = None;
    let (mut api_host, mut api_port) = (String::from("api.github.com"), 443u16);
    let mut ca = None;
    for line in text.lines() {
        if let Some(v) = line.strip_prefix("repo=") {
            repo = v.trim().into();
        } else if let Some(v) = line.strip_prefix("token=") {
            token = Some(String::from(v.trim()));
        } else if let Some(v) = line.strip_prefix("api=") {
            let v = v.trim();
            match v.rsplit_once(':') {
                Some((h, p)) => {
                    api_host = h.into();
                    api_port = p.parse().unwrap_or(443);
                }
                None => api_host = v.into(),
            }
        } else if let Some(v) = line.strip_prefix("ca=") {
            ca = Some(String::from(v.trim()));
        }
    }
    Some(Config {
        repo,
        token: token?,
        api_host,
        api_port,
        ca,
    })
}

/// `net remote --token T [--repo R]` / `net remote off`.
pub fn setup(args: &[&str]) -> Result<(), String> {
    if args.first() == Some(&"off") {
        let _ = fs::remove(CONF);
        println!("net: the remote link is off");
        return Ok(());
    }
    let get = |k: &str| {
        args.iter()
            .position(|a| *a == k)
            .and_then(|i| args.get(i + 1))
            .copied()
    };
    let Some(token) = get("--token") else {
        return match load() {
            Some(c) => {
                println!(
                    "net: the remote link polls {} every 5 s (net remote off stops it)",
                    c.repo
                );
                Ok(())
            }
            None => {
                Err("usage: net remote --token TOKEN | --token-url URL [--repo OWNER/NAME] | net remote off".into())
            }
        };
    };
    let repo = get("--repo").unwrap_or(DEFAULT_REPO);
    let mut text = format!("repo={}\ntoken={}\n", repo, token);
    // For tests: another API server, and its CA.
    if let Some(a) = get("--api") {
        text.push_str(&format!("api={}\n", a));
    }
    if let Some(c) = get("--ca") {
        text.push_str(&format!("ca={}\n", c));
    }
    fs::File::create(CONF)
        .and_then(|mut f| f.write_at(text.as_bytes(), 0))
        .map_err(|e| format!("{}: {}", CONF, e.as_str()))?;
    println!("net: the remote link will poll {}", repo);
    Ok(())
}

// ------------------------------------------------------------ HTTPS

fn b64(data: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut s = String::with_capacity(data.len().div_ceil(3) * 4);
    for c in data.chunks(3) {
        let n = (c[0] as u32) << 16
            | (*c.get(1).unwrap_or(&0) as u32) << 8
            | *c.get(2).unwrap_or(&0) as u32;
        s.push(T[(n >> 18) as usize & 63] as char);
        s.push(T[(n >> 12) as usize & 63] as char);
        s.push(if c.len() > 1 {
            T[(n >> 6) as usize & 63] as char
        } else {
            '='
        });
        s.push(if c.len() > 2 {
            T[n as usize & 63] as char
        } else {
            '='
        });
    }
    s
}

/// One HTTPS request to api.github.com; (status, body). Quiet.
fn api(
    net: &mut crate::Net,
    cfg: &Config,
    method: &str,
    path: &str,
    accept: &str,
    body: &[u8],
) -> Result<(u16, Vec<u8>), String> {
    let host = cfg.api_host.as_str();
    let addr = net.resolve_quiet(host)?;
    let tcp = net.connect(addr, cfg.api_port)?;
    let ca = match &cfg.ca {
        Some(p) => Some(
            fs::File::open(p)
                .and_then(|f| f.read_all())
                .map_err(|e| format!("{}: {}", p, e.as_str()))?,
        ),
        None => None,
    };
    let config = crate::tls::config(ca.as_deref())?;
    let mut t = crate::tls::Tls::connect(config, host, tcp)?;
    let mut req = format!(
        "{} {} HTTP/1.1\r\nHost: {}\r\nUser-Agent: TweakOS-remote\r\nAuthorization: Bearer {}\r\nAccept: {}\r\nX-GitHub-Api-Version: 2022-11-28\r\nConnection: close\r\n",
        method, path, host, cfg.token, accept
    )
    .into_bytes();
    if !body.is_empty() || method == "PUT" {
        req.extend_from_slice(
            format!(
                "Content-Type: application/json\r\nContent-Length: {}\r\n",
                body.len()
            )
            .as_bytes(),
        );
    }
    req.extend_from_slice(b"\r\n");
    req.extend_from_slice(body);
    use crate::Stream;
    t.send_all(&req)?;
    let mut resp = crate::http::Response::new();
    let mut out = Vec::new();
    let mut buf = alloc::vec![0u8; 16384];
    loop {
        let n = t.recv(&mut buf)?;
        if n == 0 {
            break;
        }
        resp.feed(&buf[..n], &mut |b| {
            out.extend_from_slice(b);
            Ok(())
        })?;
        if resp.complete() {
            break;
        }
    }
    let status = resp.head.as_ref().map(|h| h.status).unwrap_or(0);
    Ok((status, out))
}

fn raw_file(net: &mut crate::Net, cfg: &Config, path: &str) -> Result<(u16, Vec<u8>), String> {
    api(
        net,
        cfg,
        "GET",
        &format!("/repos/{}/contents/{}", cfg.repo, path),
        "application/vnd.github.raw",
        &[],
    )
}

fn put_file(
    net: &mut crate::Net,
    cfg: &Config,
    path: &str,
    content: &[u8],
    message: &str,
) -> Result<u16, String> {
    let body = format!(
        "{{\"message\":\"{}\",\"content\":\"{}\"}}",
        message,
        b64(content)
    );
    api(
        net,
        cfg,
        "PUT",
        &format!("/repos/{}/contents/{}", cfg.repo, path),
        "application/vnd.github+json",
        body.as_bytes(),
    )
    .map(|(s, _)| s)
}

// ------------------------------------------------------------ jobs

struct Job {
    id: String,
    child: Child,
    out: pipe::Reader,
    output: Vec<u8>,
    deadline: u64,
}

pub struct Remote {
    cfg: Config,
    next_poll: u64,
    last_id: String,
    job: Option<Job>,
    errors: u32,
    next_chat: u64,
}

impl Remote {
    pub fn new() -> Option<Remote> {
        let cfg = load()?;
        let last_id = fs::read_to_string(LAST)
            .map(|s| String::from(s.trim()))
            .unwrap_or_default();
        println!("net: remote link: polling {}", cfg.repo);
        Some(Remote {
            cfg,
            next_poll: 0,
            last_id,
            job: None,
            errors: 0,
            next_chat: 0,
        })
    }

    /// Called from the service loop: poll for a command, run it, report.
    pub fn tick(&mut self, net: &mut crate::Net) {
        self.chat(net);
        if let Some(job) = &mut self.job {
            let mut buf = [0u8; 4096];
            while let Ok(Some(n)) = pipe::try_read_raw(job.out.0.raw(), &mut buf) {
                if n == 0 {
                    break;
                }
                if job.output.len() < OUT_MAX {
                    job.output.extend_from_slice(&buf[..n]);
                }
            }
            let status = job.child.status().ok().flatten();
            let timed_out = time::ticks() >= job.deadline;
            if status.is_none() && !timed_out {
                return;
            }
            if timed_out && status.is_none() {
                job.output
                    .extend_from_slice(b"\n[remote: killed after 15 minutes]\n");
            }
            // The shell, and anything it started that is still running
            // (a crashed program's helper processes), ends with the job.
            let _ = job.child.kill_tree(1);
            let job = self.job.take().unwrap();
            let code = status
                .map(|s| format!("{}", s.code))
                .unwrap_or_else(|| "killed".into());
            let mut text = job.output;
            text.extend_from_slice(format!("\n[remote: exit {}]\n", code).as_bytes());
            self.finish(net, &job.id, &text);
            return;
        }
        if time::ticks() < self.next_poll {
            return;
        }
        // Back off after failures (bad token, no network): up to a minute.
        self.next_poll = time::ticks() + POLL_TICKS * (1 + self.errors.min(11) as u64);
        let (status, body) = match raw_file(net, &self.cfg, "cmd/next.txt") {
            Ok(r) => r,
            Err(e) => {
                self.errors += 1;
                if self.errors <= 3 {
                    println!("net: remote link: {}", e);
                }
                return;
            }
        };
        if status != 200 {
            self.errors += 1;
            if status != 404 && self.errors <= 3 {
                println!(
                    "net: remote link: GitHub answered {} (check the token)",
                    status
                );
            }
            return;
        }
        self.errors = 0;
        let text = String::from_utf8_lossy(&body).into_owned();
        let mut lines = text.lines();
        let id = String::from(lines.next().unwrap_or("").trim());
        if id.is_empty() || id == self.last_id {
            return;
        }
        let commands: Vec<String> = lines.map(String::from).collect();
        self.start(net, id, commands);
    }

    fn start(&mut self, net: &mut crate::Net, id: String, commands: Vec<String>) {
        // 0.20.2: recorded as run before it runs. A job that restarts the
        // machine (reboot) or crashes it never finishes; recorded only at
        // the end, it ran again at every boot (a reboot loop).
        self.last_id = id.clone();
        let _ = fs::File::create(LAST).and_then(|mut f| f.write_at(id.as_bytes(), 0));
        // Built-ins run here; everything else goes to TweakShell.
        let mut shell = String::new();
        let mut output = Vec::new();
        for c in &commands {
            let c = c.trim();
            if let Some(rest) = c.strip_prefix("@fetch ") {
                let mut w = rest.split_whitespace();
                let r = match (w.next(), w.next()) {
                    (Some(src), Some(dst)) => self.fetch(net, src, dst),
                    _ => Err("usage: @fetch <repo path> <file>".into()),
                };
                output.extend_from_slice(
                    match &r {
                        Ok(s) => format!("@fetch: {}\n", s),
                        Err(e) => format!("@fetch: failed: {}\n", e),
                    }
                    .as_bytes(),
                );
            } else if !c.is_empty() {
                shell.push_str(c);
                shell.push_str("\r\n");
            }
        }
        if shell.is_empty() {
            self.finish(net, &id, &output);
            return;
        }
        shell.push_str("exit\r\n");
        match spawn_shell(&shell) {
            Ok((child, out)) => {
                self.job = Some(Job {
                    id,
                    child,
                    out,
                    output,
                    deadline: time::ticks() + JOB_TICKS,
                });
            }
            Err(e) => {
                output.extend_from_slice(
                    format!("[remote: could not start tsh: {}]\n", e).as_bytes(),
                );
                self.finish(net, &id, &output);
            }
        }
    }

    fn fetch(&self, net: &mut crate::Net, src: &str, dst: &str) -> Result<String, String> {
        let (status, data) = raw_file(net, &self.cfg, src)?;
        if status != 200 {
            return Err(format!("GitHub answered {} for {}", status, src));
        }
        let tmp = format!("{}.new", dst);
        fs::File::create(&tmp)
            .and_then(|mut f| f.write_at(&data, 0))
            .map_err(|e| format!("{}: {}", tmp, e.as_str()))?;
        let _ = fs::remove(dst);
        fs::rename(&tmp, dst).map_err(|e| format!("{}: {}", dst, e.as_str()))?;
        Ok(format!("{} -> {} ({} bytes)", src, dst, data.len()))
    }

    /// Chat messages up, answers down; every poll interval, also while a
    /// job runs.
    fn chat(&mut self, net: &mut crate::Net) {
        if time::ticks() < self.next_chat {
            return;
        }
        self.next_chat = time::ticks() + POLL_TICKS;
        for dir in ["/TweakOS/Chat", CHAT_OUTBOX, CHAT_SENT, CHAT_INBOX] {
            let _ = fs::create_dir(dir);
        }
        if let Ok(list) = fs::read_dir(CHAT_OUTBOX) {
            for e in list.iter().filter(|e| !e.is_dir && e.name.ends_with(".txt")) {
                let local = format!("{}/{}", CHAT_OUTBOX, e.name);
                let Ok(body) = fs::File::open(&local).and_then(|f| f.read_all()) else {
                    continue;
                };
                let path = format!("chat/in/{}", e.name);
                match put_file(net, &self.cfg, &path, &body, &format!("chat {}", e.name)) {
                    Ok(200) | Ok(201) | Ok(422) => {
                        // 422: already there (sent before a restart)
                        let _ = fs::rename(&local, &format!("{}/{}", CHAT_SENT, e.name));
                    }
                    Ok(s) => println!("net: chat: upload of {} answered {}", e.name, s),
                    Err(err) => println!("net: chat: upload of {}: {}", e.name, err),
                }
            }
        }
        if let Ok(list) = fs::read_dir(CHAT_SENT) {
            for e in list.iter().filter(|e| !e.is_dir && e.name.ends_with(".txt")) {
                let path = format!("chat/out/{}", e.name);
                if let Ok((200, body)) = raw_file(net, &self.cfg, &path) {
                    let dst = format!("{}/{}", CHAT_INBOX, e.name);
                    if fs::File::create(&dst).and_then(|mut f| f.write_at(&body, 0)).is_ok() {
                        let _ = fs::remove(&format!("{}/{}", CHAT_SENT, e.name));
                    }
                }
            }
        }
    }

    fn finish(&mut self, net: &mut crate::Net, id: &str, output: &[u8]) {
        let path = format!("out/{}.txt", id);
        match put_file(net, &self.cfg, &path, output, &format!("out {}", id)) {
            Ok(201) | Ok(200) => {}
            Ok(s) => println!("net: remote link: upload of {} answered {}", path, s),
            Err(e) => println!("net: remote link: upload of {}: {}", path, e),
        }
        // Done either way: never run a command twice.
        self.last_id = String::from(id);
        let _ = fs::File::create(LAST).and_then(|mut f| f.write_at(id.as_bytes(), 0));
    }
}

/// `tsh --stdio` with `script` on its stdin; (child, its output).
fn spawn_shell(script: &str) -> Result<(Child, pipe::Reader), String> {
    let (in_rd, in_wr) = pipe::pipe().map_err(|e| format!("pipe: {}", e.as_str()))?;
    let (out_rd, out_wr) = pipe::pipe().map_err(|e| format!("pipe: {}", e.as_str()))?;
    let root = fs::root_volume();
    let path = format!("{}:/TweakOS/System/tsh", root);
    let root_env = format!("TWEAKOS_ROOT={}", root);
    let child = Command::new(&path)
        .arg("--stdio")
        .env("TWEAKOS=native")
        .env(&root_env)
        .handle(0, in_rd.0.raw())
        .handle(1, out_wr.0.raw())
        .handle(2, out_wr.0.raw())
        .spawn()
        .map_err(|e| format!("{}: {}", path, e.as_str()))?;
    drop(in_rd);
    drop(out_wr);
    in_wr
        .write_all(script.as_bytes())
        .map_err(|e| format!("stdin: {}", e.as_str()))?;
    drop(in_wr);
    Ok((child, out_rd))
}
