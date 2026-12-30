// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! Integration test: the scan mode over a tiny sample description.
//!
//! The sample XML has one form the Rust table knows, one it does not, and one
//! whose extra Rust field the C side leaves unnamed. The Rust table also has
//! a form the C side does not know. The test drives the built binary through
//! its command line and checks the classification in both directions.

use std::path::{Path, PathBuf};
use std::process::Command;

/// The path of the binary cargo built for these tests.
fn binary() -> PathBuf {
    Path::new(env!("CARGO_BIN_EXE_usse2dis")).to_path_buf()
}

/// Write a temporary file and return its path.
fn temp_file(tag: &str, body: &str) -> PathBuf {
    let path = std::env::temp_dir().join(format!(
        "usse2dis-scan-mesa-{}-{tag}",
        std::process::id()
    ));
    std::fs::write(&path, body).expect("cannot write temporary file");
    path
}

/// A tiny description with a form Rust knows (`known`), one it does not
/// (`onlyc`), and one with a Rust-only field (`extra`).
const SAMPLE_XML: &str = "\
<isa>
  <bitset name=\"#instruction\" size=\"64\"/>
  <bitset name=\"known\" extends=\"#instruction\">
    <display>{NAME} {X}</display>
    <field name=\"X\" low=\"0\" high=\"58\" type=\"uint\"/>
    <pattern low=\"59\" high=\"63\">00001</pattern>
  </bitset>
  <bitset name=\"onlyc\" extends=\"#instruction\">
    <display>{NAME} {Y}</display>
    <field name=\"Y\" low=\"0\" high=\"58\" type=\"uint\"/>
    <pattern low=\"59\" high=\"63\">00010</pattern>
  </bitset>
  <bitset name=\"extra\" extends=\"#instruction\">
    <display>{NAME} {X}</display>
    <field name=\"X\" low=\"6\" high=\"58\" type=\"uint\"/>
    <field name=\"C_L0_5\" low=\"0\" high=\"5\" type=\"custom\"/>
    <pattern low=\"59\" high=\"63\">00100</pattern>
  </bitset>
</isa>
";

/// A tiny Rust table: `known` matches the first form, `extra` names the
/// extra bits the C form calls custom, and `onlyr` has no C form.
const SAMPLE_DEFS: &str = "\
known h27-31=0x01 x:l0-31,h0-26:p
extra h27-31=0x04 x:l6-31,h0-26:p extra:l0-5:c
onlyr h27-31=0x03 y:l0-31,h0-26:p
";

/// Run the binary in scan mode over the sample files.
fn run_scan(xml: &Path, defs: &Path, json: bool) -> (bool, String, String) {
    let mut command = Command::new(binary());
    command
        .args(["--scan-mesa", xml.to_str().unwrap()])
        .args(["--defs", defs.to_str().unwrap()]);
    if json {
        command.arg("--scan-mesa-json");
    }
    let out = command.output().expect("cannot run the binary");
    (
        out.status.success(),
        String::from_utf8_lossy(&out.stdout).into_owned(),
        String::from_utf8_lossy(&out.stderr).into_owned(),
    )
}

#[test]
fn tiny_xml_classifies_both_directions() {
    let xml = temp_file("sample.xml", SAMPLE_XML);
    let defs = temp_file("sample.def", SAMPLE_DEFS);

    let (ok, text, err) = run_scan(&xml, &defs, false);
    let (json_ok, json, json_err) = run_scan(&xml, &defs, true);
    let _ = std::fs::remove_file(&xml);
    let _ = std::fs::remove_file(&defs);

    assert!(ok, "text scan failed: {err}");
    assert!(json_ok, "json scan failed: {json_err}");

    // Forward: onlyc is an unknown instruction, extra has a confirmed
    // Rust-only field, and known has no finding.
    assert!(
        text.contains("unknown instruction (a): 1 findings"),
        "{text}"
    );
    assert!(
        text.contains("class 0x02 form=onlyc C=onlyc Rust=-"),
        "{text}"
    );
    assert!(
        text.contains(
            "class 0x04 form=extra C=extra Rust=extra field=extra bits=l0-5 status=confirmed"
        ),
        "{text}"
    );
    assert!(
        !text.contains("form=known C=known Rust=known field="),
        "{text}"
    );

    // Reverse: onlyr is a Rust-only instruction and extra's field is a
    // confirmed Rust-only variation.
    assert!(
        text.contains("Rust-only instruction (e): 1 findings"),
        "{text}"
    );
    assert!(
        text.contains("class 0x03 form=onlyr C=unknown Rust=onlyr"),
        "{text}"
    );
    assert!(
        text.contains(
            "class 0x04 form=extra C=extra Rust=extra field=extra bits=l0-5 status=confirmed"
        ),
        "{text}"
    );

    // The JSON report carries the same classification.
    assert!(json.contains("\"category\": \"unknown_instruction\""), "{json}");
    assert!(json.contains("\"form\": \"onlyc\""), "{json}");
    assert!(json.contains("\"category\": \"rust_only_field\""), "{json}");
    assert!(
        json.contains("\"category\": \"rust_only_instruction\""),
        "{json}"
    );
    assert!(json.contains("\"form\": \"onlyr\""), "{json}");
    assert!(
        json.contains("\"category\": \"rust_only_variation\""),
        "{json}"
    );
    assert!(
        json.contains("\"status\": \"confirmed\""),
        "{json}"
    );
}
