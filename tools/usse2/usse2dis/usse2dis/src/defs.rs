// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! The definitions file: one line per USSE2 instruction form.
//!
//! A line is
//!
//! ```text
//! MNEMONIC  fixed-bit pattern  argname:...[:status] ...
//! ```
//!
//! The fixed pattern picks the form out of the class: `name=value` on bit
//! ranges, `h27-31=0x1f h18=1`, or `-` when nothing is fixed. The status says
//! how well the page settles the field: `c` confirmed, `p` probable, `g`
//! guessed, `m` from the Mesa table; omitted, it is taken as guessed.
//!
//! An argument has a kind, which says how it prints:
//!
//! ```text
//! name:bits[:status]                        plain, name=value
//! name:bits:imm[:status]                    immediate, #value
//! name:bits:imm-s[:status]                  signed immediate, #-value
//! name:bits:addr[:status]                   signed relative branch target
//! name:bits:pred[:status]                   predicate, from the default table
//! name:bits:pred:TABLE[:status]             predicate, from table TABLE
//! name:bits:enum:TABLE[:status]             named value, name=TEXT
//! name:reg:bank=BANKS,num=NUMS[:status]     register
//! name:reg:bank=BANKS,num=NUMS,table=T[:status]
//! ```
//!
//! A register's bank and number are each a `+`-joined list of ranges, so a
//! bank spread over two bits reads `bank=h2+h18`; the keys themselves are
//! comma-separated. The bank, predicate and enum names come from tables
//! earlier in the same file, `bank TABLE NUM NAME`, `pred TABLE NUM TEXT` and
//! `enum TABLE NUM TEXT`; a register with no table takes `default`, a
//! predicate `default` too. A table entry whose name is `-` prints nothing,
//! which is how a branch's "always" reads; an enum entry `@` omits the whole
//! argument. An enum value with no entry prints its number.
//!
//! Lines are tried in file order, so a narrow form must come before a broad
//! one that would also match it. Comments start with `#`; blank lines are
//! skipped.

use std::collections::BTreeMap;
use std::fs;
use std::path::Path;

use crate::bits::{Range, Word};

/// How well the ISA page settles a field's position on USSE2.
///
/// The page's own tags map onto these: anything it settles on the hardware or
/// by a varied test is [`Status::Confirmed`]; its corpus, rewrite and
/// usse1-fit evidence, and its "probable" fields, are [`Status::Probable`];
/// "unconfirmed" and "guess" are [`Status::Guessed`]. A field the page does
/// not settle, taken from the Mesa instruction table instead, is
/// [`Status::Mesa`].
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Status {
    /// Confirmed: the page settles the field, on the hardware or by a test.
    Confirmed,
    /// Probable: the evidence points here but is not unique.
    Probable,
    /// From the Mesa instruction table, not the page.
    Mesa,
    /// Guessed: the SGX545's layout, or a form the page leaves undescribed.
    Guessed,
}

impl Status {
    /// Parse the one-letter status of a field.
    pub fn parse(c: char) -> Option<Status> {
        match c {
            'c' | 'C' => Some(Status::Confirmed),
            'p' | 'P' => Some(Status::Probable),
            'm' | 'M' => Some(Status::Mesa),
            'g' | 'G' => Some(Status::Guessed),
            _ => None,
        }
    }

    /// The mark printed after a value of this status: none, `~`, `!` or `?`.
    pub fn marker(self) -> &'static str {
        match self {
            Status::Confirmed => "",
            Status::Probable => "~",
            Status::Mesa => "!",
            Status::Guessed => "?",
        }
    }
}

/// One fixed bit pattern: a range of bits and the value they must hold.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Fixed {
    /// The bits that are fixed.
    pub range: Range,
    /// The value they must hold, the range's low bit as the least significant.
    pub value: u32,
}

impl Fixed {
    /// Whether a word holds this pattern's value.
    pub fn matches(self, word: &Word) -> bool {
        self.range.extract(word) == self.value
    }
}

/// How an argument prints.
///
/// A plain argument reads `name=value`; the others read like assembly, a
/// register as `pa0`, an immediate as `#0`, a branch target as its signed
/// offset, a predicate as `p0` or `!p0`.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Kind {
    /// `name=value`, over one or more concatenated ranges.
    Plain {
        /// The bits the argument reads.
        ranges: Vec<Range>,
    },
    /// A register: a bank field and a number field.
    Reg {
        /// The bank's bits, `+`-joined in the file.
        bank: Vec<Range>,
        /// The number's bits.
        num: Vec<Range>,
        /// Which bank table names the banks.
        table: String,
    },
    /// An immediate, `#value`.
    Imm {
        /// The bits the immediate reads.
        ranges: Vec<Range>,
        /// Whether the value is signed.
        signed: bool,
    },
    /// A signed relative branch target.
    Addr {
        /// The bits the offset reads.
        ranges: Vec<Range>,
    },
    /// A predicate, named by a table.
    Pred {
        /// The bits the predicate reads.
        ranges: Vec<Range>,
        /// Which predicate table names the values.
        table: String,
    },
    /// A named value, `name=text`, from a table.
    Enum {
        /// The bits the value reads.
        ranges: Vec<Range>,
        /// Which enum table names the values.
        table: String,
    },
}

