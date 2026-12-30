// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! Bit ranges over the two 32-bit halves of a USSE2 instruction word.
//!
//! A USSE2 instruction is one 64-bit word, written as two 32-bit hex halves,
//! LOW then HIGH (docs/porting/cores/usse2-isa.md). Bit n of LOW is named
//! `l<n>` and bit n of HIGH is named `h<n>`. This module turns those names
//! into [`Range`]s, reads a range out of a [`Word`], and groups a coverage
//! mask into the runs of bits that no definition covers.
//!
//! A range's value always takes its lowest bit as the least significant bit,
//! so `l0-6` holds src2's seven bits with l0 as bit 0 and `h27-31` holds the
//! class with h27 as bit 0.

use std::fmt;

/// Which 32-bit half of a USSE2 word a bit belongs to.
///
/// The derive order puts the low half first, so a list of ranges sorts with
/// the low half's runs ahead of the high half's.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub enum Half {
    /// The low half, stored first in the listing; its bits are `l0`..`l31`.
    Low,
    /// The high half, listed second; its bits are `h0`..`h31`.
    High,
}

impl Half {
    /// The letter that names this half's bits: `l` or `h`.
    pub fn letter(self) -> char {
        match self {
            Half::Low => 'l',
            Half::High => 'h',
        }
    }

    /// Parse the leading letter of a bit name, case-insensitively.
    pub fn from_letter(c: char) -> Option<Half> {
        match c {
            'l' | 'L' => Some(Half::Low),
            'h' | 'H' => Some(Half::High),
            _ => None,
        }
    }

    /// Where this half's bit 0 sits inside the 64-bit coverage mask.
    ///
    /// Low bits keep their number; high bit n becomes 32 + n, so the two
    /// halves never share a mask bit and a run can not straddle them.
    pub fn base(self) -> u32 {
        match self {
            Half::Low => 0,
            Half::High => 32,
        }
    }
}

/// A run of consecutive bits inside one half, `l0-6` or `h27-31`.
///
/// A single bit is written with one number (`h3`); a run of two or more with
/// `lo-hi`. The value read from a range takes `lo` as its least significant
/// bit.
///
/// The derive order gives ranges a total order: half first, then the low bit,
/// then the high bit, which is the order the stats reports sort their groups
/// by when two carry the same number of words.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct Range {
    /// Which half the run is in.
    pub half: Half,
    /// The run's lowest bit.
    pub lo: u8,
    /// The run's highest bit, 0..=31.
    pub hi: u8,
}

impl Range {
    /// Build a range, checking that it lies inside one half.
    pub fn new(half: Half, lo: u8, hi: u8) -> Range {
        debug_assert!(lo <= hi && hi <= 31);
        Range { half, lo, hi }
    }

    /// Parse `l0-6`, `h3` or `l27-31`.
    pub fn parse(text: &str) -> Result<Range, String> {
        let mut chars = text.chars();
        let half = match chars.next().and_then(Half::from_letter) {
            Some(h) => h,
            None => return Err(format!("bit range '{text}' must start with l or h")),
        };
        let rest: String = chars.collect();
        // A range is either one number or two joined by '-'.
        let mut parts = rest.split('-');
        let lo: u8 = parts
            .next()
            .unwrap_or("")
            .parse()
            .map_err(|_| format!("bit range '{text}' has no start bit"))?;
        let hi = match parts.next() {
            Some(hi) => hi
                .parse()
                .map_err(|_| format!("bit range '{text}' has no end bit"))?,
            None => lo,
        };
        if parts.next().is_some() {
            return Err(format!("bit range '{text}' has too many parts"));
        }
        if lo > 31 || hi > 31 {
            return Err(format!("bit range '{text}' is out of range"));
        }
        if lo > hi {
            return Err(format!("bit range '{text}' runs backwards"));
        }
        Ok(Range::new(half, lo, hi))
    }

    /// How many bits the range holds.
    pub fn width(self) -> u32 {
        (self.hi as u32) - (self.lo as u32) + 1
    }

    /// Read the range out of a word, `lo` as the value's least significant bit.
    pub fn extract(self, word: &Word) -> u32 {
        let raw = match self.half {
            Half::Low => word.low,
            Half::High => word.high,
        };
        // A 32-bit-wide range would overflow `1 << width`, so mask by hand.
        let width = self.width();
        let mask = if width >= 32 {
            u32::MAX
        } else {
            (1u32 << width) - 1
        };
        (raw >> self.lo) & mask
    }

