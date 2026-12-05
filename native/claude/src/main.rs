//! claude: Claude Code on TweakOS Native. Runs Claude Code (cli.js) under
//! Node.js (node.exe) through TweakWin, on this program's own input and
//! output, with the arguments given:
//!
//!   claude setup        first time: downloads Node.js, Claude Code and
//!                       busybox-w32 (its Bash tool's shell) from their
//!                       publishers over the network service
//!   claude --version
//!   claude -p "say hi"
//!
//! Files: /Users/node.exe, /Users/cc/cli.js (Claude Code 2.1.112, the last
//! release that is a Node.js script), /Users/cc/bash.exe, and the cmd.exe
//! stand-in in /Windows/System32 (in the image). Settings for every Windows
//! program (CLAUDE_CODE_GIT_BASH_PATH, the login token) go in
//! /TweakOS/Config/tweakwin.env, NAME=VALUE lines.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::string::String;
use alloc::vec::Vec;
use tweak_rt::process::Command;
use tweak_rt::{fs, println};

const TWEAKWIN: &str = "/TweakOS/System/tweakwin";
const TWEAKWIN_DEV: &str = "/TweakOS/System/tweakwin-dev";
const NODE: &str = "/Users/node.exe";
const CLI: &str = "/Users/cc/cli.js";
const NET: &str = "/TweakOS/System/net";
const NODE_URL: &str = "https://nodejs.org/dist/v22.12.0/win-x64/node.exe";
/// .cjs: Claude Code's package.json in /Users/cc says "type": "module", which
/// would make a .js file an ES module (no require).
const SETUP_JS: &str = "/Users/cc/setup.cjs";
const ENV_FILE: &str = "/TweakOS/Config/tweakwin.env";
const BASH_SETTING: &str = "CLAUDE_CODE_GIT_BASH_PATH=C:\\Users\\cc\\bash.exe";

fn main() -> i32 {
    let mut user: Vec<&str> = tweak_rt::start::args().skip(1).collect();
    if user.first() == Some(&"setup") {
        return setup();
    }
    for need in [NODE, CLI] {
        if fs::stat(need).is_err() {
            println!(
                "claude: {} is missing: run `claude setup` (it needs the network)",
                need
            );
            return 2;
        }
    }
    // Test knobs, first on the line: --tw-debug CATEGORIES (TweakWin's debug
    // output), --node-script FILE (a script instead of Claude Code, through
    // the same console).
    let mut debug: Option<&str> = None;
    let mut script: &str = CLI;
    loop {
        if user.len() >= 2 && user[0] == "--tw-debug" {
            debug = Some(user[1]);
            user.drain(..2);
        } else if user.len() >= 2 && user[0] == "--node-script" {
            script = user[1];
            user.drain(..2);
        } else {
            break;
        }
    }
    node(debug, script, &user)
}