impl Kind {
    /// Every bit this argument covers, as a 64-bit mask.
    pub fn mask64(&self) -> u64 {
        let mut mask = 0u64;
        match self {
            Kind::Plain { ranges }
            | Kind::Imm { ranges, .. }
            | Kind::Addr { ranges }
            | Kind::Pred { ranges, .. }
            | Kind::Enum { ranges, .. } => {
                for range in ranges {
                    mask |= range.mask64();
                }
            }
            Kind::Reg { bank, num, .. } => {
                for range in bank.iter().chain(num.iter()) {
                    mask |= range.mask64();
                }
            }
        }
        mask
    }

    /// The argument's main value: the number for a register, the offset for a
    /// branch target, the code for a predicate or enum. Each range is read
    /// out and laid end to end, the first as the least significant bits.
    pub fn value(&self, word: &Word) -> u32 {
        let ranges = match self {
            Kind::Plain { ranges }
            | Kind::Imm { ranges, .. }
            | Kind::Addr { ranges }
            | Kind::Pred { ranges, .. }
            | Kind::Enum { ranges, .. } => ranges,
            Kind::Reg { num, .. } => num,
        };
        pack(ranges, word)
    }

    /// A register's bank value, or `None` for every other kind.
    pub fn bank(&self, word: &Word) -> Option<u32> {
        match self {
            Kind::Reg { bank, .. } => Some(pack(bank, word)),
            _ => None,
        }
    }

    /// The width of the argument's main value, in bits.
    ///
    /// A branch target is signed from this width, so the decoder needs it.
    pub fn width(&self) -> u32 {
        let ranges = match self {
            Kind::Plain { ranges }
            | Kind::Imm { ranges, .. }
            | Kind::Addr { ranges }
            | Kind::Pred { ranges, .. }
            | Kind::Enum { ranges, .. } => ranges,
            Kind::Reg { num, .. } => num,
        };
        ranges.iter().map(|r| r.width()).sum()
    }
}

/// Read a list of ranges out of a word, laid end to end with the first as the
/// least significant bits.
///
/// A list wider than 32 bits stops at the last range that still fits rather
/// than wrapping silently.
fn pack(ranges: &[Range], word: &Word) -> u32 {
    let mut value = 0u32;
    let mut shift = 0u32;
    for range in ranges {
        let width = range.width();
        if shift + width > 32 {
            break;
        }
        value |= range.extract(word) << shift;
        shift += width;
    }
    value
}

/// One argument of an instruction form.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Field {
    /// The argument's name, printed before its value when it has one.
    pub name: String,
    /// How the argument prints and which bits it reads.
    pub kind: Kind,
    /// How well the page settles this field.
    pub status: Status,
}

impl Field {
    /// Every bit this argument covers, as a 64-bit mask.
    pub fn mask64(&self) -> u64 {
        self.kind.mask64()
    }
}

/// One instruction form: a mnemonic, the bits that pick it, its arguments.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Def {
    /// The mnemonic printed when this form matches.
    pub mnemonic: String,
    /// The bits that must match, in file order.
    pub fixed: Vec<Fixed>,
    /// The arguments to print, in file order.
    pub fields: Vec<Field>,
    /// The line of the definitions file this came from, for error messages.
    pub line: usize,
}

impl Def {
    /// Whether every fixed bit of this form matches the word.
    pub fn matches(&self, word: &Word) -> bool {
        self.fixed.iter().all(|f| f.matches(word))
    }

    /// Every bit this form accounts for: its fixed pattern plus its arguments.
    pub fn covered64(&self) -> u64 {
        let mut mask = 0u64;
        for f in &self.fixed {
            mask |= f.range.mask64();
        }
        for field in &self.fields {
            mask |= field.mask64();
        }
        mask
    }
}

/// The whole definitions file, in file order.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Table {
    /// The forms, narrowest first as the file lists them.
    pub defs: Vec<Def>,
    /// Bank names, by table name then bank number.
    pub banks: BTreeMap<String, BTreeMap<u32, String>>,
    /// Predicate names, by table name then value.
    pub preds: BTreeMap<String, BTreeMap<u32, String>>,
    /// Enum value names, by table name then value.
    pub enums: BTreeMap<String, BTreeMap<u32, String>>,
}

