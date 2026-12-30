// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! Matching a word against the definitions and pulling its arguments out.
//!
//! Every word is decoded on its own: the definitions are tried in file order
//! and the first whose fixed bits all match wins. Its arguments are then read
//! out, and whatever bit no fixed pattern and no argument covers is kept as a
//! raw run, so no bit of the word is ever dropped.
//!
//! A word nothing matches is not an error. The caller keeps going and the run
//! of unknown words is reported once, when the next word that does decode
//! turns up; that is the resync.

use std::collections::BTreeMap;

use crate::bits::{self, runs_of, Range, Word};
use crate::defs::{Def, Field, Status, Table};

/// One word of the input: the index it was listed at, and the word itself.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Entry {
    /// The index token exactly as the input listed it.
    pub idx: String,
    /// The 64-bit word.
    pub word: Word,
}

/// A register's bank, as the definitions file's table reads it.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Bank {
    /// The table names this bank.
    Named(String),
    /// The table has no name for this bank number, which prints as `bank<n>`.
    Unknown(u32),
}

impl Entry {
    /// The same entry carrying a different word, for the tests that decode
    /// one word at a fixed index.
    #[cfg(test)]
    fn with(&self, word: &Word) -> Entry {
        Entry {
            idx: self.idx.clone(),
            word: *word,
        }
    }
}

/// How an argument prints, with everything resolved.
///
/// The bank name and the predicate text come from the definitions file's
/// tables; a branch target's absolute index comes from the word's own index.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum ArgKind {
    /// `name=value`.
    Plain(u32),
    /// A register: its bank and its number.
    Reg {
        /// The bank, named by the table or not.
        bank: Bank,
        /// The register's number.
        num: u32,
    },
    /// An immediate, already sign-extended when the definitions file calls it
    /// signed, so the renderer prints its minus sign.
    Imm {
        /// Its value.
        value: i64,
    },
    /// A signed relative branch target.
    Addr {
        /// The offset, sign-extended from the field's width.
        offset: i64,
        /// The instruction the branch lands on, when the index is known.
        target: Option<u32>,
    },
    /// A predicate; `None` prints nothing, which is a branch's "always".
    Pred {
        /// The predicate's name, or `None` to print nothing.
        text: Option<String>,
    },
    /// A named value; `None` omits the argument, as a table entry `@` says.
    Enum {
        /// The value's name, or `None` to omit the argument.
        text: Option<String>,
    },
}

/// One argument read out of a matched word.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Arg {
    /// The argument's name, as the definitions file spells it.
    pub name: String,
    /// How it prints.
    pub kind: ArgKind,
    /// How well the page settles this field.
    pub status: Status,
}

/// One run of bits no definition covers.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct RawRun {
    /// The bits, contiguous inside one half.
    pub range: Range,
    /// Their value in the word, which may hold zeros.
    pub value: u32,
}

/// One instruction a definition matched.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Decoded {
    /// The mnemonic of the form that matched.
    pub mnemonic: String,
    /// The arguments, in the order the definitions file lists them.
    pub args: Vec<Arg>,
    /// The bits nothing covered, low half first.
    pub raw: Vec<RawRun>,
}

impl Decoded {
    /// Whether every bit of the word is accounted for.
    pub fn fully_covered(&self) -> bool {
        self.raw.is_empty()
    }
}

/// The decoder: the definitions table it matches words against.
pub struct Decoder<'a> {
    /// The forms, tried in this order.
    table: &'a Table,
}

