//! audio: sound on TweakOS. The service that owns the sound chip, and the
//! commands to use and check it.

#![no_std]
#![no_main]

extern crate alloc;

mod hda;
mod service;
mod wav;

use alloc::string::String;
use alloc::vec::Vec;
use tweak_rt::audio::*;
use tweak_rt::shm::Shared;
use tweak_rt::{fs, print, println, time};

const USAGE: &str = "usage: audio                      the devices and the volume
       audio play FILE.wav
       audio record FILE.wav [SECONDS]
       audio tone [HZ] [SECONDS]
       audio volume 0-100 | mute | unmute
       audio codec                the sound chip's wiring, for finding faults
       audio stop                 end the audio service (it starts when needed)";

/// cos(x) for 0 <= x <= pi.
fn cos(x: f64) -> f64 {
    let (mut t, mut s) = (1.0, 1.0);
    for k in 1..16 {
        t *= -x * x / ((2 * k - 1) as f64 * (2 * k) as f64);
        s += t;
    }
    s
}

/// Plays all of `f`; the frames that came too late.
fn play(c: &Client, f: &[[i32; 2]]) -> Result<u32, String> {
    let s = c.stream(PLAY)?;
    let mut at = s.write(f);
    s.run(true);
    while at < f.len() {
        time::sleep_ticks(2);
        at += s.write(&f[at..]);
    }
    let late = s.get(S_LATE);
    while s.queued() > 0 {
        time::sleep_ticks(1);
    }
    // What the mixer already took is still on its way to the speaker.
    time::sleep_ticks(c.get(H_OUT_DELAY) as u64 * time::HZ / RATE as u64 + 2);
    Ok(late)
}

fn heard(c: &Client) {
    if c.get(H_OUT) == 0 {
        println!(
            "audio: nobody can hear it: {}",
            name_at(c.base(), H_OUT_NAME)
        );
    } else if c.get(H_MUTE) != 0 || c.get(H_VOLUME) == 0 {
        println!("audio: the sound is muted (audio unmute, audio volume 70)");
    }
}

fn status(c: &Client) {
    match c.get(H_OUT) {
        0 => println!("audio: no output: {}", name_at(c.base(), H_OUT_NAME)),
        _ => println!(
            "audio: output {}{}",
            name_at(c.base(), H_OUT_NAME),
            if c.get(H_JACK) != 0 {
                ", headphones plugged in"
            } else {
                ""
            }
        ),
    }
    match c.get(H_IN) {
        0 => println!("audio: no input"),
        _ => println!("audio: input {}", name_at(c.base(), H_IN_NAME)),
    }
    println!(
        "audio: volume {}{}",
        c.get(H_VOLUME),
        if c.get(H_MUTE) != 0 { ", muted" } else { "" }
    );
    println!(
        "audio: the mixer was late {} times, at most {} ms between passes",
        c.get(H_DRY),
        c.get(H_LONGEST) * 1000 / RATE
    );
    for i in 0..SLOTS {
        let g =
            |off| field(slot_base(c.base(), i), off).load(core::sync::atomic::Ordering::Acquire);
        if g(S_STATE) == OPEN {
            println!(
                "audio: process {} {}, {} frames late, level {}%",
                g(S_OWNER),
                match (g(S_KIND), g(S_RUN)) {
                    (_, 0) => "paused",
                    (PLAY, _) => "playing",
                    _ => "recording",
                },
                g(S_LATE),
                g(S_PEAK) as u64 * 100 / 65536
            );
        }
    }
}