impl Table {
    /// The bank table a register field takes when it names none.
    pub const DEFAULT_BANK: &'static str = "default";
    /// The predicate table a predicate field takes when it names none.
    pub const DEFAULT_PRED: &'static str = "default";
    /// The enum table entry that omits the whole argument.
    pub const ENUM_OMIT: &'static str = "@";

    /// Parse a definitions file's text.
    ///
    /// Every error names the line it came from. The bank, predicate and enum
    /// tables are collected first, so a form may name one wherever it sits.
    pub fn parse(text: &str) -> Result<Table, String> {
        let mut banks: BTreeMap<String, BTreeMap<u32, String>> = BTreeMap::new();
        let mut preds: BTreeMap<String, BTreeMap<u32, String>> = BTreeMap::new();
        let mut enums: BTreeMap<String, BTreeMap<u32, String>> = BTreeMap::new();
        let mut lines: Vec<(usize, &str)> = Vec::new();
        for (i, line) in text.lines().enumerate() {
            let trimmed = line.trim();
            if trimmed.is_empty() || trimmed.starts_with('#') {
                continue;
            }
            lines.push((i + 1, trimmed));
        }
        // First pass: the name tables, which the forms may refer to.
        let mut forms = Vec::new();
        for (lineno, trimmed) in &lines {
            let mut words = trimmed.split_whitespace();
            match words.next() {
                Some("bank") => {
                    let (table, num, name) =
                        parse_table_entry(words, *lineno, "bank")?;
                    banks.entry(table).or_default().insert(num, name);
                }
                Some("pred") => {
                    let (table, num, name) =
                        parse_table_entry(words, *lineno, "pred")?;
                    preds.entry(table).or_default().insert(num, name);
                }
                Some("enum") => {
                    let (table, num, name) =
                        parse_table_entry(words, *lineno, "enum")?;
                    enums.entry(table).or_default().insert(num, name);
                }
                _ => forms.push(*trimmed),
            }
        }
        // Second pass: the forms, which may name a table by name.
        let mut defs = Vec::new();
        for (lineno, trimmed) in &lines {
            if trimmed.starts_with("bank ")
                || trimmed.starts_with("pred ")
                || trimmed.starts_with("enum ")
            {
                continue;
            }
            defs.push(parse_line(trimmed, *lineno, &banks, &preds, &enums)?);
        }
        Ok(Table {
            defs,
            banks,
            preds,
            enums,
        })
    }

    /// Read and parse a definitions file.
    pub fn load(path: &Path) -> Result<Table, String> {
        let text = fs::read_to_string(path)
            .map_err(|e| format!("cannot read {}: {e}", path.display()))?;
        Table::parse(&text)
    }

    /// The name of a bank, or `None` when the table has no such bank.
    pub fn bank_name(&self, table: &str, value: u32) -> Option<String> {
        self.banks
            .get(table)
            .and_then(|t| t.get(&value))
            .cloned()
    }

    /// The name of a predicate, or `None` when the table has no such value.
    pub fn pred_name(&self, table: &str, value: u32) -> Option<String> {
        self.preds
            .get(table)
            .and_then(|t| t.get(&value))
            .cloned()
    }

    /// The name of an enum value, or `None` when the table has no such value.
    pub fn enum_name(&self, table: &str, value: u32) -> Option<String> {
        self.enums
            .get(table)
            .and_then(|t| t.get(&value))
            .cloned()
    }
}

/// Parse one `TABLE NUM NAME` line of a bank, predicate or enum table.
///
/// A predicate name of `-` means the value prints nothing, which is how a
/// branch's "always" predicate reads; an enum name of `@` omits the argument.
fn parse_table_entry(
    mut words: std::str::SplitWhitespace<'_>,
    lineno: usize,
    what: &str,
) -> Result<(String, u32, String), String> {
    let table = words
        .next()
        .ok_or_else(|| format!("line {lineno}: {what} entry has no table"))?
        .to_string();
    let num: u32 = words
        .next()
        .ok_or_else(|| format!("line {lineno}: {what} entry has no value"))?
        .parse()
        .map_err(|_| format!("line {lineno}: {what} entry has a bad value"))?;
    let name = words
        .next()
        .ok_or_else(|| format!("line {lineno}: {what} entry has no name"))?
        .to_string();
    if words.next().is_some() {
        return Err(format!("line {lineno}: {what} entry has too many parts"));
    }
    Ok((table, num, name))
}