impl<'a> Decoder<'a> {
    /// Build a decoder over a table.
    pub fn new(table: &'a Table) -> Decoder<'a> {
        Decoder { table }
    }

    /// Decode one word, or return `None` when no form matches.
    ///
    /// The first form whose fixed bits all match wins; later forms are not
    /// tried, so a narrow form must be listed before a broad one.
    pub fn decode(&self, entry: &Entry) -> Option<Decoded> {
        // Try the forms in file order; the first match is the answer.
        let def = self.table.defs.iter().find(|d| d.matches(&entry.word))?;
        Some(self.extract(def, entry))
    }

    /// Read one matched form's arguments and its uncovered bits out of a word.
    fn extract(&self, def: &Def, entry: &Entry) -> Decoded {
        let word = &entry.word;
        let idx = parse_idx(&entry.idx);
        let args = def
            .fields
            .iter()
            .map(|f| self.arg(f, word, idx))
            .collect();
        // Everything the form does not fix and does not name is raw.
        let uncovered = !def.covered64();
        let raw = runs_of(uncovered)
            .into_iter()
            .map(|range| RawRun {
                value: range.extract(word),
                range,
            })
            .collect();
        Decoded {
            mnemonic: def.mnemonic.clone(),
            args,
            raw,
        }
    }

    /// Resolve one argument against the word and the definitions' tables.
    fn arg(&self, field: &Field, word: &Word, idx: Option<u32>) -> Arg {
        let kind = match &field.kind {
            crate::defs::Kind::Plain { .. } => ArgKind::Plain(field.kind.value(word)),
            crate::defs::Kind::Reg { table, .. } => {
                // A bank the table has no name for keeps its number, and the
                // renderer prints it as bank<n>.
                let value = field.kind.bank(word).unwrap_or(0);
                let bank = match self.table.bank_name(table, value) {
                    Some(name) => Bank::Named(name),
                    None => Bank::Unknown(value),
                };
                ArgKind::Reg {
                    bank,
                    num: field.kind.value(word),
                }
            }
            crate::defs::Kind::Imm { signed, .. } => {
                let value = field.kind.value(word);
                // A signed immediate counts from the field's own top bit.
                let value = if *signed {
                    sign_extend(value, field.kind.width())
                } else {
                    i64::from(value)
                };
                ArgKind::Imm { value }
            }
            crate::defs::Kind::Addr { .. } => {
                // The offset is signed from the field's own width, and the
                // target counts from the branch's own index.
                let value = field.kind.value(word);
                let offset = sign_extend(value, field.kind.width());
                let target = idx.and_then(|i| u32::try_from(i64::from(i) + offset).ok());
                ArgKind::Addr { offset, target }
            }
            crate::defs::Kind::Pred { table, .. } => {
                let value = field.kind.value(word);
                // A '-' entry means the value prints nothing; a value the
                // table does not name prints its number.
                let text = match self.table.pred_name(table, value) {
                    Some(name) if name == "-" => None,
                    Some(name) => Some(name),
                    None => Some(format!("pred{value}")),
                };
                ArgKind::Pred { text }
            }
            crate::defs::Kind::Enum { table, .. } => {
                let value = field.kind.value(word);
                // A '@' entry omits the argument; a value the table does not
                // name prints its number.
                let text = match self.table.enum_name(table, value) {
                    Some(name) if name == crate::defs::Table::ENUM_OMIT => None,
                    Some(name) => Some(name),
                    None => Some(value.to_string()),
                };
                ArgKind::Enum { text }
            }
        };
        Arg {
            name: field.name.clone(),
            kind,
            status: field.status,
        }
    }
}

/// Read an input index: decimal when it is all digits (the compiler's listings
/// number instructions in decimal), hex with a 0x prefix or a hex letter.
fn parse_idx(idx: &str) -> Option<u32> {
    if let Some(body) = idx.strip_prefix("0x").or_else(|| idx.strip_prefix("0X")) {
        return u32::from_str_radix(body, 16).ok();
    }
    // The compiler's listings number instructions in decimal; a label with a
    // hex letter (the test list's c0, d0, ...) is read as hex.
    if idx.bytes().all(|b| b.is_ascii_digit()) {
        idx.parse().ok()
    } else {
        u32::from_str_radix(idx, 16).ok()
    }
}

/// Sign-extend a field value from its width, so a branch's top bit reads as
/// negative.
fn sign_extend(value: u32, width: u32) -> i64 {
    if width == 0 || width >= 64 {
        return i64::from(value);
    }
    let top = 1u32 << (width - 1);
    if value & top != 0 {
        // The field's top bit is set: subtract the field's whole range.
        i64::from(value) - (1i64 << width)
    } else {
        i64::from(value)
    }
}

/// One line of a disassembly, before it is rendered.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Line {
    /// A word a definition matched.
    Instruction(Entry, Decoded),
    /// A word no definition matched.
    Unknown(Entry),
    /// The summary that closes a run of unknown words, before the instruction
    /// the stream resynced on.
    Resync {
        /// How many words the run held.
        count: usize,
        /// The index of the instruction the stream landed on.
        idx: String,
        /// Its mnemonic.
        mnemonic: String,
    },
    /// A run of unknown words that reaches the end of the input.
    ResyncEnd {
        /// How many words the run held.
        count: usize,
    },
}

