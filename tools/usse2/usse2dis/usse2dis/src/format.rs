// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! Rendering a disassembly as text.
//!
//! A decoded word prints as
//!
//! ```text
//! IDX  LOW HIGH  mnemonic arg=val, arg=val ... raw[l19-27]=0x..
//! ```
//!
//! with `~` after a probable value and `?` after a guessed one, and one
//! `raw[...]` item per run of bits no definition covers. A word nothing
//! matched prints as `.word LOW HIGH ; class 0xNN`, and a run of those is
//! closed by one summary line naming the instruction the stream resynced on.

use crate::decode::{
    Arg, ArgKind, Bank, Decoded, Entry, Line, RawGroup, RawReport, RawSlice, Stats,
};

/// Render one decoded instruction.
///
/// The arguments keep the order the definitions file lists them; each carries
/// its status as a trailing `~` or `?`. The uncovered bits follow, one item
/// per run, so no bit of the word is left out.
pub fn instruction(entry: &Entry, decoded: &Decoded) -> String {
    let mut out = format!(
        "{}  {:08x} {:08x}  {}",
        entry.idx, entry.word.low, entry.word.high, decoded.mnemonic
    );
    // Arguments and raw runs share one comma-separated list.
    let mut first = true;
    for arg in &decoded.args {
        // A predicate the table calls "always" prints nothing at all.
        let Some(text) = argument(arg) else {
            continue;
        };
        out.push_str(&if first {
            first = false;
            format!(" {text}")
        } else {
            format!(", {text}")
        });
    }
    for run in &decoded.raw {
        out.push_str(&if first {
            first = false;
            format!(" raw[{}]=0x{:x}", run.range, run.value)
        } else {
            format!(", raw[{}]=0x{:x}", run.range, run.value)
        });
    }
    out
}

/// Render one argument, or `None` when it prints nothing.
///
/// The status mark goes after the value. A register whose bank the table has
/// no name for prints its bank number, `bank5:12`.
fn argument(arg: &Arg) -> Option<String> {
    let mark = arg.status.marker();
    let text = match &arg.kind {
        ArgKind::Plain(value) => format!("{}={value}{mark}", arg.name),
        ArgKind::Reg { bank, num } => match bank {
            Bank::Named(name) => format!("{name}{num}{mark}"),
            Bank::Unknown(value) => format!("bank{value}:{num}{mark}"),
        },
        ArgKind::Imm { value } => format!("#{value}{mark}"),
        ArgKind::Addr { offset, target } => match target {
            Some(t) => format!("{offset} (-> {t}){mark}"),
            None => format!("{offset}{mark}"),
        },
        ArgKind::Pred { text: Some(name) } => format!("{name}{mark}"),
        // A branch's "always" predicate prints nothing.
        ArgKind::Pred { text: None } => return None,
        ArgKind::Enum { text: Some(text) } => format!("{}={text}{mark}", arg.name),
        // A table entry of '@' omits the whole argument.
        ArgKind::Enum { text: None } => return None,
    };
    Some(text)
}

/// Render one word no definition matched.
///
/// The class is h27-31, so a word of an unknown class still says which class
/// it belongs to.
pub fn unknown(entry: &Entry) -> String {
    format!(
        ".word {:08x} {:08x} ; class 0x{:02x}",
        entry.word.low,
        entry.word.high,
        entry.word.class()
    )
}

/// Render the summary that closes a run of unknown words.
pub fn resync(count: usize, idx: &str, mnemonic: &str) -> String {
    format!("; {count} unknown words, resync at IDX {idx} {mnemonic}")
}

/// Render the summary of a run of unknown words that reaches the end.
pub fn resync_end(count: usize) -> String {
    format!("; {count} unknown words, resync at end of input")
}

/// Render one line of a disassembly.
pub fn render(line: &Line) -> String {
    match line {
        Line::Instruction(entry, decoded) => instruction(entry, decoded),
        Line::Unknown(entry) => unknown(entry),
        Line::Resync {
            count,
            idx,
            mnemonic,
        } => resync(*count, idx, mnemonic),
        Line::ResyncEnd { count } => resync_end(*count),
    }
}

/// Render the `--stats` summary.
///
/// Counts per class first, then how the words split between fully covered,
/// carrying raw bits and unmatched, and finally the runs of unknown words.
/// The raw bit groups follow when the caller asked for them.
pub fn stats_text(stats: &Stats) -> String {
    let mut out = String::new();
    out.push_str("; stats\n");
    out.push_str(&format!(";   fully covered {}\n", stats.full));
    out.push_str(&format!(";   with raw bits {}\n", stats.with_raw));
    out.push_str(&format!(";   .word {}\n", stats.unknown));
    out.push_str(&format!(
        ";   unknown runs {}, longest {}\n",
        stats.runs, stats.longest_run
    ));
    // Only the classes that appeared, in rising order.
    for (class, count) in stats.per_class.iter().enumerate().filter(|(_, c)| **c > 0) {
        out.push_str(&format!(";   class 0x{class:02x} {count}\n"));
    }
    out.push_str(&format!(";   total {}\n", stats.total()));
    out
}

