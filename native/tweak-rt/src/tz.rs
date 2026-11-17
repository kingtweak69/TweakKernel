//! Time zones and the hardware clock setting (`/TweakOS/Config/clock`).
//!
//! The kernel reads the PC's hardware clock at boot as UTC. Windows keeps
//! it in local time, so on a laptop that also runs Windows the clock is off
//! by the zone. The config says which:
//!
//!   zone=America/New_York
//!   rtc=local            (or rtc=utc, the default)
//!
//! `init` reads it at boot and moves the wall clock to UTC
//! (`CLOCK_ADJUST`); programs use `zone` to show local time. The zone rules
//! are built in, for the zones listed in [`ZONES`].

use alloc::string::String;

/// Zones TweakOS knows: (name, standard offset in seconds, daylight rule).
pub const ZONES: &[(&str, i64, Rule)] = &[
    ("UTC", 0, Rule::None),
    ("Europe/London", 0, Rule::Eu),
    ("Europe/Dublin", 0, Rule::Eu),
    ("Europe/Lisbon", 0, Rule::Eu),
    ("Europe/Paris", 3600, Rule::Eu),
    ("Europe/Berlin", 3600, Rule::Eu),
    ("Europe/Madrid", 3600, Rule::Eu),
    ("Europe/Rome", 3600, Rule::Eu),
    ("Europe/Amsterdam", 3600, Rule::Eu),
    ("Europe/Athens", 7200, Rule::Eu),
    ("America/New_York", -5 * 3600, Rule::Us),
    ("America/Chicago", -6 * 3600, Rule::Us),
    ("America/Denver", -7 * 3600, Rule::Us),
    ("America/Phoenix", -7 * 3600, Rule::None),
    ("America/Los_Angeles", -8 * 3600, Rule::Us),
    ("America/Anchorage", -9 * 3600, Rule::Us),
    ("Pacific/Honolulu", -10 * 3600, Rule::None),
];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Rule {
    None,
    /// EU: last Sunday of March 01:00 UTC to last Sunday of October 01:00 UTC.
    Eu,
    /// US: second Sunday of March 02:00 local standard time to the first
    /// Sunday of November 02:00 local daylight time.
    Us,
}

/// Days since 1970-01-01 for a civil date (H. Hinnant's algorithm).
pub fn days_from_civil(y: i64, m: u32, d: u32) -> i64 {
    let y = if m <= 2 { y - 1 } else { y };
    let era = y.div_euclid(400);
    let yoe = y - era * 400;
    let mp = (m as i64 + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d as i64 - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146097 + doe - 719468
}

/// The day of month of the `n`th Sunday of `m` (n = 5: the last one).
fn sunday(y: i64, m: u32, n: u32) -> u32 {
    let first = days_from_civil(y, m, 1);
    let wd = (first + 4).rem_euclid(7); // 0 = Sunday (1970-01-01 was a Thursday)
    let first_sunday = 1 + ((7 - wd) % 7) as u32;
    if n < 5 {
        first_sunday + 7 * (n - 1)
    } else {
        let len = (days_from_civil(
            if m == 12 { y + 1 } else { y },
            if m == 12 { 1 } else { m + 1 },
            1,
        ) - first) as u32;
        let mut d = first_sunday;
        while d + 7 <= len {
            d += 7;
        }
        d
    }
}

fn at(y: i64, m: u32, d: u32, secs: i64) -> i64 {
    days_from_civil(y, m, d) * 86400 + secs
}

fn year_of(utc: i64) -> i64 {
    // Close enough near a year boundary: no transition is in Dec/Jan.
    let days = utc.div_euclid(86400);
    let mut y = 1970 + days / 365;
    while days_from_civil(y, 1, 1) > days {
        y -= 1;
    }
    while days_from_civil(y + 1, 1, 1) <= days {
        y += 1;
    }
    y
}

/// The zone's offset from UTC (seconds) at `utc`, or None for an unknown zone.
pub fn offset(zone: &str, utc: i64) -> Option<i64> {
    let &(_, std, rule) = ZONES.iter().find(|z| z.0.eq_ignore_ascii_case(zone))?;
    let y = year_of(utc);
    let daylight = match rule {
        Rule::None => false,
        Rule::Eu => {
            utc >= at(y, 3, sunday(y, 3, 5), 3600) && utc < at(y, 10, sunday(y, 10, 5), 3600)
        }
        Rule::Us => {
            utc >= at(y, 3, sunday(y, 3, 2), 2 * 3600 - std)
                && utc < at(y, 11, sunday(y, 11, 1), 2 * 3600 - std - 3600)
        }
    };
    Some(std + if daylight { 3600 } else { 0 })
}

/// UTC for a local time in `zone` (the hour that repeats in autumn reads as
/// the first one).
pub fn local_to_utc(zone: &str, local: i64) -> Option<i64> {
    let guess = local - offset(zone, local)?;
    Some(local - offset(zone, guess)?)
}

/// The zone's canonical name, if TweakOS knows it.
pub fn canonical(zone: &str) -> Option<&'static str> {
    ZONES
        .iter()
        .find(|z| z.0.eq_ignore_ascii_case(zone))
        .map(|z| z.0)
}