/// Runs `script` under node.exe through TweakWin, on this program's input
/// and output.
fn node(debug: Option<&str>, script: &str, user: &[&str]) -> i32 {
    // A newer TweakWin delivered over the remote link wins.
    let tweakwin = if fs::stat(TWEAKWIN_DEV).is_ok() {
        TWEAKWIN_DEV
    } else {
        TWEAKWIN
    };
    if fs::stat(tweakwin).is_err() {
        println!(
            "claude: {} is missing (an image without TweakWin)",
            tweakwin
        );
        return 2;
    }
    let mut cmd = Command::new(tweakwin);
    cmd.arg("run");
    if let Some(d) = debug {
        cmd.args(&["--debug", d]);
    }
    // tsh does not pass its directory on: Claude Code starts in the user's
    // folder, as a Windows terminal does (from C:\ it would index the whole
    // TweakOS root first).
    cmd.args(&[
        "--cwd",
        "C:\\Users\\TweakUser",
        "--env",
        "DISABLE_AUTOUPDATER=1",
        NODE,
        script,
    ])
    .args(user);
    for kv in tweak_rt::start::env() {
        cmd.env(kv);
    }
    // The terminal is Node.js's console, input and output (TweakWin's
    // k32_console.c): the interactive screen draws through it.
    cmd.env("TWEAKWIN_CONSOLE=2");
    // Claude Code's Bash tool runs busybox-w32, which imports a few Win32
    // calls TweakWin has not written yet: load it anyway, and name the
    // import if one is ever called (it exits 127 then).
    cmd.env("TWEAKWIN_MISSING_STUBS=1");
    for slot in 0..3 {
        cmd.handle(slot, tweak_rt::start::inherited(slot));
    }
    let child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            println!("claude: {}: {}", tweakwin, e.as_str());
            return 1;
        }
    };
    match child.wait() {
        Ok(st) => st.code as i32,
        Err(e) => {
            println!("claude: {}", e.as_str());
            1
        }
    }
}
/// `claude setup`: node.exe with the network tool, then the rest with
/// Node.js (setup.js): Claude Code from npm, busybox-w32, first-run
/// settings. Nothing of theirs ships in the image.
fn setup() -> i32 {
    for d in ["/Users", "/Users/cc", "/Users/TweakUser", "/TweakOS/Config"] {
        let _ = fs::create_dir(d);
    }
    if fs::stat(NODE).map(|s| s.size > 0).unwrap_or(false) {
        println!("Node.js: already {}", NODE);
    } else {
        println!("Node.js 22.12.0: downloading from nodejs.org");
        let part = "/Users/node.exe.part";
        let _ = fs::remove(part);
        let mut cmd = Command::new(NET);
        cmd.args(&["get", NODE_URL, "-o", part]);
        for slot in 0..3 {
            cmd.handle(slot, tweak_rt::start::inherited(slot));
        }
        let ok = cmd
            .spawn()
            .and_then(|c| c.wait())
            .map(|st| st.code == 0)
            .unwrap_or(false);
        if !ok || fs::rename(part, NODE).is_err() {
            println!("claude setup: Node.js did not download (is the network up? `net`)");
            return 1;
        }
    }
    // The shell setting, unless one is there already.
    let env = fs::read_to_string(ENV_FILE).unwrap_or_default();
    if !env
        .lines()
        .any(|l| l.starts_with("CLAUDE_CODE_GIT_BASH_PATH="))
    {
        let mut add = String::new();
        if !env.is_empty() && !env.ends_with('\n') {
            add.push('\n');
        }
        add.push_str(BASH_SETTING);
        add.push('\n');
        let f = if env.is_empty() {
            fs::File::create(ENV_FILE)
        } else {
            fs::File::open_with(ENV_FILE, tweak_rt::sys::OPEN_WRITE)
        };
        match f.and_then(|mut f| f.append(add.as_bytes())) {
            Ok(()) => println!("settings: {} in {}", BASH_SETTING, ENV_FILE),
            Err(e) => println!("claude setup: {}: {}", ENV_FILE, e.as_str()),
        }
    }
    if let Err(e) =
        fs::File::create(SETUP_JS).and_then(|mut f| f.write_at(include_bytes!("setup.js"), 0))
    {
        println!("claude setup: {}: {}", SETUP_JS, e.as_str());
        return 1;
    }
    let rc = node(None, SETUP_JS, &[]);
    let _ = fs::remove(SETUP_JS);
    if rc != 0 {
        return rc;
    }
    if !env
        .lines()
        .any(|l| l.starts_with("CLAUDE_CODE_OAUTH_TOKEN="))
    {
        println!();
        println!("Last step, the login: on a computer with a browser run `claude setup-token`,");
        println!("then add the token it prints to {} as one line:", ENV_FILE);
        println!("  CLAUDE_CODE_OAUTH_TOKEN=<the token>");
    }
    println!("Then: claude");
    0
}
tweak_rt::entry!(main);