fn run(args: &[&str]) -> Result<(), String> {
    let c = Client::open()?;
    let num = |i: usize, or: u32| match args.get(i) {
        None => Ok(or),
        Some(v) => v.parse::<u32>().map_err(|_| String::from(USAGE)),
    };
    match args {
        [] => status(&c),
        ["play", file] => {
            let data = fs::File::open(file)
                .and_then(|f| f.read_all())
                .map_err(|e| alloc::format!("{}: {}", file, e.as_str()))?;
            let f = wav::parse(&data)?;
            println!("audio: playing {} ({} s)", file, f.len() as u32 / RATE);
            heard(&c);
            let late = play(&c, &f)?;
            println!("audio: done, {} frames late", late);
        }
        ["record", file] | ["record", file, _] => {
            let secs = num(2, 5)?.clamp(1, 600);
            if c.get(H_IN) == 0 {
                return Err("no microphone or line input".into());
            }
            println!(
                "audio: recording {} s from {}",
                secs,
                name_at(c.base(), H_IN_NAME)
            );
            let s = c.stream(RECORD)?;
            s.run(true);
            let want = (secs * RATE) as usize;
            let mut all: Vec<[i32; 2]> = Vec::with_capacity(want);
            let mut buf = alloc::vec![[0i32; 2]; 4096];
            let start = time::ticks();
            while all.len() < want {
                let n = s.read(&mut buf);
                all.extend_from_slice(&buf[..n.min(want - all.len())]);
                if n == 0 {
                    if time::ticks() > start + (secs as u64 + 5) * time::HZ {
                        return Err("the input gives no sound data".into());
                    }
                    time::sleep_ticks(1);
                }
            }
            let took = (time::ticks() - start) * 1000 / time::HZ;
            let peak = all
                .iter()
                .flatten()
                .map(|v| v.unsigned_abs())
                .max()
                .unwrap_or(0);
            let mut out = fs::File::create(file).map_err(|e| String::from(e.as_str()))?;
            out.write_at(&wav::make(&all), 0)
                .map_err(|e| String::from(e.as_str()))?;
            println!(
                "audio: saved {}: {} frames in {} ms, loudest {}%, {} frames lost",
                file,
                all.len(),
                took,
                peak as u64 * 100 >> 23,
                s.get(S_LATE)
            );
        }
        ["tone"] | ["tone", _] | ["tone", _, _] => {
            let (hz, secs) = (num(1, 440)?.clamp(20, 20000), num(2, 2)?.clamp(1, 60));
            // y[n] = 2 cos(w) y[n-1] - y[n-2], in Q30, at a quarter volume.
            let w = 2.0 * core::f64::consts::PI * hz as f64 / RATE as f64;
            let one = (1u64 << 30) as f64;
            let k = (2.0 * cos(w) * one) as i64;
            let sin = cos(core::f64::consts::FRAC_PI_2 - w);
            let (mut y0, mut y1) = (0i64, (sin * one) as i64);
            let n = (secs * RATE) as usize;
            let mut f = Vec::with_capacity(n);
            for i in 0..n {
                // Faded in and out over 10 ms, so it does not click.
                let edge = i.min(n - 1 - i).min(480) as i64;
                let v = ((y0 >> 9) * edge / 480) as i32;
                f.push([v, v]);
                (y0, y1) = (y1, ((k * y1 + (1 << 29)) >> 30) - y0);
            }
            println!("audio: {} Hz for {} s", hz, secs);
            heard(&c);
            let late = play(&c, &f)?;
            println!("audio: done, {} frames late", late);
        }
        ["volume", _] => {
            c.set(H_VOLUME, num(1, 0)?.min(100));
            c.set(H_MUTE, 0);
            println!("audio: volume {}", c.get(H_VOLUME));
        }
        ["mute"] => c.set(H_MUTE, 1),
        ["unmute"] => c.set(H_MUTE, 0),
        ["codec"] => {
            let s = Shared::open(service::CODEC, service::CODEC_SIZE)
                .map_err(|e| String::from(e.as_str()))?;
            let b = unsafe { core::slice::from_raw_parts(s.ptr(), service::CODEC_SIZE) };
            let n = b.iter().position(|&x| x == 0).unwrap_or(0);
            print!("{}", String::from_utf8_lossy(&b[..n]));
            if n == 0 {
                println!("audio: no codec: {}", name_at(c.base(), H_OUT_NAME));
            }
        }
        _ => return Err(USAGE.into()),
    }
    Ok(())
}

fn main() -> i32 {
    let args: Vec<&str> = tweak_rt::start::args().skip(1).collect();
    let r = match args[..] {
        ["service"] => return service::run(),
        ["stop"] => match Shared::open(NAME, SIZE) {
            Ok(s) => {
                field(s.ptr(), H_QUIT).store(1, core::sync::atomic::Ordering::Release);
                Ok(())
            }
            Err(_) => Err("the audio service is not running".into()),
        },
        _ => run(&args),
    };
    match r {
        Ok(()) => 0,
        Err(e) if e.starts_with("usage") => {
            println!("{}", e);
            2
        }
        Err(e) => {
            println!("audio: {}", e);
            1
        }
    }
}

tweak_rt::entry!(main);
