//! Intel High Definition Audio: the controller (rings, streams) and the
//! codec behind it (finding the way from a converter to the speaker,
//! headphone and microphone pins), from the HD Audio specification 1.0a.
//!
//! The driver polls; no interrupts. One output stream and one input stream,
//! each a ring of DMA memory the chip goes round and round.

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;
use tweak_rt::pci::{self, Dma, Mmio};
use tweak_rt::{log, time};

const GCAP: usize = 0x00;
const GCTL: usize = 0x08;
const STATESTS: usize = 0x0E;
const INTCTL: usize = 0x20;
const CORBBASE: usize = 0x40;
const CORBWP: usize = 0x48;
const CORBRP: usize = 0x4A;
const CORBCTL: usize = 0x4C;
const CORBSIZE: usize = 0x4E;
const RIRBBASE: usize = 0x50;
const RIRBWP: usize = 0x58;
const RINTCNT: usize = 0x5A;
const RIRBCTL: usize = 0x5C;
const RIRBSTS: usize = 0x5D;
const RIRBSIZE: usize = 0x5E;
const DPBASE: usize = 0x70;
const SD: usize = 0x80;

// Stream descriptor registers, from the descriptor's start.
const SD_CTL: usize = 0x00;
const SD_STS: usize = 0x03;
const SD_LPIB: usize = 0x04;
const SD_CBL: usize = 0x08;
const SD_LVI: usize = 0x0C;
const SD_FMT: usize = 0x12;
const SD_BDPL: usize = 0x18;
const SD_BDPU: usize = 0x1C;

/// Frames in a stream's DMA ring: a third of a second, in 8 pieces.
pub const DMA_FRAMES: usize = 16384;
const PIECES: usize = 8;

// Widget types.
const W_DAC: u32 = 0;
const W_ADC: u32 = 1;
const W_MIXER: u32 = 2;
const W_SELECTOR: u32 = 3;
const W_PIN: u32 = 4;

// Default devices of a pin (pin configuration bits 23:20).
const D_LINE_OUT: u32 = 0;
const D_SPEAKER: u32 = 1;
const D_HEADPHONE: u32 = 2;
const D_LINE_IN: u32 = 8;
const D_MIC: u32 = 10;

fn short_wait() {
    for _ in 0..200 {
        core::hint::spin_loop();
    }
}

/// Spins up to about `ms` milliseconds for `f`.
fn wait(ms: u64, mut f: impl FnMut() -> bool) -> bool {
    let end = time::ticks() + ms / 10 + 2;
    let mut n = 0u32;
    loop {
        if f() {
            return true;
        }
        n += 1;
        if n > 2000 {
            // Long: give the processor away between looks.
            time::sleep_ticks(1);
        } else {
            short_wait();
        }
        if time::ticks() >= end {
            return f();
        }
    }
}

/// Writes the cache lines of `b` back and drops them: the chip's DMA may
/// not look into the processor's cache (some AMD controllers do not).
fn flush(b: &[u8]) {
    let mut p = b.as_ptr() as usize & !63;
    let end = b.as_ptr() as usize + b.len();
    unsafe {
        core::arch::asm!("mfence");
        while p < end {
            core::arch::asm!("clflush [{}]", in(reg) p);
            p += 64;
        }
        core::arch::asm!("mfence");
    }
}

/// A codec node.
#[derive(Clone)]
struct Widget {
    nid: u32,
    caps: u32,
    kind: u32,
    /// The nodes that feed it.
    conns: Vec<u32>,
    amp_in: u32,
    amp_out: u32,
    pin_caps: u32,
    config: u32,
}

impl Widget {
    fn digital(&self) -> bool {
        self.caps & (1 << 9) != 0
    }
    fn device(&self) -> u32 {
        self.config >> 20 & 0xF
    }
    /// Wired to something (not "no physical connection").
    fn connected(&self) -> bool {
        self.config >> 30 != 1
    }
    /// Built into the machine, not a jack.
    fn fixed(&self) -> bool {
        self.config >> 30 == 2 || self.config >> 24 & 0x30 == 0x10
    }
    fn can_sense(&self) -> bool {
        self.pin_caps & (1 << 2) != 0 && self.config & (1 << 8) == 0
    }
}