    /// The 64-bit coverage mask of this range: one bit per covered bit.
    ///
    /// Low bit n sets mask bit n; high bit n sets mask bit 32 + n.
    pub fn mask64(self) -> u64 {
        // The run starts at this half's base plus its own low bit.
        let base = self.half.base() + self.lo as u32;
        let width = self.width();
        // width <= 32 here, so the shift stays inside the mask.
        let span = if width >= 64 {
            u64::MAX
        } else {
            (1u64 << width) - 1
        };
        span << base
    }

    /// Whether two ranges share a bit.
    pub fn overlaps(self, other: Range) -> bool {
        self.half == other.half && self.lo <= other.hi && other.lo <= self.hi
    }
}

impl fmt::Display for Range {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let letter = self.half.letter();
        if self.lo == self.hi {
            write!(f, "{letter}{}", self.lo)
        } else {
            write!(f, "{letter}{}-{}", self.lo, self.hi)
        }
    }
}

/// One 64-bit instruction: the low half stored first, then the high half.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Word {
    /// The low 32 bits, listed first.
    pub low: u32,
    /// The high 32 bits, listed second.
    pub high: u32,
}

impl Word {
    /// Parse the two hex halves of a word, with or without a `0x` prefix.
    pub fn parse(low: &str, high: &str) -> Result<Word, String> {
        Ok(Word {
            low: parse_hex(low, 8)?,
            high: parse_hex(high, 8)?,
        })
    }

    /// The instruction class: h27-31, the primary opcode.
    ///
    /// Every class in usse2-isa.md is named by these five bits, so a word
    /// with no definition still reports its class.
    pub fn class(self) -> u8 {
        // h27 is the class's least significant bit.
        (self.high >> 27) as u8 & 0x1f
    }
}

/// Parse one hex half-word, allowing a `0x` prefix and up to `digits` digits.
fn parse_hex(text: &str, digits: u32) -> Result<u32, String> {
    let body = text
        .strip_prefix("0x")
        .or_else(|| text.strip_prefix("0X"))
        .unwrap_or(text);
    if body.is_empty() || body.len() as u32 > digits {
        return Err(format!("'{text}' is not a {digits}-digit hex value"));
    }
    u32::from_str_radix(body, 16).map_err(|_| format!("'{text}' is not hex"))
}

