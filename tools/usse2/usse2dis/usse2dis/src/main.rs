// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! usse2dis: a table-driven disassembler for USSE2, the SGX544's shader ISA.
//!
//! Every instruction is one 64-bit word, written as two 32-bit hex halves,
//! LOW then HIGH. The forms live in a definitions file (`usse2.def`); this
//! binary reads it, decodes each word on its own, and prints what it knows.
//!
//! ```text
//! usse2dis [--stats] [--by-mnemonic] [--defs FILE] [FILE...]
//! usse2dis --scan-mesa XML [--asm FILE] [--disasm FILE] [--defs FILE]
//!          [--scan-mesa-json]
//! ```
//!
//! The input is lines of `IDX LOW HIGH`: LOW and HIGH in hex, IDX in decimal
//! (hex with 0x or a hex letter); anything else on a line is
//! skipped, so a usse2c output file works as it stands. With no FILE the words
//! come from standard input. `--stats` adds a summary of classes, coverage and
//! the runs of words nothing matched, plus the most common raw bit groups
//! under each class; `--by-mnemonic` cuts those groups by decoded mnemonic
//! instead, which is the list of decoding questions a corpus leaves open.
//!
//! `--scan-mesa XML` instead compares the two instruction tables, both ways.
//! It parses the Mesa isaspec description (`sgx2.xml`) into its instruction
//! forms and fields, generates sample words for every C form (fixed bits,
//! each field at 0 and its maximum, and small enum values, capped per form)
//! and decodes them with the Rust table: an unknown instruction, a mnemonic
//! mismatch, an unknown variation (missing field or enum value), or an
//! informational Rust-only field. With `--disasm PATH` the words are also run
//! through the C disassembler (`sgx2-disasm -x -w`) in one batch and words C
//! rejects are dropped. It then generates sample words for every Rust form
//! (fixed bits, each field at 0 and its maximum, and its named bank and
//! predicate values), runs them through the same C disassembler, and reports
//! Rust-only instructions, mnemonic mismatches and Rust-only variations,
//! each Rust-only finding carrying its Rust field's status. `--scan-mesa-json`
//! prints the same report as JSON. `--asm` is accepted for the documented
//! interface; the scan only runs the disassembler.

mod bits;
mod decode;
mod defs;
mod format;
mod mesa;
mod scan;
mod xml;

use std::env;
use std::fs;
use std::io::{self, Read, Write};
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use bits::Word;
use decode::{disassemble, raw_report, stats, Entry, GroupBy};
use defs::Table;

/// What the command line asked for.
struct Args {
    /// The definitions file, when one was named.
    defs: Option<PathBuf>,
    /// Whether to print the summary after the disassembly.
    want_stats: bool,
    /// Whether `--stats` cuts its raw groups by mnemonic instead of class.
    by_mnemonic: bool,
    /// The input files; empty means standard input.
    files: Vec<PathBuf>,
    /// The Mesa XML description to scan, when `--scan-mesa` was given.
    scan_mesa: Option<PathBuf>,
    /// Whether to print the scan report as JSON.
    scan_mesa_json: bool,
    /// The C disassembler the scan runs its words through.
    disasm: Option<PathBuf>,
}

/// Parse the command line.
fn parse_args(argv: &[String]) -> Result<Args, String> {
    let mut args = Args {
        defs: None,
        want_stats: false,
        by_mnemonic: false,
        files: Vec::new(),
        scan_mesa: None,
        scan_mesa_json: false,
        disasm: None,
    };
    let mut i = 1;
    while i < argv.len() {
        match argv[i].as_str() {
            "--stats" => args.want_stats = true,
            // The cut only means something inside --stats.
            "--by-mnemonic" => args.by_mnemonic = true,
            "--defs" => {
                i += 1;
                let path = argv
                    .get(i)
                    .ok_or_else(|| "--defs needs a file".to_string())?;
                args.defs = Some(PathBuf::from(path));
            }
            "--scan-mesa" => {
                i += 1;
                let path = argv
                    .get(i)
                    .ok_or_else(|| "--scan-mesa needs a file".to_string())?;
                args.scan_mesa = Some(PathBuf::from(path));
            }
            "--scan-mesa-json" => args.scan_mesa_json = true,
            "--disasm" => {
                i += 1;
                let path = argv
                    .get(i)
                    .ok_or_else(|| "--disasm needs a file".to_string())?;
                args.disasm = Some(PathBuf::from(path));
            }
            "--asm" => {
                i += 1;
                // Accepted for the documented interface; the scan only runs
                // the disassembler.
                argv.get(i)
                    .ok_or_else(|| "--asm needs a file".to_string())?;
            }
            "--help" | "-h" => {
                print_usage();
                return Err(String::new());
            }
            other if other.starts_with('-') => {
                return Err(format!("unknown option '{other}'"));
            }
            other => args.files.push(PathBuf::from(other)),
        }
        i += 1;
    }
    Ok(args)
}

/// Print how to run the tool.
fn print_usage() {
    println!(
        "usage: usse2dis [--stats] [--by-mnemonic] [--defs FILE] [FILE...]"
    );
    println!(
        "       usse2dis --scan-mesa XML [--asm FILE] [--disasm FILE] [--defs FILE] [--scan-mesa-json]"
    );
    println!();
    println!("  --stats       print a summary of classes, coverage and unknown runs,");
    println!("                and the most common raw bit groups under each class");
    println!("  --by-mnemonic cut those raw groups by decoded mnemonic; .word keeps its class");
    println!("  --defs FILE   read the instruction forms from FILE");
    println!("  --scan-mesa XML");
    println!("                compare the Mesa isaspec description XML against the Rust");
    println!("                table, in both directions, and print the findings");
    println!("  --asm FILE    accepted for the documented interface; unused");
    println!("  --disasm FILE run sample words through the C disassembler (sgx2-disasm -x -w)");
    println!("  --scan-mesa-json");
    println!("                print the scan report as JSON");
    println!();
    println!("The input is lines of 'IDX LOW HIGH': words in hex, IDX in decimal (hex with 0x or a hex letter); other lines are skipped.");
    println!("With no FILE the words come from standard input.");
}