/// Parse one definition line.
///
/// The token after the mnemonic is the fixed pattern: `-` for nothing, or the
/// first `range=value`. The rest may hold further fixed tokens and arguments
/// in any order; a token with `=` fixes bits, one with `:` is an argument.
fn parse_line(
    line: &str,
    lineno: usize,
    banks: &BTreeMap<String, BTreeMap<u32, String>>,
    preds: &BTreeMap<String, BTreeMap<u32, String>>,
    enums: &BTreeMap<String, BTreeMap<u32, String>>,
) -> Result<Def, String> {
    let mut tokens = line.split_whitespace();
    let mnemonic = tokens
        .next()
        .ok_or_else(|| format!("line {lineno}: empty definition"))?
        .to_string();
    let pattern = tokens
        .next()
        .ok_or_else(|| format!("line {lineno}: {mnemonic} has no fixed pattern"))?;
    // '-' means the form fixes nothing beyond its position in the file.
    let mut fixed: Vec<Fixed> = if pattern == "-" {
        Vec::new()
    } else {
        vec![parse_fixed(pattern, lineno)?]
    };
    let mut fields = Vec::new();
    for token in tokens {
        // A field always carries a colon; a register's spec carries '=' too,
        // so the colon decides first.
        if token.contains(':') {
            fields.push(parse_field(token, lineno, banks, preds, enums)?);
        } else if token.contains('=') {
            fixed.push(parse_fixed(token, lineno)?);
        } else {
            return Err(format!(
                "line {lineno}: '{token}' is neither range=value nor name:bits"
            ));
        }
    }
    Ok(Def {
        mnemonic,
        fixed,
        fields,
        line: lineno,
    })
}

/// Parse one `range=value` token of a fixed pattern.
fn parse_fixed(token: &str, lineno: usize) -> Result<Fixed, String> {
    let (name, value) = token
        .split_once('=')
        .ok_or_else(|| format!("line {lineno}: '{token}' is not range=value"))?;
    let range = Range::parse(name).map_err(|e| format!("line {lineno}: {e}"))?;
    let value = parse_value(value).map_err(|e| format!("line {lineno}: {e}"))?;
    // The value must fit the range, or no word could ever match it.
    let width = range.width();
    if width < 32 && value >= (1u32 << width) {
        return Err(format!(
            "line {lineno}: {token} does not fit {} bits",
            width
        ));
    }
    Ok(Fixed { range, value })
}

/// Parse a fixed value: `0x` for hex, otherwise decimal.
fn parse_value(text: &str) -> Result<u32, String> {
    if let Some(hex) = text
        .strip_prefix("0x")
        .or_else(|| text.strip_prefix("0X"))
    {
        u32::from_str_radix(hex, 16).map_err(|_| format!("'{text}' is not hex"))
    } else {
        text.parse::<u32>().map_err(|_| format!("'{text}' is not a number"))
    }
}

/// Parse one argument token.
///
/// A register reads `name:reg:bank=BANKS,num=NUMS[,table=T][:status]`; every
/// other kind reads `name:bits[:status]` or `name:bits:KIND[:status]`, the
/// kind being `imm`, `imm-s`, `addr`, `pred` or `enum`. A predicate may name
/// its table after the kind, and an enum must. The status is the one letter
/// c, p, m or g; left out it is taken as guessed.
fn parse_field(
    token: &str,
    lineno: usize,
    banks: &BTreeMap<String, BTreeMap<u32, String>>,
    preds: &BTreeMap<String, BTreeMap<u32, String>>,
    enums: &BTreeMap<String, BTreeMap<u32, String>>,
) -> Result<Field, String> {
    let mut parts = token.split(':');
    let name = parts
        .next()
        .filter(|s| !s.is_empty())
        .ok_or_else(|| format!("line {lineno}: '{token}' has no argument name"))?
        .to_string();
    // A register names its kind first; every other kind gives its bits first.
    let second = parts
        .next()
        .filter(|s| !s.is_empty())
        .ok_or_else(|| format!("line {lineno}: '{token}' has nothing after its name"))?;
    let (kind, status) = if second == "reg" {
        let spec = parts
            .next()
            .ok_or_else(|| format!("line {lineno}: '{token}' has no register spec"))?;
        let status = parse_status(parts.next(), lineno, token)?;
        (parse_reg_spec(spec, lineno, banks, &name)?, status)
    } else {
        // The bits: several ranges concatenate into one value, 'l28,l30'.
        let ranges = parse_ranges(second, lineno, &name)?;
        // What follows is either the status or the kind. A status is exactly
        // one letter, so a longer word can only be a kind.
        match parts.next() {
            None => (Kind::Plain { ranges }, Status::Guessed),
            Some(rest) => {
                let mut letters = rest.chars();
                let is_status = matches!(
                    (letters.next(), letters.next()),
                    (Some(c), None) if Status::parse(c).is_some()
                );
                if is_status {
                    let status = Status::parse(rest.chars().next().unwrap()).unwrap();
                    (Kind::Plain { ranges }, status)
                } else {
                    let mut kind = parse_kind(rest, lineno, token)?;
                    // Only a predicate or enum takes a table, and it comes
                    // next -- unless what follows is the status, which is one
                    // letter.
                    if matches!(kind, Kind::Pred { .. }) {
                        let table = match parts.clone().next() {
                            Some(s) if !is_status_word(s) => {
                                // Consume it: it is the table.
                                parts.next().unwrap()
                            }
                            _ => Table::DEFAULT_PRED,
                        }
                        .to_string();
                        if !preds.contains_key(&table) {
                            return Err(format!(
                                "line {lineno}: '{token}' names predicate table '{table}', which the file has no entries for"
                            ));
                        }
                        if let Kind::Pred { table: t, .. } = &mut kind {
                            *t = table;
                        }
                    } else if matches!(kind, Kind::Enum { .. }) {
                        let table = match parts.next() {
                            Some(s) if !is_status_word(s) => s,
                            _ => {
                                return Err(format!(
                                    "line {lineno}: '{token}' has no enum table"
                                ))
                            }
                        }
                        .to_string();
                        if !enums.contains_key(&table) {
                            return Err(format!(
                                "line {lineno}: '{token}' names enum table '{table}', which the file has no entries for"
                            ));
                        }
                        if let Kind::Enum { table: t, .. } = &mut kind {
                            *t = table;
                        }
                    }
                    let status = parse_status(parts.next(), lineno, token)?;
                    (with_ranges(kind, ranges), status)
                }
            }
        }
    };
    if parts.next().is_some() {
        return Err(format!("line {lineno}: '{token}' has too many parts"));
    }
    Ok(Field { name, kind, status })
}

