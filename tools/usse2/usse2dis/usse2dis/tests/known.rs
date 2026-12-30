// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! Integration tests: the real binary over the page's known words, and over a
//! run of unknown words.
//!
//! Both drive cargo's built binary through its command line, so they check the
//! whole tool -- the definitions file, the decoder and the renderer -- and not
//! one module on its own.

use std::io::Write;
use std::path::{Path, PathBuf};
use std::process::Command;

/// What one run of the binary produced.
struct Run {
    /// Whether the binary exited cleanly.
    ok: bool,
    /// Its standard output.
    stdout: String,
    /// Its standard error.
    stderr: String,
}

/// The flags a run was asked for, beyond the definitions file.
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
struct Flags {
    /// Print the summary after the disassembly.
    stats: bool,
    /// Cut the summary's raw groups by mnemonic.
    by_mnemonic: bool,
}

/// Run the binary over `input`, with or without `--stats`.
fn run(input: &str, stats: bool) -> Run {
    run_flags(input, Flags {
        stats,
        by_mnemonic: false,
    })
}

/// Run the binary over `input` against one definitions file.
fn run_with(input: &str, stats: bool, defs: &Path) -> Run {
    let mut flags = Flags::default();
    flags.stats = stats;
    run_input(input, flags, defs, None)
}

/// Run the binary over named files rather than standard input.
///
/// The words come from an empty stdin, which the tool never reads when files
/// are named; `input` is passed only so a caller has one string to reason
/// about.
fn run_files(input: &str, files: &[&Path]) -> Run {
    let mut command = Command::new(binary());
    command
        .arg("--stats")
        .args(["--defs", defs_path().to_str().unwrap()])
        .args(files)
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped());
    finish(command, input)
}

/// Run the binary over standard input with the given flags.
fn run_flags(input: &str, flags: Flags) -> Run {
    run_input(input, flags, &defs_path(), None)
}

/// Run the binary over standard input, one definitions file, named files.
fn run_input(input: &str, flags: Flags, defs: &Path, files: Option<&[&Path]>) -> Run {
    let mut command = Command::new(binary());
    if flags.stats {
        command.arg("--stats");
    }
    if flags.by_mnemonic {
        command.arg("--by-mnemonic");
    }
    command.args(["--defs", defs.to_str().unwrap()]);
    if let Some(files) = files {
        command.args(files);
    }
    command
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped());
    finish(command, input)
}

/// Feed `input` to the command's stdin and collect what it wrote.
fn finish(mut command: Command, input: &str) -> Run {
    let mut child = command.spawn().expect("cannot run the binary");
    child
        .stdin
        .take()
        .expect("no stdin")
        .write_all(input.as_bytes())
        .expect("cannot write stdin");
    let out = child.wait_with_output().expect("cannot wait for the binary");
    Run {
        ok: out.status.success(),
        stdout: String::from_utf8_lossy(&out.stdout).into_owned(),
        stderr: String::from_utf8_lossy(&out.stderr).into_owned(),
    }
}

/// The path of the binary cargo built for these tests.
fn binary() -> PathBuf {
    Path::new(env!("CARGO_BIN_EXE_usse2dis")).to_path_buf()
}

/// The definitions file that sits beside the crate.
fn defs_path() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../usse2.def")
}

/// The known words, which live in the tool folder's own tests directory.
fn known_path() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../tests/known.txt")
}

/// Every known word must print the line the page settles it to.
#[test]
fn known_words_print_their_page_lines() {
    let text = std::fs::read_to_string(known_path())
        .expect("cannot read tests/known.txt");

    // Each line is 'IDX LOW HIGH => the expected output line'.
    let mut cases = Vec::new();
    for line in text.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() || trimmed.starts_with('#') {
            continue;
        }
        let (input, expected) = trimmed
            .split_once("=>")
            .unwrap_or_else(|| panic!("line has no '=>': {trimmed}"));
        cases.push((input.trim().to_string(), expected.trim().to_string()));
    }
    // The task asks for at least ten words built by hand.
    assert!(cases.len() >= 10, "only {} known words", cases.len());

    let input: String = cases
        .iter()
        .map(|(left, _)| format!("{left}\n"))
        .collect::<Vec<_>>()
        .concat();
    let run = run(&input, false);
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let printed: Vec<&str> = run.stdout.lines().collect();
    assert_eq!(
        printed.len(),
        cases.len(),
        "the binary printed {} lines for {} words",
        printed.len(),
        cases.len()
    );
    for (i, (left, expected)) in cases.iter().enumerate() {
        assert_eq!(
            printed[i], *expected,
            "word {left} decoded wrong:\n  expected {expected}\n  got      {}",
            printed[i]
        );
    }
}

