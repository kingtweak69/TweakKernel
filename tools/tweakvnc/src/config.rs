//! Remembers the last server, password and typing speed in
//! %APPDATA%\TweakVNC\config.txt.
#![allow(dead_code)]

use std::path::PathBuf;
use std::time::Duration;

pub const DEFAULT_DELAY: Duration = Duration::from_millis(12);

#[derive(Default, Clone)]
pub struct Config {
    pub host: String,
    pub password: String,
    pub delay_ms: Option<u64>,
}

fn path() -> Option<PathBuf> {
    let base = std::env::var_os("APPDATA").or_else(|| std::env::var_os("HOME"))?;
    Some(PathBuf::from(base).join("TweakVNC").join("config.txt"))
}

impl Config {
    pub fn load() -> Config {
        let mut c = Config::default();
        let Some(text) = path().and_then(|p| std::fs::read_to_string(p).ok()) else {
            return c;
        };
        for line in text.lines() {
            if let Some((k, v)) = line.split_once('=') {
                match k.trim() {
                    "host" => c.host = v.trim().to_string(),
                    "password" => c.password = v.to_string(),
                    "delay_ms" => c.delay_ms = v.trim().parse().ok(),
                    _ => {}
                }
            }
        }
        c
    }

    pub fn save(&self) {
        let Some(p) = path() else { return };
        let _ = std::fs::create_dir_all(p.parent().unwrap());
        let mut s = format!("host={}\npassword={}\n", self.host, self.password);
        if let Some(d) = self.delay_ms {
            s += &format!("delay_ms={d}\n");
        }
        let _ = std::fs::write(p, s);
    }

    pub fn delay(&self) -> Duration {
        self.delay_ms
            .map(Duration::from_millis)
            .unwrap_or(DEFAULT_DELAY)
    }
}