/// A way through the codec: node ids from the converter to the pin (output)
/// or from the converter back to the pin (input).
#[derive(Clone, Debug)]
struct Path {
    nodes: Vec<u32>,
    pin: u32,
    device: u32,
    fixed: bool,
    sense: bool,
}

struct Codec {
    addr: u32,
    vendor: u32,
    subsystem: u32,
    afg: u32,
    widgets: Vec<Widget>,
}

struct StreamHw {
    /// Offset of its registers.
    sd: usize,
    tag: u32,
    buf: Dma,
    bdl: Dma,
    bytes_per_sample: usize,
    index: usize,
}

pub struct Hda {
    r: Mmio,
    corb: Dma,
    posbuf: Dma,
    iss: usize,
    oss: usize,
    rirb_rp: u16,
    codec: Codec,
    outs: Vec<Path>,
    ins: Vec<Path>,
    out: Option<StreamHw>,
    input: Option<StreamHw>,
    in_path: usize,
    pub out_name: String,
    pub in_name: String,
    pub jack: bool,
}

/// Every HD Audio controller this program may own: (index, description).
pub fn controllers() -> Vec<(u32, pci::Device)> {
    let mut v = pci::list().unwrap_or_default();
    v.retain(|(_, d)| d.class_code == 0x04 && d.subclass == 0x03 && d.flags & pci::CLAIMABLE != 0);
    v
}

/// Starts the first controller whose codec has a speaker, headphone or line
/// output (a graphics chip's HD Audio only has its monitor plugs).
pub fn open() -> Result<Hda, String> {
    let list = controllers();
    if list.is_empty() {
        return Err("no HD Audio controller".into());
    }
    let mut why = String::new();
    for (i, d) in list {
        match Hda::new(i, &d) {
            Ok(h) => return Ok(h),
            Err(e) => {
                let at = format!("{:04x}:{:04x}: {}", d.vendor, d.device, e);
                log!("audio: {}", at);
                if !why.is_empty() {
                    why.push_str("; ");
                }
                why.push_str(&at);
            }
        }
    }
    Err(why)
}

impl Hda {
    fn new(index: u32, d: &pci::Device) -> Result<Hda, String> {
        if d.bar_size[0] < 0x180 {
            return Err("no register BAR".into());
        }
        pci::claim(index).map_err(|e| format!("claim: {}", e.as_str()))?;
        pci::command(index, pci::CMD_MEMORY | pci::CMD_MASTER)
            .map_err(|e| format!("enable: {}", e.as_str()))?;
        let r = Mmio::map(index, 0, 0, d.bar_size[0].min(0x4000))
            .map_err(|e| format!("map: {}", e.as_str()))?;
        // Reset: CRST down, then up; the codecs report in STATESTS.
        r.write32(INTCTL, 0);
        r.write32(GCTL, r.read32(GCTL) & !1);
        if !wait(100, || r.read32(GCTL) & 1 == 0) {
            return Err("the controller does not enter reset".into());
        }
        time::sleep_ticks(1);
        r.write32(GCTL, r.read32(GCTL) | 1);
        if !wait(100, || r.read32(GCTL) & 1 != 0) {
            return Err("the controller does not leave reset".into());
        }
        time::sleep_ticks(2); // codecs need 521 us to appear
        let present = r.read16(STATESTS) & 0x7FFF;
        if present == 0 {
            return Err("no codec answers".into());
        }
        let cap = r.read16(GCAP) as usize;
        // Page 0: CORB at 0 (1 KiB), RIRB at 2048 (2 KiB).
        let mut corb = Dma::contiguous(4096).map_err(|e| format!("DMA: {}", e.as_str()))?;
        flush(corb.bytes());
        let posbuf = Dma::contiguous(4096).map_err(|e| format!("DMA: {}", e.as_str()))?;
        let at = corb.phys(0);
        r.write8(CORBCTL, 0);
        r.write8(RIRBCTL, 0);
        wait(20, || (r.read8(CORBCTL) | r.read8(RIRBCTL)) & 2 == 0);
        r.write8(CORBSIZE, r.read8(CORBSIZE) & !3 | 2); // 256 entries
        r.write8(RIRBSIZE, r.read8(RIRBSIZE) & !3 | 2);
        r.write32(CORBBASE, at as u32);
        r.write32(CORBBASE + 4, (at >> 32) as u32);
        r.write32(RIRBBASE, (at + 2048) as u32);
        r.write32(RIRBBASE + 4, ((at + 2048) >> 32) as u32);
        r.write16(CORBWP, 0);
        // The read pointer's reset bit: up, then down (some chips never show
        // it up, so neither wait may fail the driver).
        r.write16(CORBRP, 0x8000);
        wait(10, || r.read16(CORBRP) & 0x8000 != 0);
        r.write16(CORBRP, 0);
        wait(10, || r.read16(CORBRP) & 0x8000 == 0);
        r.write16(RIRBWP, 0x8000);
        r.write16(RINTCNT, 1);
        r.write8(CORBCTL, 2);
        // With the response flag on (INTCTL keeps the interrupt itself off):
        // cmd() clears it after each answer, which some need to go on.
        r.write8(RIRBCTL, 3);
        let p = posbuf.phys(0);
        r.write32(DPBASE + 4, (p >> 32) as u32);
        r.write32(DPBASE, p as u32 | 1);
        let mut h = Hda {
            rirb_rp: 0,
            corb,
            posbuf,
            iss: cap >> 8 & 0xF,
            oss: cap >> 12 & 0xF,
            r,
            codec: Codec {
                addr: 0,
                vendor: 0,
                subsystem: 0,
                afg: 0,
                widgets: Vec::new(),
            },
            outs: Vec::new(),
            ins: Vec::new(),
            out: None,
            input: None,
            in_path: 0,
            out_name: String::new(),
            in_name: String::new(),
            jack: false,
        };
        let mut why = String::from("no codec with a speaker, headphone or line output");
        for a in (0..15).filter(|a| present & (1 << a) != 0) {
            match h.probe(a) {
                Ok(true) => return h.start(),
                Ok(false) => {}
                Err(e) => why = e,
            }
        }
        h.r.write32(GCTL, h.r.read32(GCTL) & !1);
        Err(why)
    }