/// Disassemble a whole program, grouping runs of unknown words.
///
/// Every word is decoded; an unknown one never stops the walk. A run of them
/// is printed word by word and then closed by one summary line naming the
/// instruction the stream resynced on.
pub fn disassemble(table: &Table, entries: &[Entry]) -> Vec<Line> {
    let decoder = Decoder::new(table);
    let mut lines = Vec::new();
    // Words seen since the last decoded one: the run being grouped.
    let mut pending: usize = 0;
    for entry in entries {
        match decoder.decode(entry) {
            Some(decoded) => {
                if pending > 0 {
                    lines.push(Line::Resync {
                        count: pending,
                        idx: entry.idx.clone(),
                        mnemonic: decoded.mnemonic.clone(),
                    });
                    pending = 0;
                }
                lines.push(Line::Instruction(entry.clone(), decoded));
            }
            None => {
                pending += 1;
                lines.push(Line::Unknown(entry.clone()));
            }
        }
    }
    // A run that never meets a known word still gets its summary.
    if pending > 0 {
        lines.push(Line::ResyncEnd { count: pending });
    }
    lines
}

/// How many words carry one raw bit group, and which values they hold.
///
/// One group is one raw run: a bit range of a word no definition covers, plus
/// the value that range holds. The same range in different words is one
/// group, counted once per word and sorted by the values it has held.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct RawGroup {
    /// The bit range the words carry.
    pub range: Range,
    /// How many words carried this range.
    pub words: usize,
    /// The values seen, each with how many words held it, most first.
    pub values: Vec<RawValue>,
    /// How many distinct values this range took across all its words.
    pub distinct: usize,
}

/// One value of a raw group, with how many words held it.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct RawValue {
    /// The value the range held.
    pub value: u32,
    /// How many words held this value.
    pub words: usize,
}

/// How many top-level groups the raw report lists.
pub const TOP_GROUPS: usize = 8;

/// How many example values each top group shows.
pub const EXAMPLE_VALUES: usize = 4;

/// The most common raw bit groups of one slice of a disassembly.
///
/// A slice is every word sharing one key: one instruction class (h27-31) or
/// one decoded mnemonic. `.word` words have no mnemonic, so they are counted
/// by class instead, which is why the two reports differ only in their key.
///
/// Memory is bounded by the number of distinct keys times the number of
/// distinct (range, value) pairs seen under one key: a word contributes one
/// entry per raw run it carries, never the whole program at once.
#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct RawReport {
    /// One entry per key, in rising key order.
    pub slices: Vec<RawSlice>,
}

/// The raw groups of one class or mnemonic, the top ones first.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct RawSlice {
    /// What the words share: a class number or a mnemonic.
    pub key: RawKey,
    /// How many words fell in this slice.
    pub words: usize,
    /// How many distinct bit groups the words carried.
    pub groups: usize,
    /// The most common groups, at most [`TOP_GROUPS`] of them.
    pub top: Vec<RawGroup>,
}

/// What a slice's words share: an instruction class, or a mnemonic.
///
/// The derive order puts a class before any mnemonic, so the report lists the
/// classes the `.word` words fell in ahead of the decoded ones.
#[derive(Clone, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub enum RawKey {
    /// An instruction class, h27-31.
    Class(u8),
    /// A decoded mnemonic.
    Mnemonic(String),
}

impl RawKey {
    /// How the key prints in the report's heading.
    pub fn label(&self) -> String {
        match self {
            // The class prints as h27-31, the bits it is read from.
            RawKey::Class(class) => format!("class 0x{class:02x} (h27-31)"),
            RawKey::Mnemonic(name) => format!("mnemonic {name}"),
        }
    }
}

/// Which key a slice is cut by.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum GroupBy {
    /// Cut by instruction class, h27-31.
    Class,
    /// Cut by decoded mnemonic; `.word` words fall back to their class.
    Mnemonic,
}

impl GroupBy {
    /// The key one word falls under.
    ///
    /// A word no definition matched has no mnemonic, so it keeps its class;
    /// that is the only case where the two groupings agree.
    fn key_of(&self, line: &Line) -> Option<RawKey> {
        match line {
            Line::Instruction(entry, decoded) => match self {
                GroupBy::Class => Some(RawKey::Class(entry.word.class())),
                GroupBy::Mnemonic => {
                    Some(RawKey::Mnemonic(decoded.mnemonic.clone()))
                }
            },
            // A .word has no form to take a mnemonic from.
            Line::Unknown(entry) => Some(RawKey::Class(entry.word.class())),
            // The resync lines summarize a run, not a word, and carry no
            // bits of their own to count.
            Line::Resync { .. } | Line::ResyncEnd { .. } => None,
        }
    }
}