/// Whether a part is exactly one letter that names a status.
///
/// A table name is never one letter, so this tells the two apart.
fn is_status_word(text: &str) -> bool {
    let mut letters = text.chars();
    matches!(
        (letters.next(), letters.next()),
        (Some(c), None) if Status::parse(c).is_some()
    )
}

/// Parse one part as a single-character status, or `None` when it is absent.
fn parse_status(
    part: Option<&str>,
    lineno: usize,
    token: &str,
) -> Result<Status, String> {
    match part {
        None => Ok(Status::Guessed),
        Some(s) => Status::parse(single(s, lineno, token)?).ok_or_else(|| {
            format!("line {lineno}: '{token}' has an unknown status '{s}'")
        }),
    }
}

/// Check that a part is exactly one character, and return it.
fn single(text: &str, lineno: usize, token: &str) -> Result<char, String> {
    let mut chars = text.chars();
    let c = chars
        .next()
        .ok_or_else(|| format!("line {lineno}: '{token}' has an empty part"))?;
    if chars.next().is_some() {
        return Err(format!("line {lineno}: '{token}' has a bad part '{text}'"));
    }
    Ok(c)
}

/// Parse a comma-separated list of bit ranges, checking they do not overlap.
fn parse_ranges(text: &str, lineno: usize, name: &str) -> Result<Vec<Range>, String> {
    let mut ranges: Vec<Range> = Vec::new();
    for piece in text.split(',') {
        let range = Range::parse(piece).map_err(|e| format!("line {lineno}: {e}"))?;
        // Two ranges of one argument may not share a bit.
        if let Some(clash) = ranges.iter().find(|r| r.overlaps(range)) {
            return Err(format!(
                "line {lineno}: argument '{name}' repeats bit {} of {clash}",
                range
            ));
        }
        ranges.push(range);
    }
    Ok(ranges)
}

/// Parse a register's `bank=...,num=...[,table=T]` spec.
///
/// A value may hold several ranges joined with `+`, so a bank spread over two
/// bits reads `bank=h2+h18`; the keys themselves are comma-separated.
fn parse_reg_spec(
    spec: &str,
    lineno: usize,
    banks: &BTreeMap<String, BTreeMap<u32, String>>,
    name: &str,
) -> Result<Kind, String> {
    let mut bank: Option<Vec<Range>> = None;
    let mut num: Option<Vec<Range>> = None;
    let mut table = Table::DEFAULT_BANK.to_string();
    for key in spec.split(',') {
        let (k, v) = key
            .split_once('=')
            .ok_or_else(|| format!("line {lineno}: '{key}' is not key=value"))?;
        match k {
            "bank" => bank = Some(parse_plus_ranges(v, lineno, name)?),
            "num" => num = Some(parse_plus_ranges(v, lineno, name)?),
            "table" => table = v.to_string(),
            other => {
                return Err(format!(
                    "line {lineno}: register '{name}' has an unknown key '{other}'"
                ))
            }
        }
    }
    let bank =
        bank.ok_or_else(|| format!("line {lineno}: register '{name}' has no bank field"))?;
    let num =
        num.ok_or_else(|| format!("line {lineno}: register '{name}' has no number field"))?;
    if !banks.contains_key(&table) {
        return Err(format!(
            "line {lineno}: register '{name}' names bank table '{table}', which the file has no entries for"
        ));
    }
    Ok(Kind::Reg {
        bank,
        num,
        table,
    })
}