    // -------------------------------------------------------- commands

    /// Sends one command to the codec and waits for its answer.
    fn cmd(&mut self, nid: u32, verb: u32) -> Result<u32, String> {
        let word = self.codec.addr << 28 | nid << 20 | verb;
        let wp = (self.r.read16(CORBWP) as usize + 1) & 0xFF;
        let c = &mut self.corb.bytes()[wp * 4..wp * 4 + 4];
        c.copy_from_slice(&word.to_le_bytes());
        flush(c);
        self.r.write16(CORBWP, wp as u16);
        let r = &self.r;
        let old = self.rirb_rp;
        if !wait(50, || r.read16(RIRBWP) & 0xFF != old) {
            return Err(format!(
                "codec {}: no answer to {:08x}",
                self.codec.addr, word
            ));
        }
        self.rirb_rp = (old + 1) & 0xFF;
        let at = 2048 + self.rirb_rp as usize * 8;
        let e = &self.corb.bytes()[at..at + 8];
        flush(e);
        let v = u32::from_le_bytes(e[..4].try_into().unwrap());
        self.r.write8(RIRBSTS, 5);
        Ok(v)
    }

    /// A parameter of a node.
    fn param(&mut self, nid: u32, id: u32) -> Result<u32, String> {
        self.cmd(nid, 0xF00 << 8 | id)
    }

    /// A verb with 8 bits of payload.
    fn set(&mut self, nid: u32, verb: u32, v: u32) -> Result<(), String> {
        self.cmd(nid, verb << 8 | v).map(|_| ())
    }

    /// An amplifier: `out` or input `index`, at `gain`, or muted.
    fn amp(&mut self, nid: u32, out: bool, index: u32, gain: Option<u32>) -> Result<(), String> {
        let dir = if out { 1 << 15 } else { 1 << 14 };
        let v = dir | 3 << 12 | index << 8 | gain.unwrap_or(1 << 7);
        self.cmd(nid, 3 << 16 | v).map(|_| ())
    }

    fn widget(&self, nid: u32) -> Option<&Widget> {
        self.codec.widgets.iter().find(|w| w.nid == nid)
    }

    // -------------------------------------------------------- the codec

