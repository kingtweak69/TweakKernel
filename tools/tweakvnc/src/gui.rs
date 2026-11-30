//! The Windows window: shows the remote screen, forwards keyboard and
//! mouse, and types the clipboard on Ctrl+Shift+V.

use crate::config::Config;
use crate::prompt;
use crate::rfb::{us_key, Conn};
use minifb::{Key, KeyRepeat, Menu, MouseButton, MouseMode, ScaleMode, Window, WindowOptions};
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::Arc;
use std::time::Duration;

const MENU_PASTE: usize = 1;
const MENU_CAD: usize = 2;
const MENU_SLOWER: usize = 3;
const MENU_FASTER: usize = 4;
const MENU_TERMINAL: usize = 5;

pub fn run(args: &[String]) {
    println!(
        "TweakVNC {} - Ctrl+Shift+V types your clipboard into the remote screen.\n",
        env!("CARGO_PKG_VERSION")
    );
    let mut cfg = Config::load();
    let mut host = args.first().cloned().unwrap_or_default();
    if host.is_empty() {
        host = if cfg.host.is_empty() {
            prompt("Server (IP:port from your VNC details): ")
        } else {
            let h = prompt(&format!(
                "Server [{}] (Enter to use it, or type another): ",
                cfg.host
            ));
            if h.trim().is_empty() {
                cfg.host.clone()
            } else {
                h
            }
        };
    }
    let mut host = host.trim().to_string();
    if !host.contains(':') {
        host += ":5900";
    }
    if host != cfg.host {
        cfg.password.clear();
    }
    cfg.host = host.clone();

    loop {
        println!("Connecting to {host}...");
        let mut asked = false;
        let saved = cfg.password.clone();
        let mut pw = || {
            if !saved.is_empty() {
                return saved.clone();
            }
            asked = true;
            prompt("VNC password: ")
        };
        match Conn::connect(&host, &mut pw) {
            Ok((conn, used)) => {
                if let Some(p) = used {
                    cfg.password = p;
                }
                cfg.save();
                println!("Connected. In the window:");
                println!("  Ctrl+Shift+V   type the clipboard (menu: Tweak > Paste as typing)");
                println!(
                    "  Ctrl+Shift+T   open a Terminal on TweakOS (sends Ctrl+Alt+T)\n  Tweak menu     Ctrl+Alt+Del, typing slower/faster if letters get lost\n"
                );
                window(conn.clone(), &mut cfg);
                let e = conn.error.lock().unwrap().clone();
                if !conn.closed.load(Ordering::SeqCst) {
                    return; // the window was closed
                }
                println!(
                    "Disconnected: {}",
                    e.unwrap_or_else(|| "connection closed".into())
                );
            }
            Err(e) => {
                println!("Couldn't connect: {e}");
                if e.to_string().contains("authentication") {
                    cfg.password.clear();
                    if !asked {
                        continue; // the saved one was wrong: ask
                    }
                }
            }
        }
        let a = prompt("Press Enter to try again (or type q to quit): ");
        if a.trim().eq_ignore_ascii_case("q") {
            return;
        }
    }
}