/// Group a coverage mask into its maximal runs of set bits.
///
/// One run per contiguous group inside one half, so a run never straddles the
/// two halves. The runs come back low half first, each in rising bit order;
/// every bit inside a run is uncovered, so the run can be read straight out
/// of the word.
pub fn runs_of(mask: u64) -> Vec<Range> {
    let mut runs = Vec::new();
    for half in [Half::Low, Half::High] {
        let base = half.base();
        // Walk the half's 32 bits, closing a run when a bit is clear.
        let mut start: Option<u8> = None;
        for index in 0u8..32 {
            let set = mask & (1u64 << (base + index as u32)) != 0;
            match (start, set) {
                (Some(lo), false) => {
                    runs.push(Range::new(half, lo, index - 1));
                    start = None;
                }
                (None, true) => start = Some(index),
                _ => {}
            }
        }
        if let Some(lo) = start {
            runs.push(Range::new(half, lo, 31));
        }
    }
    runs
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The nop that ends a program, settled on the hardware.
    const END_NOP: Word = Word {
        low: 0x0000_0000,
        high: 0xf804_0140,
    };

    #[test]
    fn parses_ranges() {
        assert_eq!(
            Range::parse("l0-6").unwrap(),
            Range::new(Half::Low, 0, 6)
        );
        assert_eq!(
            Range::parse("h27-31").unwrap(),
            Range::new(Half::High, 27, 31)
        );
        // One number means a one-bit range.
        assert_eq!(Range::parse("h3").unwrap(), Range::new(Half::High, 3, 3));
    }

    #[test]
    fn rejects_bad_ranges() {
        assert!(Range::parse("x3").is_err());
        assert!(Range::parse("l32").is_err());
        assert!(Range::parse("l6-0").is_err());
        assert!(Range::parse("l").is_err());
        assert!(Range::parse("l1-2-3").is_err());
    }

    #[test]
    fn displays_ranges() {
        assert_eq!(Range::new(Half::Low, 0, 6).to_string(), "l0-6");
        assert_eq!(Range::new(Half::High, 3, 3).to_string(), "h3");
    }

    #[test]
    fn extracts_with_low_bit_as_lsb() {
        // l0-6 of 0x0000_0200 is bit 9, so the seven-bit field reads 0.
        let word = Word { low: 0x0000_0200, high: 0 };
        assert_eq!(Range::new(Half::Low, 0, 6).extract(&word), 0);
        // l7-13 of 0x0000_0200: bit 9 is inside, so the value is 4 (bit 9 - 7).
        assert_eq!(Range::new(Half::Low, 7, 13).extract(&word), 4);
    }

    #[test]
    fn extracts_the_class() {
        // h27-31 of the end nop: 0xf804_0140 >> 27 = 0x1f.
        assert_eq!(Range::new(Half::High, 27, 31).extract(&END_NOP), 0x1f);
        assert_eq!(END_NOP.class(), 0x1f);
    }

    #[test]
    fn extracts_a_full_half() {
        // A 32-bit range must not overflow the shift.
        let word = Word { low: 0xdead_beef, high: 0 };
        assert_eq!(Range::new(Half::Low, 0, 31).extract(&word), 0xdead_beef);
        assert_eq!(Range::new(Half::Low, 0, 31).width(), 32);
    }

    #[test]
    fn reads_single_bits() {
        // 0xf804_0140: h18 is the end flag and h8/h6 pick the nop op. A
        // one-bit range is written with one number.
        assert_eq!(Range::parse("h18").unwrap().extract(&END_NOP), 1);
        assert_eq!(Range::parse("h8").unwrap().extract(&END_NOP), 1);
        assert_eq!(Range::parse("h6").unwrap().extract(&END_NOP), 1);
        assert_eq!(Range::parse("h11").unwrap().extract(&END_NOP), 0);
        assert_eq!(Range::parse("l0").unwrap().extract(&END_NOP), 0);
    }

    #[test]
    fn masks_cover_the_right_bits() {
        // l0-6 covers mask bits 0..6; h27-31 covers mask bits 59..63.
        assert_eq!(Range::new(Half::Low, 0, 6).mask64(), 0x7f);
        assert_eq!(
            Range::new(Half::High, 27, 31).mask64(),
            0xf800_0000_0000_0000
        );
        assert_eq!(Range::new(Half::Low, 0, 31).mask64(), u32::MAX as u64);
    }

    #[test]
    fn groups_runs_within_a_half() {
        // Bits 0-2 and 5 of the low half, and 20 of the high half.
        let mask = (1u64 << 0) | (1u64 << 1) | (1u64 << 2) | (1u64 << 5) | (1u64 << 52);
        assert_eq!(
            runs_of(mask),
            vec![
                Range::new(Half::Low, 0, 2),
                Range::new(Half::Low, 5, 5),
                Range::new(Half::High, 20, 20),
            ]
        );
    }

    #[test]
    fn a_run_does_not_straddle_the_halves() {
        // l31 and h0 are adjacent in the mask but in different halves.
        let mask = (1u64 << 31) | (1u64 << 32);
        assert_eq!(
            runs_of(mask),
            vec![
                Range::new(Half::Low, 31, 31),
                Range::new(Half::High, 0, 0),
            ]
        );
    }

    #[test]
    fn runs_of_an_empty_mask_is_empty() {
        assert!(runs_of(0).is_empty());
    }

    #[test]
    fn parses_word_halves() {
        let word = Word::parse("00000000", "f8040140").unwrap();
        assert_eq!(word, END_NOP);
        assert!(Word::parse("00000000", "zzzzzzzz").is_err());
        assert!(Word::parse("000000000", "f8040140").is_err());
    }

    #[test]
    fn overlaps_finds_shared_bits() {
        let a = Range::new(Half::Low, 0, 6);
        let b = Range::new(Half::Low, 6, 13);
        let c = Range::new(Half::High, 0, 6);
        assert!(a.overlaps(b));
        assert!(!a.overlaps(c));
    }
}