    fn connections(&mut self, nid: u32) -> Result<Vec<u32>, String> {
        let len = self.param(nid, 0x0E)?;
        let (long, n) = (len & 0x80 != 0, len & 0x7F);
        let (per, bits) = if long { (2, 16) } else { (4, 8) };
        let mut out: Vec<u32> = Vec::new();
        let mut i = 0;
        while i < n {
            let v = self.cmd(nid, 0xF02 << 8 | i)?;
            for k in 0..per.min(n - i) {
                let e = v >> (k * bits) & ((1 << bits) - 1);
                let id = e & ((1 << (bits - 1)) - 1);
                let range = e >> (bits - 1) != 0;
                match (range, out.last()) {
                    (true, Some(&from)) => out.extend(from + 1..=id.max(from)),
                    _ => out.push(id),
                }
            }
            i += per;
        }
        Ok(out)
    }

    /// Reads codec `a`; whether it has an analog output.
    fn probe(&mut self, a: u32) -> Result<bool, String> {
        self.codec = Codec {
            addr: a,
            vendor: 0,
            subsystem: 0,
            afg: 0,
            widgets: Vec::new(),
        };
        self.outs.clear();
        self.ins.clear();
        let vendor = self.param(0, 0)?;
        self.codec.vendor = vendor;
        let groups = self.param(0, 4)?;
        for g in 0..groups & 0xFF {
            let nid = (groups >> 16 & 0xFF) + g;
            if self.param(nid, 5)? & 0x7F == 1 {
                self.codec.afg = nid;
                break;
            }
        }
        if self.codec.afg == 0 {
            log!("audio: codec {} {:08x}: no audio function", a, vendor);
            return Ok(false);
        }
        let afg = self.codec.afg;
        self.set(afg, 0x705, 0)?; // D0
        time::sleep_ticks(2);
        self.codec.subsystem = self.cmd(afg, 0xF20 << 8)?;
        let (amp_in, amp_out) = (self.param(afg, 0x0D)?, self.param(afg, 0x12)?);
        let nodes = self.param(afg, 4)?;
        for k in 0..nodes & 0xFF {
            let nid = (nodes >> 16 & 0xFF) + k;
            let caps = self.param(nid, 9)?;
            let kind = caps >> 20 & 0xF;
            let own = caps & 8 != 0; // its own amplifier parameters
            let mut w = Widget {
                nid,
                caps,
                kind,
                conns: Vec::new(),
                amp_in: amp_in * (caps >> 1 & 1),
                amp_out: amp_out * (caps >> 2 & 1),
                pin_caps: 0,
                config: 0,
            };
            if own && caps & 2 != 0 {
                w.amp_in = self.param(nid, 0x0D)?;
            }
            if own && caps & 4 != 0 {
                w.amp_out = self.param(nid, 0x12)?;
            }
            if caps & (1 << 8) != 0 {
                w.conns = self.connections(nid)?;
            }
            if kind == W_PIN {
                w.pin_caps = self.param(nid, 0x0C)?;
                w.config = self.cmd(nid, 0xF1C << 8)?;
            }
            self.codec.widgets.push(w);
        }
        self.find_paths();
        log!(
            "audio: codec {} {:08x} subsystem {:08x}: {} nodes, {} outputs, {} inputs",
            a,
            vendor,
            self.codec.subsystem,
            self.codec.widgets.len(),
            self.outs.len(),
            self.ins.len()
        );
        Ok(!self.outs.is_empty())
    }

    /// The shortest way from `nid` up its connections to a converter of
    /// `kind`, avoiding the converters in `taken` if there is a choice.
    fn walk(&self, nid: u32, goal: &dyn Fn(&Widget) -> bool, depth: usize) -> Option<Vec<u32>> {
        let w = self.widget(nid)?;
        if goal(w) {
            return Some(alloc::vec![nid]);
        }
        if depth == 0 {
            return None;
        }
        let mut best: Option<Vec<u32>> = None;
        for &c in &w.conns {
            let through = self
                .widget(c)
                .is_some_and(|x| goal(x) || matches!(x.kind, W_MIXER | W_SELECTOR));
            if !through {
                continue;
            }
            if let Some(mut p) = self.walk(c, goal, depth - 1)
                && best.as_ref().is_none_or(|b| p.len() + 1 < b.len())
            {
                p.insert(0, nid);
                best = Some(p);
            }
        }
        best
    }