/// Render the header line the raw group report opens with.
///
/// One line: how many words went through, how they split, and the share that
/// came out fully covered. The share is of every word, so a program with many
/// `.word` reads low, which is the point.
pub fn report_header(stats: &Stats) -> String {
    // Of the whole input, not of the decoded words only.
    let share = if stats.total() == 0 {
        0
    } else {
        stats.full * 100 / stats.total()
    };
    format!(
        "; total {n} words: {full} fully decoded, {raw} with raw bits, \
         {unknown} .word ({share}% fully decoded)",
        n = stats.total(),
        full = stats.full,
        raw = stats.with_raw,
        unknown = stats.unknown,
        share = share,
    )
}

/// Render one raw bit group, one line per group.
///
/// The group's bit range and how many words carry it come first, then how
/// many distinct values it took, then the examples the tally kept (at most
/// `decode::EXAMPLE_VALUES` of them) with their own counts.
pub fn raw_group(group: &RawGroup) -> String {
    let examples = group
        .values
        .iter()
        .map(|value| format!("0x{:x}({})", value.value, value.words))
        .collect::<Vec<_>>()
        .join(" ");
    format!(
        ";     raw[{range}] words {words}, {distinct} values: {examples}",
        range = group.range,
        words = group.words,
        distinct = group.distinct,
        examples = examples,
    )
}

/// Render one class or mnemonic slice of the raw group report.
///
/// The heading says what the words share and how many there were; the groups
/// follow, most common first.
pub fn raw_slice(slice: &RawSlice) -> String {
    let mut out = format!(
        ";   {} -- {} words, {} groups\n",
        slice.key.label(),
        slice.words,
        slice.groups
    );
    for group in &slice.top {
        out.push_str(&raw_group(group));
        out.push('\n');
    }
    out
}

