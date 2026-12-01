//! claude: Claude Code on TweakOS Native. Runs Claude Code (cli.js) under
//! Node.js (node.exe) through TweakWin, on this program's own input and
//! output, with the arguments given:
//!
//!   claude --version
//!   claude -p "say hi"
//!
//! Files: /Users/node.exe, /Users/cc/cli.js (Claude Code 2.1.112, the last
//! release that is a Node.js script). Settings for every Windows program
//! (CLAUDE_CODE_GIT_BASH_PATH, the login token) go in
//! /TweakOS/Config/tweakwin.env, NAME=VALUE lines.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;
use tweak_rt::process::Command;
use tweak_rt::{fs, println};

const TWEAKWIN: &str = "/TweakOS/System/tweakwin";
const TWEAKWIN_DEV: &str = "/TweakOS/System/tweakwin-dev";
const NODE: &str = "/Users/node.exe";
const CLI: &str = "/Users/cc/cli.js";

fn main() -> i32 {
    for need in [NODE, CLI] {
        if fs::stat(need).is_err() {
            println!("claude: {} is missing", need);
            return 2;
        }
    }
    // A newer TweakWin delivered over the remote link wins.
    let tweakwin = if fs::stat(TWEAKWIN_DEV).is_ok() { TWEAKWIN_DEV } else { TWEAKWIN };
    let mut user: Vec<&str> = tweak_rt::start::args().skip(1).collect();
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
    let mut cmd = Command::new(tweakwin);
    cmd.arg("run");
    if let Some(d) = debug {
        cmd.args(&["--debug", d]);
    }
    // tsh does not pass its directory on: Claude Code starts in the user's
    // folder, as a Windows terminal does (from C:\ it would index the whole
    // TweakOS root first).
    cmd.args(&["--cwd", "C:\\Users\\TweakUser", "--env", "DISABLE_AUTOUPDATER=1", NODE, script])
        .args(&user);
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
tweak_rt::entry!(main);