/// `/TweakOS/Config/clock`.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ClockConfig {
    pub zone: Option<String>,
    /// The hardware clock holds local time (as Windows keeps it).
    pub rtc_local: bool,
}

pub const CONFIG: &str = "/TweakOS/Config/clock";

impl ClockConfig {
    pub fn parse(text: &str) -> ClockConfig {
        let mut c = ClockConfig::default();
        for line in text.lines() {
            let line = line.trim();
            if let Some(v) = line.strip_prefix("zone=") {
                c.zone = Some(v.trim().into());
            } else if let Some(v) = line.strip_prefix("rtc=") {
                c.rtc_local = v.trim() == "local";
            }
        }
        c
    }
    pub fn text(&self) -> String {
        let mut s = String::new();
        if let Some(z) = &self.zone {
            s.push_str("zone=");
            s.push_str(z);
            s.push('\n');
        }
        s.push_str(if self.rtc_local {
            "rtc=local\n"
        } else {
            "rtc=utc\n"
        });
        s
    }
    /// How far UTC is from what the hardware clock reads (seconds to add
    /// to the hardware reading), at about `reading`.
    pub fn rtc_correction(&self, reading: i64) -> i64 {
        match (&self.zone, self.rtc_local) {
            (Some(z), true) => local_to_utc(z, reading).map(|u| u - reading).unwrap_or(0),
            _ => 0,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn utc(y: i64, m: u32, d: u32, h: i64, mi: i64) -> i64 {
        at(y, m, d, h * 3600 + mi * 60)
    }

    #[test]
    fn rules() {
        assert_eq!(days_from_civil(1970, 1, 1), 0);
        assert_eq!(days_from_civil(2026, 11, 17), 20774);
        // 2026: US daylight 8 Mar - 1 Nov; EU summer 29 Mar - 25 Oct.
        assert_eq!(sunday(2026, 3, 2), 8);
        assert_eq!(sunday(2026, 11, 1), 1);
        assert_eq!(sunday(2026, 3, 5), 29);
        assert_eq!(sunday(2026, 10, 5), 25);
        let ny = "America/New_York";
        assert_eq!(offset(ny, utc(2026, 11, 17, 20, 6)), Some(-5 * 3600));
        assert_eq!(offset(ny, utc(2026, 7, 1, 12, 0)), Some(-4 * 3600));
        assert_eq!(offset(ny, utc(2026, 3, 8, 6, 59)), Some(-5 * 3600));
        assert_eq!(offset(ny, utc(2026, 3, 8, 7, 0)), Some(-4 * 3600));
        assert_eq!(offset(ny, utc(2026, 11, 1, 5, 59)), Some(-4 * 3600));
        assert_eq!(offset(ny, utc(2026, 11, 1, 6, 0)), Some(-5 * 3600));
        assert_eq!(offset("Europe/Dublin", utc(2026, 7, 1, 0, 0)), Some(3600));
        assert_eq!(offset("Europe/Dublin", utc(2026, 10, 25, 1, 0)), Some(0));
        assert_eq!(offset("utc", 0), Some(0));
        assert_eq!(offset("Mars/Olympus", 0), None);
        // The laptop: Windows wrote 15:06 local (EST); UTC is 20:06.
        let local = utc(2026, 11, 17, 15, 6);
        assert_eq!(local_to_utc(ny, local), Some(utc(2026, 11, 17, 20, 6)));
        let c = ClockConfig::parse("zone=America/New_York\nrtc=local\n");
        assert_eq!(c.rtc_correction(local), 5 * 3600);
        assert_eq!(ClockConfig::parse(&c.text()), c);
        assert_eq!(
            ClockConfig::parse("zone=America/New_York\n").rtc_correction(local),
            0
        );
    }
}