fn window(conn: Arc<Conn>, cfg: &mut Config) {
    let (w, h) = {
        let f = conn.frame.lock().unwrap();
        (f.w, f.h)
    };
    let title = format!("TweakVNC - {} - {}", cfg.host, conn.name);
    let mut win = match Window::new(
        &title,
        w,
        h,
        WindowOptions {
            resize: true,
            scale_mode: ScaleMode::AspectRatioStretch,
            ..WindowOptions::default()
        },
    ) {
        Ok(w) => w,
        Err(e) => {
            println!("Couldn't open a window: {e}");
            return;
        }
    };
    win.set_target_fps(60);
    let mut menu = Menu::new("Tweak").unwrap();
    menu.add_item("Paste as typing\tCtrl+Shift+V", MENU_PASTE)
        .build();
    menu.add_item("Open Terminal (sends Ctrl+Alt+T)\tCtrl+Shift+T", MENU_TERMINAL)
        .build();
    menu.add_item("Send Ctrl+Alt+Del", MENU_CAD).build();
    menu.add_separator();
    menu.add_item("Typing slower (if letters get lost)", MENU_SLOWER)
        .build();
    menu.add_item("Typing faster", MENU_FASTER).build();
    win.add_menu(&menu);

    let typed = Arc::new(AtomicUsize::new(0));
    let total = Arc::new(AtomicUsize::new(0));
    let delay_ms = Arc::new(AtomicU64::new(cfg.delay().as_millis() as u64));
    let mut buf: Vec<u32> = Vec::new();
    let (mut bw, mut bh, mut serial) = (w, h, u64::MAX);
    let mut buttons = 0u8;
    let mut last_pos = (u16::MAX, u16::MAX);
    let mut shown_title = String::new();
    let mut held: Vec<Key> = Vec::new();
    let mut swallowed = false;

    while win.is_open() && !conn.closed.load(Ordering::SeqCst) {
        // Screen.
        {
            let f = conn.frame.lock().unwrap();
            if f.serial != serial {
                serial = f.serial;
                bw = f.w;
                bh = f.h;
                buf.clear();
                buf.extend_from_slice(&f.px);
            }
        }
        if win.update_with_buffer(&buf, bw, bh).is_err() {
            break;
        }

        // Menu.
        let mut paste = false;
        let mut terminal = false;
        if let Some(id) = win.is_menu_pressed() {
            match id {
                MENU_PASTE => paste = true,
                MENU_TERMINAL => terminal = true,
                MENU_CAD => {
                    for (sym, xt) in [(0xffe3, 0x1d), (0xffe9, 0x38), (0xffff, 0xd3)] {
                        conn.key(true, sym, xt);
                    }
                    for (sym, xt) in [(0xffff, 0xd3), (0xffe9, 0x38), (0xffe3, 0x1d)] {
                        conn.key(false, sym, xt);
                    }
                }
                MENU_SLOWER | MENU_FASTER => {
                    let d = delay_ms.load(Ordering::SeqCst);
                    let d = if id == MENU_SLOWER {
                        (d * 2).min(200)
                    } else {
                        (d / 2).max(2)
                    };
                    delay_ms.store(d, Ordering::SeqCst);
                    cfg.delay_ms = Some(d);
                    cfg.save();
                    println!("Typing speed: {d} ms between key events");
                }
                _ => {}
            }
        }

        // Keyboard.
        let ctrl = win.is_key_down(Key::LeftCtrl) || win.is_key_down(Key::RightCtrl);
        let shift = win.is_key_down(Key::LeftShift) || win.is_key_down(Key::RightShift);
        // Modifiers go first when pressed in the same frame as other keys,
        // and last when released.
        let is_mod = |k: &Key| {
            matches!(
                k,
                Key::LeftShift
                    | Key::RightShift
                    | Key::LeftCtrl
                    | Key::RightCtrl
                    | Key::LeftAlt
                    | Key::RightAlt
                    | Key::LeftSuper
                    | Key::RightSuper
            )
        };
        let mut pressed = win.get_keys_pressed(KeyRepeat::Yes);
        pressed.sort_by_key(|k| !is_mod(k));
        let mut released = win.get_keys_released();
        released.sort_by_key(is_mod);
        for k in pressed {
            if k == Key::V && ctrl && shift {
                paste = true;
                swallowed = true;
                continue;
            }
            if k == Key::T && ctrl && shift {
                terminal = true;
                swallowed = true;
                continue;
            }
            if let Some((sym, xt)) = key_map(k, shift) {
                conn.key(true, sym, xt);
                if !held.contains(&k) {
                    held.push(k);
                }
            }
        }
        for k in released {
            if (k == Key::V || k == Key::T) && swallowed {
                swallowed = false;
                continue;
            }
            if let Some((sym, xt)) = key_map(k, shift) {
                // A tap shorter than a frame shows up only as a release.
                if !held.contains(&k) {
                    conn.key(true, sym, xt);
                }
                conn.key(false, sym, xt);
                held.retain(|&h| h != k);
            }
        }

        if terminal {
            // TweakDesktop opens a Terminal on Ctrl+Alt+T, which Windows and
            // other viewers may keep for themselves. Let go of Ctrl and
            // Shift on the remote side, then press the combination.
            for (sym, xt) in [(0xffe3, 0x1d), (0xffe4, 0x9d), (0xffe1, 0x2a), (0xffe2, 0x36)] {
                conn.key(false, sym, xt);
            }
            for (sym, xt) in [(0xffe3, 0x1d), (0xffe9, 0x38), (0x74, 0x14)] {
                conn.key(true, sym, xt);
            }
            for (sym, xt) in [(0x74, 0x14), (0xffe9, 0x38), (0xffe3, 0x1d)] {
                conn.key(false, sym, xt);
            }
        }

        if paste && typed.load(Ordering::SeqCst) == total.load(Ordering::SeqCst) {
            // Let go of Ctrl and Shift on the remote side first.
            for (sym, xt) in [
                (0xffe3, 0x1d),
                (0xffe4, 0x9d),
                (0xffe1, 0x2a),
                (0xffe2, 0x36),
            ] {
                conn.key(false, sym, xt);
            }
            match arboard::Clipboard::new().and_then(|mut c| c.get_text()) {
                Ok(text) => {
                    let (c, t, d) = (conn.clone(), typed.clone(), total.clone());
                    let delay = Duration::from_millis(delay_ms.load(Ordering::SeqCst));
                    t.store(0, Ordering::SeqCst);
                    d.store(
                        text.chars().filter(|&c| c != '\r').count(),
                        Ordering::SeqCst,
                    );
                    std::thread::spawn(move || {
                        std::thread::sleep(Duration::from_millis(150));
                        let skipped =
                            c.type_text(&text, delay, &mut |i, _| t.store(i, Ordering::SeqCst));
                        t.store(d.load(Ordering::SeqCst), Ordering::SeqCst);
                        if skipped > 0 {
                            println!("Skipped {skipped} characters that aren't on a US keyboard.");
                        }
                    });
                }
                Err(_) => println!("The clipboard has no text to type."),
            }
        }

        // Mouse.
        if let (Some((mx, my)), (ww, wh)) =
            (win.get_unscaled_mouse_pos(MouseMode::Clamp), win.get_size())
        {
            let s = (ww as f32 / bw as f32).min(wh as f32 / bh as f32);
            let ox = (ww as f32 - bw as f32 * s) / 2.0;
            let oy = (wh as f32 - bh as f32 * s) / 2.0;
            let x = ((mx - ox) / s).clamp(0.0, bw as f32 - 1.0) as u16;
            let y = ((my - oy) / s).clamp(0.0, bh as f32 - 1.0) as u16;
            let mut b = 0u8;
            if win.get_mouse_down(MouseButton::Left) {
                b |= 1;
            }
            if win.get_mouse_down(MouseButton::Middle) {
                b |= 2;
            }
            if win.get_mouse_down(MouseButton::Right) {
                b |= 4;
            }
            if (x, y) != last_pos || b != buttons {
                conn.pointer(b, x, y);
                last_pos = (x, y);
                buttons = b;
            }
            if let Some((_, dy)) = win.get_scroll_wheel() {
                let wheel = if dy > 0.0 {
                    8
                } else if dy < 0.0 {
                    16
                } else {
                    0
                };
                if wheel != 0 {
                    conn.pointer(b | wheel, x, y);
                    conn.pointer(b, x, y);
                }
            }
        }

        // Title.
        let (t, d) = (typed.load(Ordering::SeqCst), total.load(Ordering::SeqCst));
        let want = if t < d {
            format!("{title} - typing {t}/{d}")
        } else {
            title.clone()
        };
        if want != shown_title {
            win.set_title(&want);
            shown_title = want;
        }
    }
}