    fn find_paths(&mut self) {
        let mut pins: Vec<Widget> = self.codec.widgets.clone();
        pins.retain(|w| w.kind == W_PIN && w.connected());
        // Outputs: speakers first, then headphones, then line out.
        let mut used: Vec<u32> = Vec::new();
        for want in [D_SPEAKER, D_HEADPHONE, D_LINE_OUT] {
            let mut of: Vec<&Widget> = pins
                .iter()
                .filter(|w| w.device() == want && w.pin_caps & (1 << 4) != 0 && !w.digital())
                .collect();
            of.sort_by_key(|w| w.config & 0xFF); // association, then sequence
            for w in of {
                let dac = |x: &Widget| x.kind == W_DAC && !x.digital();
                let fresh = self.walk(w.nid, &|x| dac(x) && !used.contains(&x.nid), 6);
                if let Some(nodes) = fresh.or_else(|| self.walk(w.nid, &dac, 6)) {
                    used.push(*nodes.last().unwrap());
                    self.outs.push(Path {
                        nodes,
                        pin: w.nid,
                        device: want,
                        fixed: w.fixed(),
                        sense: w.can_sense(),
                    });
                }
            }
        }
        // Inputs: from each converter down to a microphone (built in ones
        // first) or line-in pin.
        for (want, fixed) in [(D_MIC, true), (D_MIC, false), (D_LINE_IN, false)] {
            for w in &pins {
                if w.device() != want || w.fixed() != fixed || w.pin_caps & (1 << 5) == 0 {
                    continue;
                }
                let mut best: Option<Vec<u32>> = None;
                for adc in self.codec.widgets.iter().filter(|x| x.kind == W_ADC) {
                    if let Some(p) = self.walk(adc.nid, &|x| x.nid == w.nid, 6)
                        && best.as_ref().is_none_or(|b| p.len() < b.len())
                    {
                        best = Some(p);
                    }
                }
                if let Some(nodes) = best {
                    self.ins.push(Path {
                        nodes,
                        pin: w.nid,
                        device: want,
                        fixed,
                        sense: w.can_sense(),
                    });
                }
            }
        }
    }

    /// Powers a path and opens its amplifiers. `nodes` lead from the
    /// listener (pin or input converter) to the source.
    fn enable(&mut self, nodes: &[u32], boost_db: i32) -> Result<(), String> {
        for (k, &nid) in nodes.iter().enumerate() {
            let Some(w) = self.widget(nid).cloned() else {
                continue;
            };
            if w.caps & (1 << 10) != 0 {
                self.set(nid, 0x705, 0)?;
            }
            // The gain step that means 0 dB is the capability's low bits.
            let zero = |caps: u32| caps & 0x7F;
            if w.caps & 4 != 0 {
                self.amp(nid, true, 0, Some(zero(w.amp_out)))?;
            }
            let from = nodes.get(k + 1).copied();
            let input = from.and_then(|f| w.conns.iter().position(|&c| c == f));
            if let Some(i) = input {
                if w.kind != W_MIXER && w.conns.len() > 1 {
                    self.set(nid, 0x701, i as u32)?;
                }
                if w.caps & 2 != 0 {
                    for n in 0..w.conns.len().min(16) as u32 {
                        let on = n == i as u32;
                        if on || w.kind == W_MIXER {
                            self.amp(nid, false, n, on.then(|| zero(w.amp_in)))?;
                        }
                    }
                }
            } else if w.kind == W_PIN && w.caps & 2 != 0 {
                // A microphone pin's own amplifier: a boost, in coarse steps.
                let step = (w.amp_in >> 16 & 0x7F) as i32 + 1; // quarter dB
                let n = (boost_db * 4 / step).clamp(0, (w.amp_in >> 8 & 0x7F) as i32);
                self.amp(nid, false, 0, Some(zero(w.amp_in) + n as u32))?;
            }
        }
        Ok(())
    }