/// Tally one word's raw runs into an accumulator.
///
/// The accumulator is a map from key to (range, value) to words; it is kept
/// whole while the walk runs and turned into the report afterwards, so a big
/// input costs one pass and no copy of the words.
#[derive(Default)]
struct RawTally {
    /// Words per key, in rising key order.
    words: BTreeMap<RawKey, usize>,
    /// Words per key per group, in key then range order.
    groups: BTreeMap<RawKey, BTreeMap<Range, BTreeMap<u32, usize>>>,
}

impl RawTally {
    /// Add one word's raw runs.
    fn add(&mut self, key: RawKey, raw: &[RawRun]) {
        *self.words.entry(key.clone()).or_insert(0) += 1;
        let per_key = self.groups.entry(key).or_default();
        // One word carries each range at most once, so one word never counts
        // twice into a group.
        for run in raw {
            *per_key
                .entry(run.range)
                .or_default()
                .entry(run.value)
                .or_insert(0) += 1;
        }
    }
}

/// Build the report from a finished tally.
///
/// Each slice keeps every group it saw for its `groups` count but prints only
/// the [`TOP_GROUPS`] most common, ties broken by the range so the order does
/// not depend on the map's walk order.
fn report_from(tally: RawTally) -> RawReport {
    let mut slices = Vec::new();
    for (key, count) in tally.words {
        let per_key = tally.groups.get(&key);
        let mut groups: Vec<RawGroup> = Vec::new();
        // Every group the words carried, however rare.
        let distinct = per_key.map(|g| g.len()).unwrap_or(0);
        if let Some(per_key) = per_key {
            for (range, values) in per_key {
                let mut value_counts: Vec<RawValue> = values
                    .iter()
                    .map(|(value, words)| RawValue {
                        value: *value,
                        words: *words,
                    })
                    .collect();
                // Most-held first, then the value itself, so the order is
                // the same for two runs that read the same input twice.
                value_counts.sort_by(|a, b| {
                    b.words.cmp(&a.words).then(a.value.cmp(&b.value))
                });
                let words: usize = value_counts.iter().map(|v| v.words).sum();
                groups.push(RawGroup {
                    range: *range,
                    words,
                    distinct: value_counts.len(),
                    values: value_counts,
                });
            }
        }
        // The most common groups first; an equal count falls back to the
        // range's own order, which is rising bit order.
        groups.sort_by(|a, b| {
            b.words.cmp(&a.words).then(a.range.cmp(&b.range))
        });
        let top: Vec<RawGroup> = groups
            .into_iter()
            .take(TOP_GROUPS)
            .map(|group| RawGroup {
                // Only the first few values are worth printing.
                values: group.values.into_iter().take(EXAMPLE_VALUES).collect(),
                distinct: group.distinct,
                words: group.words,
                range: group.range,
            })
            .collect();
        slices.push(RawSlice {
            key,
            words: count,
            groups: distinct,
            top,
        });
    }
    RawReport { slices }
}

/// Counts over a whole disassembly, for `--stats`.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Stats {
    /// How many words fell in each class, indexed by h27-31.
    pub per_class: [usize; 32],
    /// Decoded words whose every bit is covered.
    pub full: usize,
    /// Decoded words that still carry raw bits.
    pub with_raw: usize,
    /// Words no definition matched.
    pub unknown: usize,
    /// Runs of consecutive unknown words.
    pub runs: usize,
    /// The longest such run.
    pub longest_run: usize,
}

impl Stats {
    /// Add one line to the counts.
    pub fn record(&mut self, line: &Line) {
        match line {
            Line::Instruction(entry, decoded) => {
                self.per_class[entry.word.class() as usize] += 1;
                if decoded.fully_covered() {
                    self.full += 1;
                } else {
                    self.with_raw += 1;
                }
            }
            Line::Unknown(entry) => {
                self.per_class[entry.word.class() as usize] += 1;
                self.unknown += 1;
            }
            Line::Resync { count, .. } | Line::ResyncEnd { count } => {
                self.runs += 1;
                if *count > self.longest_run {
                    self.longest_run = *count;
                }
            }
        }
    }

    /// How many words went through the decoder.
    pub fn total(&self) -> usize {
        self.per_class.iter().sum()
    }
}