/// Render the whole raw bit group report.
///
/// The header first, then one section per slice. A `.word` carries every bit
/// of its two halves as raw, so its groups are the halves themselves; that is
/// what makes an unknown class easy to pick out.
pub fn report_text(stats: &Stats, report: &RawReport) -> String {
    let mut out = String::new();
    out.push_str("; raw bit groups\n");
    out.push_str(&report_header(stats));
    out.push('\n');
    for slice in &report.slices {
        out.push_str(&raw_slice(slice));
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::bits::Word;
    use crate::defs::Status;

    fn entry(idx: &str, low: &str, high: &str) -> Entry {
        Entry {
            idx: idx.to_string(),
            word: Word::parse(low, high).unwrap(),
        }
    }

    #[test]
    fn renders_an_instruction_with_its_args() {
        let decoded = Decoded {
            mnemonic: "nop".to_string(),
            args: vec![
                crate::decode::Arg {
                    name: "end".to_string(),
                    kind: ArgKind::Plain(1),
                    status: Status::Confirmed,
                },
                crate::decode::Arg {
                    name: "nosched".to_string(),
                    kind: ArgKind::Plain(0),
                    status: Status::Probable,
                },
            ],
            raw: vec![],
        };
        let line = instruction(&entry("3", "00000000", "f8040140"), &decoded);
        assert_eq!(line, "3  00000000 f8040140  nop end=1, nosched=0~");
    }

    #[test]
    fn a_guessed_value_carries_a_question() {
        let decoded = Decoded {
            mnemonic: "limm".to_string(),
            args: vec![crate::decode::Arg {
                name: "dst".to_string(),
                kind: ArgKind::Plain(124),
                status: Status::Guessed,
            }],
            raw: vec![],
        };
        let line = instruction(&entry("0", "0f800c00", "fca00000"), &decoded);
        assert_eq!(line, "0  0f800c00 fca00000  limm dst=124?");
    }

    #[test]
    fn raw_runs_print_after_the_args() {
        let decoded = Decoded {
            mnemonic: "nop".to_string(),
            args: vec![],
            raw: vec![
                crate::decode::RawRun {
                    range: crate::bits::Range::parse("l0-31").unwrap(),
                    value: 0,
                },
                crate::decode::RawRun {
                    range: crate::bits::Range::parse("h23-26").unwrap(),
                    value: 0xe,
                },
            ],
        };
        let line = instruction(&entry("0", "00000000", "f8000140"), &decoded);
        assert_eq!(line, "0  00000000 f8000140  nop raw[l0-31]=0x0, raw[h23-26]=0xe");
    }

    #[test]
    fn renders_an_unknown_word_with_its_class() {
        let line = unknown(&entry("7", "a0000200", "50803001"));
        assert_eq!(line, ".word a0000200 50803001 ; class 0x0a");
    }

    #[test]
    fn renders_the_resync_summary() {
        assert_eq!(
            resync(2, "3", "br"),
            "; 2 unknown words, resync at IDX 3 br"
        );
        assert_eq!(
            resync_end(2),
            "; 2 unknown words, resync at end of input"
        );
    }

    #[test]
    fn renders_the_stats_summary() {
        let mut stats = Stats::default();
        stats.record(&Line::Unknown(entry("0", "a0000200", "50803001")));
        stats.record(&Line::Unknown(entry("1", "b000480a", "a8820886")));
        stats.record(&Line::Resync {
            count: 2,
            idx: "2".to_string(),
            mnemonic: "br".to_string(),
        });
        let text = stats_text(&stats);
        assert!(text.contains(";   .word 2"), "{text}");
        assert!(text.contains("unknown runs 1, longest 2"), "{text}");
        assert!(text.contains("class 0x0a"), "{text}");
        assert!(text.contains("class 0x15"), "{text}");
    }

    /// A decoded word whose only raw run is `h0-5`, holding 0.
    fn raw_decoded(value: u32) -> Decoded {
        Decoded {
            mnemonic: "nop".to_string(),
            args: vec![],
            raw: vec![crate::decode::RawRun {
                range: crate::bits::Range::parse("h0-5").unwrap(),
                value,
            }],
        }
    }

    #[test]
    fn renders_the_header_with_its_share() {
        let mut stats = Stats::default();
        stats.record(&Line::Instruction(
            entry("0", "00000000", "f8000140"),
            raw_decoded(0),
        ));
        stats.record(&Line::Unknown(entry("1", "12345678", "10803001")));
        // One of the two words is fully decoded: 50%.
        assert_eq!(
            report_header(&stats),
            "; total 2 words: 0 fully decoded, 1 with raw bits, 1 .word (0% fully decoded)"
        );
        // An empty input divides by nothing and reads 0%.
        assert_eq!(
            report_header(&Stats::default()),
            "; total 0 words: 0 fully decoded, 0 with raw bits, 0 .word (0% fully decoded)"
        );
    }

    #[test]
    fn the_share_counts_every_word() {
        let mut stats = Stats::default();
        // Two fully covered words and two raw ones: half of the whole.
        let full = Decoded {
            mnemonic: "tiny".to_string(),
            args: vec![],
            raw: vec![],
        };
        stats.record(&Line::Instruction(entry("0", "00000000", "f8000140"), full.clone()));
        stats.record(&Line::Instruction(entry("1", "00000000", "f8000140"), full));
        stats.record(&Line::Instruction(
            entry("2", "00000000", "f8000140"),
            raw_decoded(0),
        ));
        stats.record(&Line::Instruction(
            entry("3", "00000000", "f8000140"),
            raw_decoded(0),
        ));
        assert!(report_header(&stats).contains("(50% fully decoded)"));
    }

    #[test]
    fn renders_one_group_with_its_examples() {
        let group = crate::decode::RawGroup {
            range: crate::bits::Range::parse("l19-27").unwrap(),
            words: 5,
            distinct: 2,
            values: vec![
                crate::decode::RawValue {
                    value: 0x5,
                    words: 3,
                },
                crate::decode::RawValue {
                    value: 0x0,
                    words: 2,
                },
            ],
        };
        // The examples keep the order the tally gave them: most-held first.
        assert_eq!(
            raw_group(&group),
            ";     raw[l19-27] words 5, 2 values: 0x5(3) 0x0(2)"
        );
    }

    #[test]
    fn renders_a_slice_heading_and_its_groups() {
        let slice = crate::decode::RawSlice {
            key: crate::decode::RawKey::Class(0x07),
            words: 4,
            groups: 3,
            top: vec![crate::decode::RawGroup {
                range: crate::bits::Range::parse("l19-27").unwrap(),
                words: 4,
                distinct: 1,
                values: vec![crate::decode::RawValue {
                    value: 0x1,
                    words: 4,
                }],
            }],
        };
        assert_eq!(
            raw_slice(&slice),
            ";   class 0x07 (h27-31) -- 4 words, 3 groups\n\
             ;     raw[l19-27] words 4, 1 values: 0x1(4)\n"
        );
        // A mnemonic slice says which one.
        let named = crate::decode::RawSlice {
            key: crate::decode::RawKey::Mnemonic("fma".to_string()),
            ..slice
        };
        assert!(raw_slice(&named).starts_with(";   mnemonic fma --"), "{named:?}");
    }

    #[test]
    fn renders_the_whole_raw_report() {
        let mut stats = Stats::default();
        let mut report = crate::decode::RawReport { slices: vec![] };
        stats.record(&Line::Instruction(
            entry("0", "00000000", "f8000140"),
            raw_decoded(0),
        ));
        report.slices.push(crate::decode::RawSlice {
            key: crate::decode::RawKey::Class(0x1f),
            words: 1,
            groups: 1,
            top: vec![crate::decode::RawGroup {
                range: crate::bits::Range::parse("h0-5").unwrap(),
                words: 1,
                distinct: 1,
                values: vec![crate::decode::RawValue {
                    value: 0,
                    words: 1,
                }],
            }],
        });
        let text = report_text(&stats, &report);
        // The header opens it, then the slice, then the group.
        let lines: Vec<&str> = text.lines().collect();
        assert_eq!(lines[0], "; raw bit groups");
        assert!(lines[1].starts_with("; total 1 words:"), "{}", lines[1]);
        assert!(lines[2].contains("class 0x1f"), "{}", lines[2]);
        assert!(lines[3].contains("raw[h0-5]"), "{}", lines[3]);
    }
}