    fn device_name(d: u32, fixed: bool) -> &'static str {
        match (d, fixed) {
            (D_SPEAKER, _) => "Speakers",
            (D_HEADPHONE, _) => "Headphones",
            (D_LINE_OUT, _) => "Line out",
            (D_MIC, true) => "Built-in microphone",
            (D_MIC, false) => "Microphone",
            _ => "Line in",
        }
    }

    fn chip_name(&self) -> String {
        let v = self.codec.vendor;
        match v >> 16 {
            0x10EC => format!("Realtek ALC{:x}", v & 0xFFFF),
            0x1AF4 => "QEMU".into(),
            0x14F1 => format!("Conexant {:04x}", v & 0xFFFF),
            0x1013 => format!("Cirrus {:04x}", v & 0xFFFF),
            _ => format!("HD Audio {:08x}", v),
        }
    }

    /// Sets everything up and starts both streams.
    fn start(mut self) -> Result<Hda, String> {
        for p in self.outs.clone() {
            self.enable(&p.nodes, 0)?;
            let hp = p.device == D_HEADPHONE && self.widget(p.pin).unwrap().pin_caps & 8 != 0;
            self.set(p.pin, 0x707, 0x40 | if hp { 0x80 } else { 0 })?;
            if self.widget(p.pin).unwrap().pin_caps & (1 << 16) != 0 {
                self.set(p.pin, 0x70C, 2)?; // the outside amplifier on
            }
        }
        let mut dacs: Vec<u32> = self.outs.iter().map(|p| *p.nodes.last().unwrap()).collect();
        dacs.sort();
        dacs.dedup();
        let sd = self.iss; // the first output descriptor
        if self.oss == 0 {
            return Err("the controller has no output stream".into());
        }
        let out = self.stream(sd, 1, dacs[0])?;
        for d in dacs {
            self.set(d, 0x706, out.tag << 4)?;
            self.cmd(d, 2 << 16 | Self::format(out.bytes_per_sample))?;
        }
        self.out = Some(out);
        if !self.ins.is_empty() && self.iss > 0 {
            let adc = self.ins[0].nodes[0];
            let s = self.stream(0, 2, adc)?;
            self.input = Some(s);
            self.use_input(0)?;
        }
        self.jacks();
        let chip = self.chip_name();
        let kind = Self::device_name(self.outs[0].device, true);
        self.out_name = format!("{} ({})", kind, chip);
        for s in [self.out.as_ref(), self.input.as_ref()]
            .into_iter()
            .flatten()
        {
            // Everything is silent in the ring: let it run.
            let v = self.r.read32(s.sd + SD_CTL) & 0x00FF_FFFF;
            self.r.write32(s.sd + SD_CTL, v | 2);
        }
        let paths: Vec<String> = self
            .outs
            .iter()
            .chain(&self.ins)
            .map(|p| format!("{} {:?}", Self::device_name(p.device, p.fixed), p.nodes))
            .collect();
        log!("audio: {}: {}", chip, paths.join(", "));
        Ok(self)
    }

    /// The stream format register: 48 kHz, stereo, 16 bits or 24 in 32.
    fn format(bytes: usize) -> u32 {
        (if bytes == 4 { 3 << 4 } else { 1 << 4 }) | 1
    }

    /// Prepares stream descriptor `index` for converter `nid`.
    fn stream(&mut self, index: usize, tag: u32, nid: u32) -> Result<StreamHw, String> {
        let own = self.widget(nid).is_some_and(|w| w.caps & (1 << 4) != 0);
        let mut pcm = if own { self.param(nid, 0x0A)? } else { 0 };
        if pcm == 0 {
            pcm = self.param(self.codec.afg, 0x0A)?;
        }
        let bytes = if pcm & (1 << 19) != 0 { 4 } else { 2 };
        let size = DMA_FRAMES * 2 * bytes;
        let mut buf = Dma::contiguous(size).map_err(|e| format!("DMA: {}", e.as_str()))?;
        let mut bdl = Dma::contiguous(4096).map_err(|e| format!("DMA: {}", e.as_str()))?;
        let piece = size / PIECES;
        for k in 0..PIECES {
            let e = &mut bdl.bytes()[k * 16..k * 16 + 16];
            e[..8].copy_from_slice(&buf.phys(k * piece).to_le_bytes());
            e[8..12].copy_from_slice(&(piece as u32).to_le_bytes());
            e[12..].copy_from_slice(&0u32.to_le_bytes());
        }
        flush(&bdl.bytes()[..PIECES * 16]);
        flush(buf.bytes());
        let sd = SD + index * 0x20;
        let r = &self.r;
        r.write32(sd + SD_CTL, r.read32(sd + SD_CTL) & 0x00FF_FFFD); // stop
        wait(20, || r.read32(sd + SD_CTL) & 2 == 0);
        r.write32(sd + SD_CTL, 1); // stream reset
        wait(20, || r.read32(sd + SD_CTL) & 1 != 0);
        r.write32(sd + SD_CTL, 0);
        if !wait(20, || r.read32(sd + SD_CTL) & 1 == 0) {
            return Err("a stream does not leave reset".into());
        }
        r.write8(sd + SD_STS, 0x1C);
        r.write32(sd + SD_CBL, size as u32);
        r.write16(sd + SD_LVI, PIECES as u16 - 1);
        r.write16(sd + SD_FMT, Self::format(bytes) as u16);
        r.write32(sd + SD_BDPL, bdl.phys(0) as u32);
        r.write32(sd + SD_BDPU, (bdl.phys(0) >> 32) as u32);
        r.write32(sd + SD_CTL, tag << 20);
        Ok(StreamHw {
            sd,
            tag,
            buf,
            bdl,
            bytes_per_sample: bytes,
            index,
        })
    }

    /// Records from input `k`.
    fn use_input(&mut self, k: usize) -> Result<(), String> {
        let Some((tag, bytes)) = self.input.as_ref().map(|s| (s.tag, s.bytes_per_sample)) else {
            return Ok(());
        };
        let old = self.ins[self.in_path].nodes[0];
        let p = self.ins[k].clone();
        if old != p.nodes[0] {
            self.set(old, 0x706, 0)?;
        }
        // Built-in microphones are quiet: 20 dB; a line input none.
        let boost = if p.device == D_MIC { 20 } else { 0 };
        self.enable(&p.nodes, boost)?;
        // Input on, with the 80% bias voltage a microphone needs if the pin
        // has it.
        let vref = self.widget(p.pin).unwrap().pin_caps >> 8 & 0xFF;
        let bias = match p.device {
            D_MIC if vref & (1 << 4) != 0 => 4,
            D_MIC if vref & (1 << 2) != 0 => 2,
            D_MIC if vref & (1 << 1) != 0 => 1,
            _ => 0,
        };
        self.set(p.pin, 0x707, 0x20 | bias)?;
        self.set(p.nodes[0], 0x706, tag << 4)?;
        self.cmd(p.nodes[0], 2 << 16 | Self::format(bytes))?;
        self.in_path = k;
        let name = Self::device_name(p.device, p.fixed);
        self.in_name = format!("{} ({})", name, self.chip_name());
        Ok(())
    }

    fn plugged(&mut self, pin: u32) -> bool {
        // Bit 31: something is in the jack.
        self.cmd(pin, 0xF09 << 8).is_ok_and(|v| v >> 31 != 0)
    }

    /// Looks at the jacks: headphones silence the speakers, a plugged
    /// microphone replaces the built-in one.
    pub fn jacks(&mut self) {
        let mut hp = false;
        for p in self.outs.clone() {
            hp |= p.device == D_HEADPHONE && p.sense && !p.fixed && self.plugged(p.pin);
        }
        if hp != self.jack {
            self.jack = hp;
            log!("audio: headphones {}", if hp { "in" } else { "out" });
            for p in self.outs.clone() {
                if p.device == D_SPEAKER {
                    let _ = self.set(p.pin, 0x707, if hp { 0 } else { 0x40 });
                }
            }
        }
        if self.input.is_some() {
            let mut best = None;
            for (k, p) in self.ins.clone().iter().enumerate() {
                if p.fixed || !p.sense {
                    best = best.or(Some(k));
                } else if p.device == D_MIC && self.plugged(p.pin) {
                    best = Some(k);
                    break;
                }
            }
            if let Some(k) = best.filter(|&k| k != self.in_path)
                && self.use_input(k).is_ok()
            {
                log!("audio: recording from {}", self.in_name);
            }
        }
    }

    // -------------------------------------------------------- the rings

    fn position(r: &Mmio, posbuf: &mut Dma, s: &StreamHw) -> usize {
        // The link position register; the position buffer when the register
        // does not work (it then reads 0 forever).
        let mut at = r.read32(s.sd + SD_LPIB) as usize;
        if at == 0 {
            let e = &posbuf.bytes()[s.index * 8..s.index * 8 + 4];
            flush(e);
            at = u32::from_le_bytes(e.try_into().unwrap()) as usize;
        }
        at / (2 * s.bytes_per_sample) % DMA_FRAMES
    }

    /// The frame of the ring the speaker is at.
    pub fn out_position(&mut self) -> usize {
        let s = self.out.as_ref().unwrap();
        Self::position(&self.r, &mut self.posbuf, s)
    }

    /// The frame the microphone writes next; None without one.
    pub fn in_position(&mut self) -> Option<usize> {
        let s = self.input.as_ref()?;
        Some(Self::position(&self.r, &mut self.posbuf, s))
    }

    /// Puts Q23 frames into the output ring at frame `at`.
    pub fn put(&mut self, at: usize, frames: &[[i32; 2]]) {
        let s = self.out.as_mut().unwrap();
        let bps = s.bytes_per_sample;
        for (k, f) in frames.iter().enumerate() {
            let o = (at + k) % DMA_FRAMES * 2 * bps;
            let b = &mut s.buf.bytes()[o..o + 2 * bps];
            for c in 0..2 {
                let v = f[c].clamp(-(1 << 23), (1 << 23) - 1);
                if bps == 4 {
                    b[c * 4..c * 4 + 4].copy_from_slice(&(v << 8).to_le_bytes());
                } else {
                    b[c * 2..c * 2 + 2].copy_from_slice(&((v >> 8) as i16).to_le_bytes());
                }
            }
        }
        Self::flush_ring(s, at, frames.len());
    }

    /// Takes frames from the input ring at frame `at`.
    pub fn take(&mut self, at: usize, out: &mut [[i32; 2]]) {
        let s = self.input.as_mut().unwrap();
        let bps = s.bytes_per_sample;
        Self::flush_ring(s, at, out.len());
        for (k, f) in out.iter_mut().enumerate() {
            let o = (at + k) % DMA_FRAMES * 2 * bps;
            let b = &s.buf.bytes()[o..o + 2 * bps];
            for c in 0..2 {
                f[c] = if bps == 4 {
                    i32::from_le_bytes(b[c * 4..c * 4 + 4].try_into().unwrap()) >> 8
                } else {
                    (i16::from_le_bytes(b[c * 2..c * 2 + 2].try_into().unwrap()) as i32) << 8
                };
            }
        }
    }

    fn flush_ring(s: &mut StreamHw, at: usize, n: usize) {
        let fb = 2 * s.bytes_per_sample;
        let at = at % DMA_FRAMES;
        let first = n.min(DMA_FRAMES - at);
        flush(&s.buf.bytes()[at * fb..(at + first) * fb]);
        flush(&s.buf.bytes()[..(n - first) * fb]);
    }

    /// The codec as it is, for `audio codec` (finding out why a machine
    /// stays silent).
    pub fn describe(&self) -> String {
        let c = &self.codec;
        let mut t = format!(
            "{} codec {:08x} subsystem {:08x}\n",
            self.chip_name(),
            c.vendor,
            c.subsystem
        );
        let kinds = [
            "dac", "adc", "mixer", "selector", "pin", "power", "volume", "beep",
        ];
        for w in &c.widgets {
            let kind = kinds.get(w.kind as usize).unwrap_or(&"other");
            t.push_str(&format!("{:02x} {} caps {:06x}", w.nid, kind, w.caps));
            if w.kind == W_PIN {
                t.push_str(&format!(" pin {:08x} config {:08x}", w.pin_caps, w.config));
            }
            if w.caps & 6 != 0 {
                t.push_str(&format!(" amps {:08x} {:08x}", w.amp_in, w.amp_out));
            }
            if !w.conns.is_empty() {
                t.push_str(&format!(" from {:02x?}", w.conns));
            }
            t.push('\n');
        }
        for p in self.outs.iter().chain(&self.ins) {
            let name = Self::device_name(p.device, p.fixed);
            t.push_str(&format!("path {}: {:02x?}\n", name, p.nodes));
        }
        t
    }
}

impl Drop for Hda {
    /// Stops the streams (the kernel also takes bus mastering away).
    fn drop(&mut self) {
        for s in [self.out.as_ref(), self.input.as_ref()]
            .into_iter()
            .flatten()
        {
            let v = self.r.read32(s.sd + SD_CTL) & 0x00FF_FFFD;
            self.r.write32(s.sd + SD_CTL, v);
            let _ = s.bdl.len();
        }
    }
}