/// Count a whole disassembly.
pub fn stats(lines: &[Line]) -> Stats {
    let mut stats = Stats::default();
    for line in lines {
        stats.record(line);
    }
    stats
}

/// Count the raw bit groups of a whole disassembly.
///
/// One pass over the lines, one accumulator: the words are never held, only
/// the running counts of each (key, range, value) they carried.
pub fn raw_report(lines: &[Line], by: GroupBy) -> RawReport {
    let mut tally = RawTally::default();
    for line in lines {
        // The resync lines carry no words, so they drop out here.
        let Some(key) = by.key_of(line) else {
            continue;
        };
        match line {
            // A decoded word carries whatever the form left uncovered.
            Line::Instruction(_, decoded) => tally.add(key, &decoded.raw),
            // A .word is nothing but its own bits, so all of it is one group.
            Line::Unknown(entry) => tally.add(
                key,
                &[
                    RawRun {
                        range: Range::new(bits::Half::Low, 0, 31),
                        value: entry.word.low,
                    },
                    RawRun {
                        range: Range::new(bits::Half::High, 0, 31),
                        value: entry.word.high,
                    },
                ],
            ),
            Line::Resync { .. } | Line::ResyncEnd { .. } => {}
        }
    }
    report_from(tally)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn index_is_decimal_unless_it_looks_hex() {
        assert_eq!(parse_idx("0011"), Some(11));
        assert_eq!(parse_idx("13"), Some(13));
        assert_eq!(parse_idx("c0"), Some(0xc0));
        assert_eq!(parse_idx("0x13"), Some(0x13));
        assert_eq!(parse_idx("zz"), None);
    }

    /// A small table: the end nop, a plain nop, and a branch.
    fn table() -> Table {
        Table::parse(
            "\
pred default 0 -
pred default 1 p0
pred default 2 p1
nop_end h27-31=0x1f h20-22=0 h6-8=5 h18=1 end:h18:c
nop h27-31=0x1f h20-22=0 h6-8=5 nosched:h11:c
br h27-31=0x1f h20-22=0 h6-8=1 target:l0-19:addr:c pred:h24-26:pred:c
",
        )
        .unwrap()
    }

    fn entry(idx: &str, low: &str, high: &str) -> Entry {
        Entry {
            idx: idx.to_string(),
            word: Word::parse(low, high).unwrap(),
        }
    }

    /// Decode one word at index 0, for the tests that do not care about the
    /// index.
    fn decode_word(decoder: &Decoder<'_>, word: &Word) -> Option<Decoded> {
        decoder.decode(&entry("0", "00000000", "00000000").with(word))
    }

    #[test]
    fn the_narrow_form_wins() {
        let table = table();
        let decoder = Decoder::new(&table);
        // h18 set matches nop_end, which is listed first.
        let word = Word::parse("00000000", "f8040140").unwrap();
        let decoded = decode_word(&decoder, &word).unwrap();
        assert_eq!(decoded.mnemonic, "nop_end");
        // Without h18 the broad nop takes it.
        let word = Word::parse("00000000", "f8000140").unwrap();
        assert_eq!(decode_word(&decoder, &word).unwrap().mnemonic, "nop");
    }

    #[test]
    fn an_unmatched_word_is_none() {
        let table = table();
        let decoder = Decoder::new(&table);
        // Class 0x0a, which the table knows nothing about.
        let word = Word::parse("a0000200", "50803001").unwrap();
        assert!(decode_word(&decoder, &word).is_none());
    }

    #[test]
    fn arguments_carry_their_status() {
        let table = table();
        let decoder = Decoder::new(&table);
        // (p0) br #-6: the target is l0-19, sign-extended from bit 19.
        let word = Word::parse("000ffffa", "f9000040").unwrap();
        let decoded = decode_word(&decoder, &word).unwrap();
        assert_eq!(decoded.mnemonic, "br");
        let target = decoded.args.iter().find(|a| a.name == "target").unwrap();
        // The 20-bit field sign-extends from bit 19, so the value reads -6.
        match &target.kind {
            ArgKind::Addr { offset, target: t } => {
                assert_eq!(*offset, -6);
                // At index 0 the branch lands before the program, so there
                // is no absolute target.
                assert_eq!(*t, None);
            }
            other => panic!("expected a branch target, got {other:?}"),
        }
        assert_eq!(target.status, Status::Confirmed);
        let pred = decoded.args.iter().find(|a| a.name == "pred").unwrap();
        match &pred.kind {
            ArgKind::Pred { text } => assert_eq!(text.as_deref(), Some("p0")),
            other => panic!("expected a predicate, got {other:?}"),
        }
    }

    #[test]
    fn enum_arguments_name_their_values() {
        let table = Table::parse(
            "enum am 0 a\nenum am 1 l\nenum am 2 @\ndemo h27-31=0x1f mode:h10-11:enum:am:p",
        )
        .unwrap();
        let decoder = Decoder::new(&table);
        let word0 = Word::parse("00000000", "f8000000").unwrap();
        let word1 = Word::parse("00000000", "f8000400").unwrap();
        let word2 = Word::parse("00000000", "f8000800").unwrap();
        let a0 = &decode_word(&decoder, &word0).unwrap().args[0];
        match &a0.kind {
            ArgKind::Enum { text } => assert_eq!(text.as_deref(), Some("a")),
            other => panic!("expected an enum argument, got {other:?}"),
        }
        assert_eq!(a0.status, Status::Probable);
        let a1 = &decode_word(&decoder, &word1).unwrap().args[0];
        match &a1.kind {
            ArgKind::Enum { text } => assert_eq!(text.as_deref(), Some("l")),
            other => panic!("expected an enum argument, got {other:?}"),
        }
        // A table entry of '@' omits the argument.
        let a2 = &decode_word(&decoder, &word2).unwrap().args[0];
        match &a2.kind {
            ArgKind::Enum { text } => assert_eq!(*text, None),
            other => panic!("expected an enum argument, got {other:?}"),
        }
    }

    #[test]
    fn uncovered_bits_come_back_as_runs() {
        let table = table();
        let decoder = Decoder::new(&table);
        // A plain nop: the class, the group and the op are fixed, h11 named.
        let word = Word::parse("00000000", "f8000140").unwrap();
        let decoded = decode_word(&decoder, &word).unwrap();
        assert_eq!(decoded.mnemonic, "nop");
        // The whole low word, and the high word's gaps around the fixed
        // group and op, are covered by nothing.
        assert!(!decoded.fully_covered());
        let names: Vec<String> = decoded.raw.iter().map(|r| r.range.to_string()).collect();
        assert_eq!(
            names,
            vec!["l0-31", "h0-5", "h9-10", "h12-19", "h23-26"],
            "{names:?}"
        );
        // h11 is named, so it splits the run above it.
        assert!(!names.contains(&"h11-11".to_string()), "{names:?}");
    }

    #[test]
    fn a_fully_covered_word_has_no_raw() {
        let table = Table::parse("tiny h27-31=0x1f h6-8=5 a:l0-31:g b:h0-31:g").unwrap();
        let decoder = Decoder::new(&table);
        let word = Word::parse("deadbeef", "f8000140").unwrap();
        let decoded = decode_word(&decoder, &word).unwrap();
        assert!(decoded.fully_covered());
        assert!(decoded.raw.is_empty());
    }

    #[test]
    fn raw_values_are_the_bits_they_hold() {
        let table = Table::parse("tiny h27-31=0x1f h6-8=5 a:l0-31:g").unwrap();
        let decoder = Decoder::new(&table);
        // l0-31 is covered by 'a', so only the high word's gaps are raw.
        let word = Word::parse("00000000", "f8000140").unwrap();
        let decoded = decode_word(&decoder, &word).unwrap();
        // h6-8 fixed, h0-5 and h9-31 raw; h8 is set, h6 and h7 are not.
        let low_run = decoded
            .raw
            .iter()
            .find(|r| r.range.hi == 5 && r.range.lo == 0)
            .unwrap();
        assert_eq!(low_run.value, 0);
    }

    #[test]
    fn a_run_of_unknown_words_is_grouped() {
        let table = table();
        let entries = vec![
            entry("0", "00000000", "f8000140"), // nop
            entry("1", "a0000200", "50803001"), // unknown
            entry("2", "b000480a", "a8820886"), // unknown
            entry("3", "00000006", "f9000040"), // br
        ];
        let lines = disassemble(&table, &entries);
        assert_eq!(lines.len(), 5);
        assert!(matches!(lines[0], Line::Instruction(_, _)));
        assert!(matches!(lines[1], Line::Unknown(_)));
        assert!(matches!(lines[2], Line::Unknown(_)));
        match &lines[3] {
            Line::Resync { count, idx, mnemonic } => {
                assert_eq!(*count, 2);
                assert_eq!(idx, "3");
                assert_eq!(mnemonic, "br");
            }
            other => panic!("expected a resync, got {other:?}"),
        }
        assert!(matches!(lines[4], Line::Instruction(_, _)));
    }

    #[test]
    fn a_trailing_run_still_gets_a_summary() {
        let table = table();
        let entries = vec![
            entry("0", "00000000", "f8000140"),
            entry("1", "a0000200", "50803001"),
            entry("2", "b000480a", "a8820886"),
        ];
        let lines = disassemble(&table, &entries);
        match lines.last().unwrap() {
            Line::ResyncEnd { count } => assert_eq!(*count, 2),
            other => panic!("expected a trailing resync, got {other:?}"),
        }
    }

    #[test]
    fn every_word_is_decoded_or_reported() {
        // An unknown word never stops the walk: the input keeps going.
        let table = table();
        let entries = vec![
            entry("0", "a0000200", "50803001"),
            entry("1", "00000000", "f8000140"),
        ];
        let lines = disassemble(&table, &entries);
        assert_eq!(lines.len(), 3);
        assert!(matches!(lines[0], Line::Unknown(_)));
    }

    #[test]
    fn stats_count_classes_and_runs() {
        let table = table();
        let entries = vec![
            entry("0", "00000000", "f8000140"), // class 0x1f, raw bits
            entry("1", "a0000200", "50803001"), // class 0x0a, unknown
            entry("2", "b000480a", "a8820886"), // class 0x15, unknown
            entry("3", "00000006", "f9000040"), // class 0x1f, raw bits
        ];
        let s = stats(&disassemble(&table, &entries));
        assert_eq!(s.total(), 4);
        assert_eq!(s.per_class[0x1f], 2);
        assert_eq!(s.per_class[0x0a], 1);
        assert_eq!(s.per_class[0x15], 1);
        assert_eq!(s.unknown, 2);
        assert_eq!(s.with_raw, 2);
        assert_eq!(s.full, 0);
        assert_eq!(s.runs, 1);
        assert_eq!(s.longest_run, 2);
    }

    /// The slice whose words carry the key, for the report tests.
    fn slice_of<'a>(report: &'a RawReport, key: RawKey) -> &'a RawSlice {
        report
            .slices
            .iter()
            .find(|s| s.key == key)
            .unwrap_or_else(|| panic!("no slice for {key:?} in {report:?}"))
    }

    /// The group of one range, for the tests that look at one group only.
    fn group_of<'a>(slice: &'a RawSlice, range: &str) -> &'a RawGroup {
        let want = Range::parse(range).unwrap();
        slice
            .top
            .iter()
            .find(|g| g.range == want)
            .unwrap_or_else(|| panic!("no group {range} in {slice:?}"))
    }

    #[test]
    fn raw_groups_count_words_and_values() {
        // Two nops: they share every raw run, but l0-31 differs between them.
        let table = table();
        let entries = vec![
            entry("0", "00000000", "f8000140"),
            entry("1", "000000ff", "f8000140"),
        ];
        let report = raw_report(&disassemble(&table, &entries), GroupBy::Class);
        let slice = slice_of(&report, RawKey::Class(0x1f));
        assert_eq!(slice.words, 2);
        // h0-5 is raw in both and reads 0 in both, so it is one group with
        // one value over two words.
        let shared = group_of(slice, "h0-5");
        assert_eq!(shared.words, 2);
        assert_eq!(shared.distinct, 1);
        assert_eq!(shared.values.len(), 1);
        assert_eq!(shared.values[0].value, 0);
        assert_eq!(shared.values[0].words, 2);
        // l0-31 is raw in both but holds two different values.
        let varied = group_of(slice, "l0-31");
        assert_eq!(varied.words, 2);
        assert_eq!(varied.distinct, 2);
        // The most-held value comes first.
        assert_eq!(varied.values[0].words, 1);
    }

    #[test]
    fn raw_groups_sort_by_how_many_words_carry_them() {
        // Three words in class 0x1f: two nops and a br. h0-5 is raw in all
        // three, h23-26 only in the two nops, so h0-5 must come first.
        let table = table();
        let entries = vec![
            entry("0", "00000000", "f8000140"),
            entry("1", "00000000", "f8000140"),
            entry("2", "00000006", "f9000040"),
        ];
        let report = raw_report(&disassemble(&table, &entries), GroupBy::Class);
        let slice = slice_of(&report, RawKey::Class(0x1f));
        assert_eq!(slice.top[0].range, Range::parse("h0-5").unwrap());
        assert_eq!(slice.top[0].words, 3);
        // Ties keep the rising-bit order, so l0-31 comes before h9-10.
        assert_eq!(slice.top[1].range, Range::parse("l0-31").unwrap());
        assert_eq!(slice.top[1].words, 2);
    }

    #[test]
    fn the_report_lists_at_most_the_top_groups() {
        // The test table's plain nop leaves five raw runs; ask for fewer and
        // the rarest must drop out.
        let table = table();
        let entries = vec![entry("0", "00000000", "f8000140")];
        let report = raw_report(&disassemble(&table, &entries), GroupBy::Class);
        let slice = slice_of(&report, RawKey::Class(0x1f));
        // Every group is counted...
        assert_eq!(slice.groups, 5);
        // ...but only the top ones are kept, and their values are trimmed.
        assert_eq!(slice.top.len(), TOP_GROUPS.min(slice.groups));
        assert!(slice.top[0].values.len() <= EXAMPLE_VALUES);
    }

    #[test]
    fn a_word_with_no_form_is_its_own_two_groups() {
        // A .word has no mnemonic, so it keeps its class and every bit of it
        // is raw: one group per half.
        let table = table();
        let entries = vec![entry("0", "12345678", "10803001")];
        let report = raw_report(&disassemble(&table, &entries), GroupBy::Class);
        let slice = slice_of(&report, RawKey::Class(0x02));
        assert_eq!(slice.words, 1);
        assert_eq!(slice.groups, 2);
        assert_eq!(group_of(slice, "l0-31").values[0].value, 0x1234_5678);
        assert_eq!(group_of(slice, "h0-31").values[0].value, 0x1080_3001);
    }

    #[test]
    fn by_mnemonic_cuts_the_same_words_differently() {
        // A nop and a br share a class; cut by mnemonic they are two slices,
        // cut by class one.
        let table = table();
        let entries = vec![
            entry("0", "00000000", "f8000140"),
            entry("1", "00000006", "f9000040"),
        ];
        let lines = disassemble(&table, &entries);
        let by_class = raw_report(&lines, GroupBy::Class);
        assert_eq!(by_class.slices.len(), 1);
        let by_mnemonic = raw_report(&lines, GroupBy::Mnemonic);
        assert_eq!(by_mnemonic.slices.len(), 2);
        let nop = slice_of(&by_mnemonic, RawKey::Mnemonic("nop".to_string()));
        let br = slice_of(&by_mnemonic, RawKey::Mnemonic("br".to_string()));
        assert_eq!(nop.words, 1);
        assert_eq!(br.words, 1);
        // The two forms cover different bits, so each keeps its own groups:
        // the nop's whole low word is raw, the branch's is only l20-31.
        assert!(nop.top.iter().any(|g| g.range == Range::parse("l0-31").unwrap()));
        assert!(
            br.top.iter().any(|g| g.range == Range::parse("l20-31").unwrap()),
            "{:?}",
            br.top
        );
    }

    #[test]
    fn a_by_mnemonic_word_with_no_form_keeps_its_class() {
        // .word has no mnemonic to group by, so both cuts agree on it.
        let table = table();
        let entries = vec![
            entry("0", "12345678", "10803001"),
            entry("1", "00000000", "f8000140"),
        ];
        let lines = disassemble(&table, &entries);
        let by_mnemonic = raw_report(&lines, GroupBy::Mnemonic);
        let unknown = slice_of(&by_mnemonic, RawKey::Class(0x02));
        assert_eq!(unknown.words, 1);
        assert_eq!(
            slice_of(&by_mnemonic, RawKey::Mnemonic("nop".to_string())).words,
            1
        );
    }

    #[test]
    fn the_resync_lines_add_no_groups() {
        // The summary lines describe a run, not a word, so they must not
        // count as words of their own.
        let table = table();
        let entries = vec![
            entry("0", "a0000200", "50803001"),
            entry("1", "b000480a", "a8820886"),
            entry("2", "00000000", "f8000140"),
        ];
        let lines = disassemble(&table, &entries);
        // Two unknowns, a resync, then the nop: four lines, three words.
        assert_eq!(lines.len(), 4);
        let report = raw_report(&lines, GroupBy::Class);
        let words: usize = report.slices.iter().map(|s| s.words).sum();
        assert_eq!(words, 3);
    }
}