/// A known word, two unknown words, then a known word: the run is reported
/// once, and the stream carries on to the instruction it resynced on.
#[test]
fn a_run_of_unknown_words_resyncs() {
    // The first and last are the page's nop and br. The middle two are class
    // 0x17 and 0x1b words, classes the definitions file covers with no form,
    // so nothing matches them.
    let input = "\
0 00000000 f8000140
1 12345678 b8803001
2 9abcdef0 d8003001
3 00000006 f9000040
";
    let run = run(input, false);
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let lines: Vec<&str> = run.stdout.lines().collect();
    assert_eq!(lines.len(), 5, "got:\n{}", run.stdout);

    // The two unknown words print as .word, each with its class.
    assert_eq!(lines[1], ".word 12345678 b8803001 ; class 0x17");
    assert_eq!(lines[2], ".word 9abcdef0 d8003001 ; class 0x1b");
    // One summary line, before the instruction the stream landed on.
    assert_eq!(lines[3], "; 2 unknown words, resync at IDX 3 br");
    // And the walk went on: the br still decodes.
    assert!(
        lines[4].starts_with("3  00000006 f9000040  br "),
        "{}",
        lines[4]
    );
}

/// A run that reaches the end of the input still gets its summary.
#[test]
fn a_trailing_run_is_reported() {
    let input = "\
0 00000000 f8000140
1 12345678 b8803001
2 9abcdef0 d8003001
";
    let run = run(input, false);
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let lines: Vec<&str> = run.stdout.lines().collect();
    assert_eq!(lines.len(), 4, "got:\n{}", run.stdout);
    assert_eq!(lines[3], "; 2 unknown words, resync at end of input");
}

/// --stats counts the runs and the longest one.
#[test]
fn stats_count_the_runs() {
    let input = "\
0 00000000 f8000140
1 12345678 b8803001
2 9abcdef0 d8003001
3 00000006 f9000040
";
    let run = run(input, true);
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let text = &run.stdout;
    assert!(text.contains(";   unknown runs 1, longest 2"), "{text}");
    assert!(text.contains(";   .word 2"), "{text}");
    assert!(text.contains(";   class 0x17 1"), "{text}");
    assert!(text.contains(";   class 0x1b 1"), "{text}");
}

/// --stats reports the most common raw bit groups, and the header's share.
///
/// The input is four class 0x0a `and` words whose raw runs were worked out by
/// hand from usse2.def's `and` form: it fixes h27-31=0x0a and h3=0 and names
/// dst, src1, src2, inv, rpt, end, nosched, partial, pred, skipinv, syncs and
/// h21, leaving l14-20 and h4-10 raw. Words 0 and 1 differ only in l0, which
/// src2 covers, so every raw run of all four reads 0 except word 2's l14-20
/// (l14 set, so 1) and word 3's h4-10 (h6 set, so 0x40).
///
/// That gives l14-20 and h4-10 two values each over four words. Both groups
/// carry four words, so they are the whole report and the tie order is the
/// ranges' own.
#[test]
fn stats_report_the_common_raw_groups() {
    let input = "\
0 00000001 50803001
1 00000003 50803001
2 00004001 50803001
3 00000001 50803401
";
    let run = run(input, true);
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let text = &run.stdout;

    // The header: four words, none of them fully decoded.
    assert!(
        text.contains(
            "; total 4 words: 0 fully decoded, 4 with raw bits, 0 .word (0% fully decoded)"
        ),
        "{text}"
    );
    // One class, four words, two groups.
    assert!(
        text.contains(";   class 0x0a (h27-31) -- 4 words, 2 groups"),
        "{text}"
    );
    // The two groups that varied, most-held value first.
    assert!(
        text.contains(";     raw[l14-20] words 4, 2 values: 0x0(3) 0x1(1)"),
        "{text}"
    );
    assert!(
        text.contains(";     raw[h4-10] words 4, 2 values: 0x0(3) 0x40(1)"),
        "{text}"
    );
    // h21 is a field now (usse2-isa.md "Round 5"), so no raw group of it.
    assert!(!text.contains("raw[h21]"), "{text}");
}