/// Parse a `+`-joined list of bit ranges.
fn parse_plus_ranges(text: &str, lineno: usize, name: &str) -> Result<Vec<Range>, String> {
    let mut ranges: Vec<Range> = Vec::new();
    for piece in text.split('+') {
        let range = Range::parse(piece).map_err(|e| format!("line {lineno}: {e}"))?;
        if let Some(clash) = ranges.iter().find(|r| r.overlaps(range)) {
            return Err(format!(
                "line {lineno}: argument '{name}' repeats bit {} of {clash}",
                range
            ));
        }
        ranges.push(range);
    }
    Ok(ranges)
}

/// Parse a kind word: `imm`, `imm-s`, `addr`, `pred` or `enum`.
fn parse_kind(word: &str, lineno: usize, token: &str) -> Result<Kind, String> {
    match word {
        "imm" => Ok(Kind::Imm {
            ranges: Vec::new(),
            signed: false,
        }),
        "imm-s" => Ok(Kind::Imm {
            ranges: Vec::new(),
            signed: true,
        }),
        "addr" => Ok(Kind::Addr { ranges: Vec::new() }),
        "pred" => Ok(Kind::Pred {
            ranges: Vec::new(),
            table: String::new(),
        }),
        "enum" => Ok(Kind::Enum {
            ranges: Vec::new(),
            table: String::new(),
        }),
        other => Err(format!(
            "line {lineno}: '{token}' has an unknown kind '{other}'"
        )),
    }
}