/// Find the definitions file: the one named, else `usse2.def` beside the
/// binary, else one in the working directory.
fn find_defs(named: Option<&Path>) -> Result<PathBuf, String> {
    if let Some(path) = named {
        return Ok(path.to_path_buf());
    }
    // The binary lives in target/<profile>/, so the file beside it is the one
    // a developer would have put there; the working directory comes first.
    let mut candidates: Vec<PathBuf> = vec![PathBuf::from("usse2.def")];
    if let Ok(exe) = env::current_exe() {
        if let Some(dir) = exe.parent() {
            candidates.push(dir.join("usse2.def"));
        }
    }
    for path in &candidates {
        if path.is_file() {
            return Ok(path.clone());
        }
    }
    Err(format!(
        "no usse2.def found (looked in {}); name one with --defs",
        candidates
            .iter()
            .map(|p| p.display().to_string())
            .collect::<Vec<_>>()
            .join(", ")
    ))
}

/// Read one input file into words.
///
/// A line is a word when it holds exactly three fields and the last two are
/// hex; usse2c's `name`, `stage`, `main`, `sec` and `param` lines are not, so
/// they are skipped and a bare list of words works as an input too.
fn read_entries(text: &str) -> Vec<Entry> {
    let mut entries = Vec::new();
    for line in text.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let mut fields = trimmed.split_whitespace();
        let (Some(idx), Some(low), Some(high)) = (
            fields.next(),
            fields.next(),
            fields.next(),
        ) else {
            continue;
        };
        // A word line holds exactly three fields; usse2c's param lines hold
        // more, and those are not words.
        if fields.next().is_some() {
            continue;
        }
        // A word is two 32-bit halves; anything else on the line is not one.
        if let Ok(word) = Word::parse(low, high) {
            entries.push(Entry {
                idx: idx.to_string(),
                word,
            });
        }
    }
    entries
}

/// Read every input file, or standard input when none was named.
///
/// An unreadable file is a warning on stderr, not a stop: a corpus of a few
/// hundred files usually holds one that is empty, a directory, or not ours,
/// and the words that did read are still worth disassembling. Standard input
/// is different -- there is nothing to fall back on, so it stays an error.
fn read_input(files: &[PathBuf]) -> Result<String, String> {
    if files.is_empty() {
        let mut text = String::new();
        io::stdin()
            .read_to_string(&mut text)
            .map_err(|e| format!("cannot read standard input: {e}"))?;
        return Ok(text);
    }
    let mut text = String::new();
    let mut skipped = 0;
    for path in files {
        match fs::read_to_string(path) {
            Ok(body) => text.push_str(&body),
            Err(e) => {
                eprintln!("usse2dis: skipping {}: {e}", path.display());
                skipped += 1;
            }
        }
    }
    // Every file unreadable leaves nothing to work on; say so plainly.
    if skipped == files.len() {
        return Err(format!(
            "none of the {} input files could be read",
            files.len()
        ));
    }
    Ok(text)
}

/// Run the tool; the exit code says whether it could.
fn run(args: Args) -> Result<(), String> {
    let defs_path = find_defs(args.defs.as_deref())?;
    let table = Table::load(&defs_path)?;
    if let Some(xml_path) = &args.scan_mesa {
        if !args.files.is_empty() {
            return Err("FILE arguments are not used with --scan-mesa".to_string());
        }
        let isa = mesa::MesaIsa::load(xml_path)?;
        let report = scan::scan_all(&isa, &table, args.disasm.as_deref())?;
        let out = io::stdout();
        if args.scan_mesa_json {
            write!(out.lock(), "{}", scan::report_json(&report))
                .map_err(|e| format!("cannot write: {e}"))?;
        } else {
            write!(out.lock(), "{}", scan::report_text(&report))
                .map_err(|e| format!("cannot write: {e}"))?;
        }
        return Ok(());
    }
    if args.scan_mesa_json {
        return Err("--scan-mesa-json needs --scan-mesa XML".to_string());
    }
    let text = read_input(&args.files)?;
    let entries = read_entries(&text);
    let lines = disassemble(&table, &entries);

    let out = io::stdout();
    for line in &lines {
        writeln!(out.lock(), "{}", format::render(line))
            .map_err(|e| format!("cannot write: {e}"))?;
    }
    if args.want_stats {
        let stats = stats(&lines);
        write!(out.lock(), "{}", format::stats_text(&stats))
            .map_err(|e| format!("cannot write: {e}"))?;
        // The raw groups come from the same lines, cut by class or by
        // mnemonic as the caller asked.
        let by = if args.by_mnemonic {
            GroupBy::Mnemonic
        } else {
            GroupBy::Class
        };
        write!(
            out.lock(),
            "{}",
            format::report_text(&stats, &raw_report(&lines, by))
        )
        .map_err(|e| format!("cannot write: {e}"))?;
    }
    Ok(())
}

fn main() -> ExitCode {
    let argv: Vec<String> = env::args().collect();
    let args = match parse_args(&argv) {
        Ok(args) => args,
        // --help prints its own text and is not an error.
        Err(message) if message.is_empty() => return ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("usse2dis: {message}");
            return ExitCode::FAILURE;
        }
    };
    match run(args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(message) => {
            eprintln!("usse2dis: {message}");
            ExitCode::FAILURE
        }
    }
}