/// --by-mnemonic cuts the same words by their decoded form.
///
/// Two `and` words and two `or` words share class 0x0a, so cutting by class
/// gives one slice; cutting by mnemonic gives two, each with its own counts.
#[test]
fn stats_cut_the_groups_by_mnemonic() {
    let input = "\
0 00000001 50803001
1 00000003 50803001
2 00000001 50803009
3 00000003 50803009
";
    let run = run_flags(
        input,
        Flags {
            stats: true,
            by_mnemonic: true,
        },
    );
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let text = &run.stdout;
    // Two slices, one per mnemonic, two words each.
    assert!(text.contains(";   mnemonic and -- 2 words, 2 groups"), "{text}");
    assert!(text.contains(";   mnemonic or -- 2 words, 2 groups"), "{text}");
    // No class slice: the cut replaced it.
    assert!(!text.contains("class 0x0a (h27-31)"), "{text}");
}

/// An unreadable input file is a warning, not a stop: the readable one still
/// disassembles and reports.
#[test]
fn an_unreadable_file_is_skipped() {
    // A real file beside the crate, removed again at the end.
    let path = std::env::temp_dir().join("usse2dis-stats-input.txt");
    std::fs::write(&path, "0 00000001 50803001\n").expect("cannot write the test input");
    let missing = path.with_file_name("usse2dis-no-such-input.txt");
    let crate_dir = Path::new(env!("CARGO_MANIFEST_DIR"));

    let run = run_files(
        "",
        &[
            path.as_path(),
            missing.as_path(),
            // A directory is not a readable file either.
            crate_dir,
        ],
    );
    let _ = std::fs::remove_file(&path);

    // The good file still produced its word and its stats.
    assert!(run.ok, "the binary failed: {}", run.stderr);
    assert!(
        run.stdout.contains("and o0~, r0~, r1~"),
        "the readable file did not disassemble: {}",
        run.stdout
    );
    assert!(run.stdout.contains("; raw bit groups"), "{}", run.stdout);
    // Each unreadable path is named on stderr.
    assert!(run.stderr.contains("usse2dis-no-such-input.txt"), "{}", run.stderr);
    assert!(
        run.stderr.contains("No such file or directory"),
        "{}",
        run.stderr
    );
    assert!(run.stderr.contains("Is a directory"), "{}", run.stderr);
}

/// When no input file can be read at all, the tool says so and fails.
#[test]
fn no_readable_file_is_an_error() {
    let missing = Path::new(env!("CARGO_MANIFEST_DIR")).join("no-such-input-file.txt");
    let run = run_files("ignored\n", &[missing.as_path()]);
    assert!(!run.ok, "the binary should have failed: {}", run.stdout);
    assert!(
        run.stderr.contains("none of the 1 input files"),
        "{}",
        run.stderr
    );
}

/// A signed immediate prints with its minus, and a bank the table has no name
/// for prints its number.
///
/// The page gives USSE2 no signed immediate and no bank outside the three it
/// encodes, so these two are checked against a definitions file of their own
/// rather than forced into usse2.def, where they would claim an encoding the
/// page does not settle.
#[test]
fn a_signed_immediate_and_an_unknown_bank() {
    let defs = "\
bank demo 0 r
bank demo 1 o
bank demo 2 pa
bank demo 3 sa
demo h27-31=0x0a dst:reg:bank=h0-1,num=l21-27,table=demo:c \
step:l7-15:imm-s:c src:reg:bank=h2-4,num=l0-6,table=demo:c
";
    let path = std::env::temp_dir().join("usse2dis-kinds.def");
    std::fs::write(&path, defs).expect("cannot write the test definitions");

    // dst bank 1 is o with number 4; step is -3 over 9 bits; src's bank field
    // is 3 bits wide but the table names only 0-3, so 5 has no name.
    let run = run_with("0 0080fe84 50000015\n", false, &path);
    let _ = std::fs::remove_file(&path);
    assert!(run.ok, "the binary failed: {}", run.stderr);
    let line = run.stdout.lines().next().expect("no output");
    assert!(
        line.contains(" o4, #-3, bank5:4"),
        "the kinds did not render: {line}"
    );
}
