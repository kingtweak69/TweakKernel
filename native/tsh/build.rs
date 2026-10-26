// Generates the 8x8 glyph table from the kernel's public-domain font
// header, so the native console and the kernel console share one font.
use std::{env, fs, path::Path};

fn main() {
    let src = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../kernel/font/font8x8_basic.h");
    println!("cargo:rerun-if-changed={}", src.display());
    let text = fs::read_to_string(&src).expect("font header");
    let body = &text[text.find('{').expect("table")..];
    let mut out = String::from("pub static FONT: [[u8; 8]; 128] = [\n");
    let mut n = 0;
    for line in body.lines() {
        let t = line.trim();
        if !t.starts_with('{') {
            continue;
        }
        let row: Vec<&str> = t
            .trim_start_matches('{')
            .split('}')
            .next()
            .unwrap()
            .split(',')
            .map(str::trim)
            .filter(|s| !s.is_empty())
            .collect();
        if row.len() != 8 {
            continue;
        }
        out.push_str(&format!("    [{}],\n", row.join(", ")));
        n += 1;
    }
    assert_eq!(n, 128, "expected 128 glyphs");
    out.push_str("];\n");
    fs::write(
        Path::new(&env::var("OUT_DIR").unwrap()).join("font.rs"),
        out,
    )
    .unwrap();
}