/// A key on the keyboard -> (keysym, XT scancode as QEMU numbers it:
/// 0xE0-prefixed keys have 0x80 added).
fn key_map(k: Key, shift: bool) -> Option<(u32, u16)> {
    let ch = |c: char| {
        let c = if shift { c.to_ascii_uppercase() } else { c };
        us_key(c).map(|(xt, _, _)| (c as u32, xt))
    };
    let shifted = |plain: char, sh: char| {
        let (xt, _, _) = us_key(plain)?;
        Some((if shift { sh } else { plain } as u32, xt))
    };
    use Key::*;
    Some(match k {
        A => return ch('a'),
        B => return ch('b'),
        C => return ch('c'),
        D => return ch('d'),
        E => return ch('e'),
        F => return ch('f'),
        G => return ch('g'),
        H => return ch('h'),
        I => return ch('i'),
        J => return ch('j'),
        K => return ch('k'),
        L => return ch('l'),
        M => return ch('m'),
        N => return ch('n'),
        O => return ch('o'),
        P => return ch('p'),
        Q => return ch('q'),
        R => return ch('r'),
        S => return ch('s'),
        T => return ch('t'),
        U => return ch('u'),
        V => return ch('v'),
        W => return ch('w'),
        X => return ch('x'),
        Y => return ch('y'),
        Z => return ch('z'),
        Key0 => return shifted('0', ')'),
        Key1 => return shifted('1', '!'),
        Key2 => return shifted('2', '@'),
        Key3 => return shifted('3', '#'),
        Key4 => return shifted('4', '$'),
        Key5 => return shifted('5', '%'),
        Key6 => return shifted('6', '^'),
        Key7 => return shifted('7', '&'),
        Key8 => return shifted('8', '*'),
        Key9 => return shifted('9', '('),
        Minus => return shifted('-', '_'),
        Equal => return shifted('=', '+'),
        LeftBracket => return shifted('[', '{'),
        RightBracket => return shifted(']', '}'),
        Semicolon => return shifted(';', ':'),
        Apostrophe => return shifted('\'', '"'),
        Backquote => return shifted('`', '~'),
        Backslash => return shifted('\\', '|'),
        Comma => return shifted(',', '<'),
        Period => return shifted('.', '>'),
        Slash => return shifted('/', '?'),
        Space => (0x20, 0x39),
        Enter => (0xff0d, 0x1c),
        Tab => (0xff09, 0x0f),
        Backspace => (0xff08, 0x0e),
        Escape => (0xff1b, 0x01),
        F1 => (0xffbe, 0x3b),
        F2 => (0xffbf, 0x3c),
        F3 => (0xffc0, 0x3d),
        F4 => (0xffc1, 0x3e),
        F5 => (0xffc2, 0x3f),
        F6 => (0xffc3, 0x40),
        F7 => (0xffc4, 0x41),
        F8 => (0xffc5, 0x42),
        F9 => (0xffc6, 0x43),
        F10 => (0xffc7, 0x44),
        F11 => (0xffc8, 0x57),
        F12 => (0xffc9, 0x58),
        LeftShift => (0xffe1, 0x2a),
        RightShift => (0xffe2, 0x36),
        LeftCtrl => (0xffe3, 0x1d),
        RightCtrl => (0xffe4, 0x9d),
        LeftAlt => (0xffe9, 0x38),
        RightAlt => (0xffea, 0xb8),
        LeftSuper => (0xffeb, 0xdb),
        RightSuper => (0xffec, 0xdc),
        Menu => (0xff67, 0xdd),
        CapsLock => (0xffe5, 0x3a),
        NumLock => (0xff7f, 0x45),
        ScrollLock => (0xff14, 0x46),
        Up => (0xff52, 0xc8),
        Down => (0xff54, 0xd0),
        Left => (0xff51, 0xcb),
        Right => (0xff53, 0xcd),
        Home => (0xff50, 0xc7),
        End => (0xff57, 0xcf),
        PageUp => (0xff55, 0xc9),
        PageDown => (0xff56, 0xd1),
        Insert => (0xff63, 0xd2),
        Delete => (0xffff, 0xd3),
        Pause => (0xff13, 0xc5),
        NumPad0 => (0xffb0, 0x52),
        NumPad1 => (0xffb1, 0x4f),
        NumPad2 => (0xffb2, 0x50),
        NumPad3 => (0xffb3, 0x51),
        NumPad4 => (0xffb4, 0x4b),
        NumPad5 => (0xffb5, 0x4c),
        NumPad6 => (0xffb6, 0x4d),
        NumPad7 => (0xffb7, 0x47),
        NumPad8 => (0xffb8, 0x48),
        NumPad9 => (0xffb9, 0x49),
        NumPadDot => (0xffae, 0x53),
        NumPadSlash => (0xffaf, 0xb5),
        NumPadAsterisk => (0xffaa, 0x37),
        NumPadMinus => (0xffad, 0x4a),
        NumPadPlus => (0xffab, 0x4e),
        NumPadEnter => (0xff8d, 0x9c),
        _ => return None,
    })
}