/// Give a kind the bits the argument named.
fn with_ranges(mut kind: Kind, ranges: Vec<Range>) -> Kind {
    match &mut kind {
        Kind::Imm { ranges: r, .. }
        | Kind::Addr { ranges: r }
        | Kind::Pred { ranges: r, .. }
        | Kind::Enum { ranges: r, .. } => {
            *r = ranges;
        }
        // A register and a plain argument carry their own ranges.
        Kind::Plain { .. } | Kind::Reg { .. } => {}
    }
    kind
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_statuses() {
        assert_eq!(Status::parse('c'), Some(Status::Confirmed));
        assert_eq!(Status::parse('p'), Some(Status::Probable));
        assert_eq!(Status::parse('m'), Some(Status::Mesa));
        assert_eq!(Status::parse('g'), Some(Status::Guessed));
        assert_eq!(Status::parse('x'), None);
        assert_eq!(Status::Confirmed.marker(), "");
        assert_eq!(Status::Probable.marker(), "~");
        assert_eq!(Status::Mesa.marker(), "!");
        assert_eq!(Status::Guessed.marker(), "?");
    }

    #[test]
    fn parses_an_enum_argument() {
        let text = "demo - mode:h10-11:enum:am:p";
        let table = Table::parse(&format!("enum am 0 a\nenum am 1 l\n{text}")).unwrap();
        let field = &table.defs[0].fields[0];
        match &field.kind {
            Kind::Enum { ranges, table: name } => {
                assert_eq!(ranges, &vec![Range::parse("h10-11").unwrap()]);
                assert_eq!(name, "am");
            }
            other => panic!("expected an enum argument, got {other:?}"),
        }
        assert_eq!(field.status, Status::Probable);
        assert_eq!(table.enum_name("am", 1).as_deref(), Some("l"));
    }

    #[test]
    fn parses_a_full_line() {
        // The end-of-program nop: class 0x1f, flow-control group, op 5, h18.
        let text = "nop h27-31=0x1f h20-22=0 h6-8=5 end:h18:c nosched:h11:c";
        let table = Table::parse(text).unwrap();
        assert_eq!(table.defs.len(), 1);
        let def = &table.defs[0];
        assert_eq!(def.mnemonic, "nop");
        assert_eq!(def.fixed.len(), 3);
        assert_eq!(def.fixed[0].range, Range::parse("h27-31").unwrap());
        assert_eq!(def.fixed[0].value, 0x1f);
        assert_eq!(def.fixed[2].value, 5);
        assert_eq!(def.fields.len(), 2);
        assert_eq!(def.fields[0].name, "end");
        assert_eq!(def.fields[0].status, Status::Confirmed);
        assert_eq!(def.fields[1].name, "nosched");
    }

    #[test]
    fn skips_comments_and_blanks() {
        let text = "# a comment\n\nnop h27-31=0x1f\n# another\n";
        let table = Table::parse(text).unwrap();
        assert_eq!(table.defs.len(), 1);
    }

    #[test]
    fn a_dash_fixes_nothing() {
        let table = Table::parse("lapc -").unwrap();
        assert!(table.defs[0].fixed.is_empty());
        assert!(table.defs[0].fields.is_empty());
    }

    #[test]
    fn parses_concatenated_ranges() {
        let table = Table::parse("fma - src:l28,l30:p").unwrap();
        let field = &table.defs[0].fields[0];
        let ranges = match &field.kind {
            Kind::Plain { ranges } => ranges,
            other => panic!("expected a plain argument, got {other:?}"),
        };
        assert_eq!(ranges.len(), 2);
        assert_eq!(ranges[0], Range::parse("l28").unwrap());
        assert_eq!(ranges[1], Range::parse("l30").unwrap());
    }

    #[test]
    fn a_missing_status_is_guessed() {
        let table = Table::parse("x - dst:l21-27").unwrap();
        assert_eq!(table.defs[0].fields[0].status, Status::Guessed);
    }

    #[test]
    fn rejects_bad_lines() {
        // No fixed pattern at all.
        assert!(Table::parse("nop").is_err());
        // A fixed token that is not range=value.
        assert!(Table::parse("nop h27-31").is_err());
        // A value wider than its range.
        assert!(Table::parse("nop h6-8=9").is_err());
        // A field with no bits.
        assert!(Table::parse("nop - dst:").is_err());
        // A field whose ranges overlap.
        assert!(Table::parse("nop - src:l0-6,l5-9").is_err());
        // An unknown status letter.
        assert!(Table::parse("nop - dst:l0-6:z").is_err());
        // A status longer than one letter.
        assert!(Table::parse("nop - dst:l0-6:cc").is_err());
        // A token that is neither a fixed pattern nor an argument.
        assert!(Table::parse("nop - dst").is_err());
    }

    #[test]
    fn takes_fixed_tokens_after_the_first() {
        // Several range=value tokens make one pattern.
        let table = Table::parse("br h27-31=0x1f h20-22=0 h6-8=1 target:l0-19:c").unwrap();
        assert_eq!(table.defs[0].fixed.len(), 3);
        assert_eq!(table.defs[0].fields.len(), 1);
    }

    #[test]
    fn errors_name_the_line() {
        let err = Table::parse("# ok\nnop h27-31\n").unwrap_err();
        assert!(err.contains("line 2"), "{err}");
    }

    #[test]
    fn matching_reads_the_fixed_bits() {
        let table = Table::parse("nop h27-31=0x1f h18=1 end:h18:c").unwrap();
        let def = &table.defs[0];
        // The hardware's end-of-program nop.
        let word = Word::parse("00000000", "f8040140").unwrap();
        assert!(def.matches(&word));
        assert_eq!(def.fields[0].kind.value(&word), 1);
        // A nop without h18 does not match.
        let plain = Word::parse("00000000", "f8000140").unwrap();
        assert!(!def.matches(&plain));
    }

    #[test]
    fn coverage_covers_fixed_and_fields() {
        let table = Table::parse("nop h27-31=0x1f h6-8=5 end:h18:c").unwrap();
        let def = &table.defs[0];
        let mask = def.covered64();
        // h27-31 (mask bits 59..63), h6-8 (mask bits 38..40) and h18 (50).
        assert!(mask & (0x1f_u64 << 59) != 0);
        assert!(mask & (0x7_u64 << 38) != 0);
        assert!(mask & (1_u64 << 50) != 0);
        // l0 is covered by nothing here.
        assert_eq!(mask & 1, 0);
    }

    #[test]
    fn a_field_lays_its_ranges_end_to_end() {
        // The ranges pack end to end: l28 is bit 0 of the value, l30 bit 1.
        let table = Table::parse("fma - src:l28,l30:p").unwrap();
        let word = Word::parse("40000000", "00000000").unwrap(); // l30 set
        assert_eq!(table.defs[0].fields[0].kind.value(&word), 2);
        let word2 = Word::parse("10000000", "00000000").unwrap(); // l28 set
        assert_eq!(table.defs[0].fields[0].kind.value(&word2), 1);
    }

    /// A file with the two bank tables and the two predicate tables the ISA
    /// documents, and one form of each kind.
    const KINDS: &str = "\
bank default 0 r
bank default 1 o
bank default 2 pa
bank default 3 sa
bank src0 0 r
bank src0 1 pa
bank src0 2 o
bank src0 3 sa
bank onebit 0 r
bank onebit 1 pa
pred default 0 -
pred default 1 p0
pred default 5 !p0
pred pdst 0 p0
pred pdst 1 p1
or h27-31=0x0a h3=1 dst:reg:bank=h0-1,num=l21-27:p src1:reg:bank=l30-31,num=l7-13:p base:reg:bank=h2+h18,num=l14-20,table=src0:p d:reg:bank=h7,num=l21-27,table=onebit:p imm:l0-20:imm:p sgn:l0-6:imm-s:p tgt:l0-19:addr:c pd:h2-3:pred:pdst:p
";

    #[test]
    fn reads_the_bank_and_predicate_tables() {
        let table = Table::parse(KINDS).unwrap();
        assert_eq!(table.bank_name("default", 2).as_deref(), Some("pa"));
        assert_eq!(table.bank_name("src0", 1).as_deref(), Some("pa"));
        assert_eq!(table.bank_name("onebit", 1).as_deref(), Some("pa"));
        // A value the table has no entry for comes back as None.
        assert_eq!(table.bank_name("default", 5), None);
        assert_eq!(table.pred_name("default", 5).as_deref(), Some("!p0"));
        assert_eq!(table.pred_name("pdst", 1).as_deref(), Some("p1"));
        // The forms come after the tables, in file order.
        assert_eq!(table.defs.len(), 1);
    }

    #[test]
    fn parses_a_register_field() {
        let table = Table::parse(KINDS).unwrap();
        let field = &table.defs[0].fields[0];
        match &field.kind {
            Kind::Reg {
                bank,
                num,
                table: name,
            } => {
                assert_eq!(*bank, vec![Range::parse("h0-1").unwrap()]);
                assert_eq!(*num, vec![Range::parse("l21-27").unwrap()]);
                assert_eq!(name, "default");
            }
            other => panic!("expected a register, got {other:?}"),
        }
        // The bank and the number read out of their own bits.
        let word = Word::parse("00200000", "00000001").unwrap();
        // l21 set, so the number reads 1; h0 set, so the bank reads 1.
        assert_eq!(field.kind.value(&word), 1);
        assert_eq!(field.kind.bank(&word), Some(1));
    }

    #[test]
    fn a_register_bank_can_span_two_bits() {
        let table = Table::parse(KINDS).unwrap();
        // The base's bank is h2 and h18, h2 the low bit, so sa reads 3.
        let field = &table.defs[0].fields[2];
        let word = Word::parse("00004000", "00040004").unwrap(); // h2 and h18
        assert_eq!(field.kind.bank(&word), Some(3));
        assert_eq!(table.bank_name("src0", 3).as_deref(), Some("sa"));
    }

    #[test]
    fn parses_the_other_kinds() {
        let table = Table::parse(KINDS).unwrap();
        let fields = &table.defs[0].fields;
        assert!(matches!(fields[4].kind, Kind::Imm { signed: false, .. }));
        assert!(matches!(fields[5].kind, Kind::Imm { signed: true, .. }));
        assert!(matches!(fields[6].kind, Kind::Addr { .. }));
        match &fields[7].kind {
            Kind::Pred { table, .. } => assert_eq!(table, "pdst"),
            other => panic!("expected a predicate, got {other:?}"),
        }
        // A predicate with no table takes the default one.
        let table2 = Table::parse(
            "pred default 1 p0\nbr - pred:h24-26:pred:p",
        )
        .unwrap();
        match &table2.defs[0].fields[0].kind {
            Kind::Pred { table, .. } => assert_eq!(table, "default"),
            other => panic!("expected a predicate, got {other:?}"),
        }
    }

    #[test]
    fn a_kind_keeps_the_bits_it_was_given() {
        let table = Table::parse(KINDS).unwrap();
        // The immediate reads l0-20, so its mask covers the low 21 bits.
        let field = &table.defs[0].fields[4];
        assert_eq!(field.kind.mask64(), (1u64 << 21) - 1);
        // A register covers its bank and its number.
        let field = &table.defs[0].fields[0];
        let mask = field.kind.mask64();
        assert!(mask & ((1u64 << 32) | (1u64 << 33)) != 0); // h0-1
        assert!(mask & ((1u64 << 21) << 1) != 0); // l21
    }

    #[test]
    fn rejects_bad_kinds() {
        // An unknown kind word.
        assert!(Table::parse("x - a:l0-6:nope").is_err());
        // A register with no bank or no number.
        assert!(Table::parse("bank default 0 r\nx - a:reg:num=l0-6").is_err());
        assert!(Table::parse("bank default 0 r\nx - a:reg:bank=h0").is_err());
        // A register naming a table the file has no entries for.
        assert!(Table::parse("bank default 0 r\nx - a:reg:bank=h0,num=l0,table=none").is_err());
        // A predicate naming a table the file has no entries for.
        assert!(Table::parse("x - a:l0-6:pred:none").is_err());
        // A register key that is not bank, num or table.
        assert!(Table::parse("bank default 0 r\nx - a:reg:bank=h0,num=l0,zz=1").is_err());
    }
}
