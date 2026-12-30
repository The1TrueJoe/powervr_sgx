// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! Cross-checking the Rust table against the Mesa XML description.
//!
//! The scan runs in both directions:
//!
//! - **Forward (C -> Rust):** every form in `sgx2.xml` gets sample words
//!   (its fixed bits plus each bit field at 0, its maximum, and the values of
//!   small enums). Words the C disassembler rejects are dropped; the rest are
//!   decoded with `usse2.def` and classified as an unknown instruction, a
//!   mnemonic mismatch, an unknown variation (a meaningful C field or enum
//!   value the Rust form lacks), or an informational Rust-only field.
//! - **Reverse (Rust -> C):** every form in `usse2.def` gets sample words
//!   (its fixed bits plus each field at 0, its maximum, and its named values).
//!   They are run through the C disassembler and classified as a Rust-only
//!   instruction, a mnemonic mismatch, or a Rust-only variation. Rust-only
//!   findings carry the status of the Rust field behind them, so confirmed
//!   hardware findings stand out.
//!
//! The sample count per form is capped ([`MAX_SAMPLES_PER_FORM`]); one
//! finding is reported per form/category/field with a count and one example
//! word, in text or JSON.

use std::collections::{BTreeMap, BTreeSet};
use std::io::Write;
use std::path::Path;
use std::process::{Command, Stdio};

use crate::bits::{runs_of, Half, Range, Word};
use crate::decode::{Decoder, Entry};
use crate::defs::{Def, Fixed, Field, Kind, Status, Table};
use crate::format;
use crate::mesa::{self, FieldKind, MesaField, MesaForm, MesaIsa};

/// The most sample words one form may contribute.
pub const MAX_SAMPLES_PER_FORM: usize = 64;

/// Enums with at most this many values have every value sampled.
pub const MAX_ENUM_VALUES_SAMPLED: usize = 16;

/// How many times the forward base word is repaired against C asserts.
const MAX_ASSERT_REPAIR_ROUNDS: usize = 8;

/// The width of one half of an instruction word, in bits.
const HALF_BITS: u32 = 32;

/// The exit status `sgx2-disasm` returns when a word did not decode.
const DISASM_EXIT_ONE_OR_MORE_REJECTED: i32 = 1;

/// What kind of finding a scan line is.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub enum Category {
    /// (a) Rust matches no form for a word the C side decodes.
    UnknownInstruction,
    /// (b) Rust and C decode the word to different mnemonics.
    MnemonicMismatch,
    /// (c) A meaningful C field lands in bits the Rust form leaves unnamed.
    MissingField,
    /// (c) A C enum value has no Rust name.
    MissingValue,
    /// (d) A Rust field names bits the C form leaves fixed or unnamed.
    RustOnlyField,
    /// (e) C says the word is unknown.
    RustOnlyInstruction,
    /// (f) C decodes the word to a different mnemonic.
    Mismatch,
    /// (g) A Rust-named field is fixed or unnamed in C, or C rejects a value.
    RustOnlyVariation,
}

impl Category {
    /// The machine-readable name used in JSON.
    pub fn key(self) -> &'static str {
        match self {
            Category::UnknownInstruction => "unknown_instruction",
            Category::MnemonicMismatch => "mnemonic_mismatch",
            Category::MissingField => "missing_field",
            Category::MissingValue => "missing_value",
            Category::RustOnlyField => "rust_only_field",
            Category::RustOnlyInstruction => "rust_only_instruction",
            Category::Mismatch => "mismatch",
            Category::RustOnlyVariation => "rust_only_variation",
        }
    }

    /// The short human label used in the text summary.
    pub fn label(self) -> &'static str {
        match self {
            Category::UnknownInstruction => "unknown instruction (a)",
            Category::MnemonicMismatch => "mnemonic mismatch (b)",
            Category::MissingField => "unknown variation: missing field (c)",
            Category::MissingValue => "unknown variation: missing value (c)",
            Category::RustOnlyField => "Rust-only field (d)",
            Category::RustOnlyInstruction => "Rust-only instruction (e)",
            Category::Mismatch => "mismatch (f)",
            Category::RustOnlyVariation => "Rust-only variation (g)",
        }
    }
}

/// One generated sample word.
#[derive(Clone, Debug)]
struct Sample {
    /// The word to decode.
    word: Word,
}

/// Build a sample from a word.
fn sample(word: Word) -> Sample {
    Sample { word }
}

/// One word's C-side result.
#[derive(Clone, Debug)]
struct CDecode {
    /// Whether the C disassembler accepts the word.
    accepted: bool,
    /// Whether C printed its raw `unknown <lo>, <hi>` fallback.
    unknown_raw: bool,
    /// Whether the word matched a C form but failed one of its asserts.
    assert_failed: bool,
    /// Whether no C form matched the word at all.
    no_match: bool,
    /// The C text after the two words.
    text: String,
    /// The C mnemonic, already reduced to its base.
    mnemonic: String,
}

/// The key one finding aggregates under.
#[derive(Clone, PartialEq, Eq, PartialOrd, Ord, Debug)]
pub struct FindingKey {
    /// The category.
    pub category: Category,
    /// The form: the C leaf name in the forward direction, the Rust
    /// mnemonic in the reverse.
    pub form: String,
    /// The instruction class, h27-31.
    pub class: u8,
    /// The C mnemonic.
    pub c_mnemonic: String,
    /// The Rust mnemonic.
    pub rust_mnemonic: String,
    /// The field name, when the finding is about one.
    pub field: String,
    /// The bits involved, as comma-separated `l..`/`h..` ranges.
    pub bits: String,
    /// The Rust field's status (`confirmed`, `probable`, `guessed`).
    pub status: String,
    /// A longer explanation.
    pub detail: String,
}

/// One example word for a finding.
#[derive(Clone, Debug)]
pub struct ExampleWord {
    /// The low half.
    pub low: u32,
    /// The high half.
    pub high: u32,
    /// The C text, when the C disassembler or XML model produced one.
    pub c_text: Option<String>,
    /// The Rust disassembly, when Rust decoded the word.
    pub rust_text: Option<String>,
}

/// One aggregated finding.
#[derive(Clone, Debug)]
pub struct Finding {
    /// What the finding is about.
    pub key: FindingKey,
    /// How many sample words triggered it.
    pub count: usize,
    /// The first word that triggered it.
    pub example: ExampleWord,
}

/// The result of one scan direction.
#[derive(Clone, Debug)]
pub struct DirectionReport {
    /// How many forms the source table has.
    pub forms_total: usize,
    /// How many forms were sampled.
    pub forms_scanned: usize,
    /// How many forms were skipped (the raw-words fallbacks).
    pub forms_skipped: usize,
    /// How many sample words were generated.
    pub words: usize,
    /// How many C accepted.
    pub accepted: usize,
    /// How many C rejected (forward) or failed an assert (reverse).
    pub dropped: usize,
    /// The findings, sorted by key.
    pub findings: Vec<Finding>,
    /// Distinct words that triggered at least one finding of each category.
    pub category_words: BTreeMap<Category, usize>,
}

/// The whole scan report.
#[derive(Clone, Debug)]
pub struct ScanReport {
    /// C forms tested against Rust.
    pub forward: DirectionReport,
    /// Rust forms tested against C.
    pub reverse: DirectionReport,
}

/// Aggregate findings by key, keeping a count and the first example.
#[derive(Default)]
struct Findings {
    map: BTreeMap<FindingKey, (usize, ExampleWord)>,
    category_words: BTreeMap<Category, BTreeSet<(u32, u32)>>,
}

impl Findings {
    /// Add one word to the finding under `key`.
    fn add(
        &mut self,
        key: FindingKey,
        word: &Word,
        c_text: Option<&str>,
        rust_text: Option<&str>,
    ) {
        self.category_words
            .entry(key.category)
            .or_default()
            .insert((word.low, word.high));
        let entry = self.map.entry(key).or_insert_with(|| {
            (
                0,
                ExampleWord {
                    low: word.low,
                    high: word.high,
                    c_text: c_text.map(str::to_string),
                    rust_text: rust_text.map(str::to_string),
                },
            )
        });
        entry.0 += 1;
    }

    /// Turn the map into the sorted finding list and category word counts.
    fn finish(self) -> (Vec<Finding>, BTreeMap<Category, usize>) {
        let findings = self
            .map
            .into_iter()
            .map(|(key, (count, example))| Finding {
                key,
                count,
                example,
            })
            .collect();
        let category_words = self
            .category_words
            .into_iter()
            .map(|(category, words)| (category, words.len()))
            .collect();
        (findings, category_words)
    }
}

/// Run both scan directions over the Mesa description and the Rust table.
pub fn scan_all(
    isa: &MesaIsa,
    rust_table: &Table,
    disasm: Option<&Path>,
) -> Result<ScanReport, String> {
    let forward = scan_forward(isa, rust_table, disasm)?;
    let reverse = scan_reverse(isa, rust_table, disasm)?;
    Ok(ScanReport { forward, reverse })
}

/// The forward direction: C forms tested against the Rust table.
fn scan_forward(
    isa: &MesaIsa,
    rust_table: &Table,
    disasm: Option<&Path>,
) -> Result<DirectionReport, String> {
    let mut samples: Vec<(usize, Sample)> = Vec::new();
    let mut forms_scanned = 0usize;
    let mut forms_skipped = 0usize;
    for (index, form) in isa.forms.iter().enumerate() {
        if form.is_unknown_raw {
            forms_skipped += 1;
            continue;
        }
        forms_scanned += 1;
        for sample in generate_mesa_samples(isa, form) {
            samples.push((index, sample));
        }
    }
    let words: Vec<Word> = samples.iter().map(|(_, s)| s.word).collect();
    let c_results = match disasm {
        Some(path) => run_disasm(path, &words)?,
        None => synth_forward_results(isa, &samples),
    };

    let decoder = Decoder::new(rust_table);
    let mut findings = Findings::default();
    let mut accepted = 0usize;
    let mut dropped = 0usize;
    for ((form_index, sample), c) in samples.iter().zip(c_results.iter()) {
        if !c.accepted {
            dropped += 1;
            continue;
        }
        accepted += 1;
        let form = &isa.forms[*form_index];
        let word = sample.word;
        let entry = Entry {
            idx: "0".to_string(),
            word,
        };
        let c_text = Some(c.text.as_str());
        let c_mnemonic = c.mnemonic.clone();
        let c_fold = mesa::fold_mnemonic(&c_mnemonic);
        let decoded = decoder.decode(&entry);
        let matched = rust_table.defs.iter().find(|def| def.matches(&word));

        let Some(decoded) = decoded else {
            // (a) Rust matches no form.
            findings.add(
                FindingKey {
                    category: Category::UnknownInstruction,
                    form: form.name.clone(),
                    class: word.class(),
                    c_mnemonic,
                    rust_mnemonic: String::new(),
                    field: String::new(),
                    bits: String::new(),
                    status: String::new(),
                    detail: format!("C form {} is unknown to the Rust table", form.name),
                },
                &word,
                c_text,
                None,
            );
            continue;
        };
        let rust_mnemonic = decoded.mnemonic.clone();
        let rust_text = format::instruction(&entry, &decoded);
        let Some(def) = matched else {
            continue;
        };
        if c_fold != mesa::fold_mnemonic(&rust_mnemonic) {
            // (b) Mnemonic mismatch.
            let detail = format!("C says {} but Rust says {}", c_mnemonic, rust_mnemonic);
            findings.add(
                FindingKey {
                    category: Category::MnemonicMismatch,
                    form: form.name.clone(),
                    class: word.class(),
                    c_mnemonic,
                    rust_mnemonic,
                    field: String::new(),
                    bits: String::new(),
                    status: String::new(),
                    detail,
                },
                &word,
                c_text,
                Some(&rust_text),
            );
            continue;
        }

        // The C form's active fields and fixed bits for this word.
        let c_fields = isa.active_fields(form, &word);
        let c_state = isa.display_state(form, &word);
        let mut c_fixed = form.fixed_mask;
        for assert in &c_state.asserts {
            c_fixed |= assert.mask;
        }
        let mut c_named = 0u64;
        let mut bit_fields: Vec<(&MesaField, u64)> = Vec::new();
        let mut enum_fields: Vec<(&MesaField, u64)> = Vec::new();
        for field in &c_fields {
            let mask = isa.field_mask(&form.chain, field);
            if !field.is_custom {
                c_named |= mask;
            }
            match &field.kind {
                FieldKind::Bit { .. } => {
                    if !field.is_custom {
                        bit_fields.push((field, mask));
                        if field.enum_name.is_some() {
                            enum_fields.push((field, mask));
                        }
                    }
                }
                FieldKind::Derived { .. } => {
                    if field.enum_name.is_some() {
                        enum_fields.push((field, mask));
                    }
                }
            }
        }
        let c_unnamed = !(c_named | c_fixed);
        let rust_arg_mask = def
            .fields
            .iter()
            .map(|field| field.mask64())
            .fold(0u64, |a, b| a | b);
        let rust_fixed_mask = def
            .fixed
            .iter()
            .map(|fixed| fixed.range.mask64())
            .fold(0u64, |a, b| a | b);

        // (c1) A meaningful C bit field the Rust form does not name.
        for (field, mask) in &bit_fields {
            let missing = mask & !rust_arg_mask;
            if missing != 0 {
                let bits = bits_string(missing);
                findings.add(
                    FindingKey {
                        category: Category::MissingField,
                        form: form.name.clone(),
                        class: word.class(),
                        c_mnemonic: c_mnemonic.clone(),
                        rust_mnemonic: rust_mnemonic.clone(),
                        field: field.name.clone(),
                        bits: bits.clone(),
                        status: String::new(),
                        detail: format!(
                            "C field {} ({}) bits {} are not covered by a Rust field",
                            field.name, field.ty, bits
                        ),
                    },
                    &word,
                    c_text,
                    Some(&rust_text),
                );
            }
        }

        // (c2) A C enum whose values Rust has no names for.
        for (field, mask) in &enum_fields {
            if *mask == 0 {
                // A derived enum with no bits (a constant) has no value for
                // Rust to name.
                continue;
            }
            if mask & !rust_arg_mask != 0 {
                // Already reported as a missing field.
                continue;
            }
            let Some(enum_name) = &field.enum_name else {
                continue;
            };
            let Some(table_e) = isa.enums.get(enum_name) else {
                continue;
            };
            if rust_names_enum(def, rust_table, *mask, &word) {
                continue;
            }
            let bits = bits_string(*mask);
            findings.add(
                FindingKey {
                    category: Category::MissingValue,
                    form: form.name.clone(),
                    class: word.class(),
                    c_mnemonic: c_mnemonic.clone(),
                    rust_mnemonic: rust_mnemonic.clone(),
                    field: field.name.clone(),
                    bits: bits.clone(),
                    status: String::new(),
                    detail: format!(
                        "C enum {} ({}) names its {} values; Rust has no name for them",
                        field.name,
                        enum_name,
                        table_e.values.len()
                    ),
                },
                &word,
                c_text,
                Some(&rust_text),
            );
        }

        // (d) Rust-only field: bits Rust names that C leaves fixed or unnamed.
        for field in &def.fields {
            let mask = field.mask64();
            let hit = mask & (c_fixed | c_unnamed);
            if hit != 0 {
                let bits = bits_string(hit);
                findings.add(
                    FindingKey {
                        category: Category::RustOnlyField,
                        form: form.name.clone(),
                        class: word.class(),
                        c_mnemonic: c_mnemonic.clone(),
                        rust_mnemonic: rust_mnemonic.clone(),
                        field: field.name.clone(),
                        bits: bits.clone(),
                        status: status_label(field.status).to_string(),
                        detail: format!(
                            "Rust field {} names bits {} that the C form leaves fixed or unnamed",
                            field.name, bits
                        ),
                    },
                    &word,
                    c_text,
                    Some(&rust_text),
                );
            }
        }
        // Rust fixed bits over C-unnamed bits are also Rust-only.
        let fixed_hit = rust_fixed_mask & c_unnamed;
        if fixed_hit != 0 {
            let bits = bits_string(fixed_hit);
            findings.add(
                FindingKey {
                    category: Category::RustOnlyField,
                    form: form.name.clone(),
                    class: word.class(),
                    c_mnemonic: c_mnemonic.clone(),
                    rust_mnemonic: rust_mnemonic.clone(),
                    field: "fixed".to_string(),
                    bits: bits.clone(),
                    status: "fixed".to_string(),
                    detail: format!(
                        "Rust fixed bits {} are unnamed in the C form",
                        bits
                    ),
                },
                &word,
                c_text,
                Some(&rust_text),
            );
        }
    }

    let (findings, category_words) = findings.finish();
    Ok(DirectionReport {
        forms_total: isa.forms.len(),
        forms_scanned,
        forms_skipped,
        words: words.len(),
        accepted,
        dropped,
        findings,
        category_words,
    })
}

/// The reverse direction: Rust forms tested against the Mesa description.
fn scan_reverse(
    isa: &MesaIsa,
    rust_table: &Table,
    disasm: Option<&Path>,
) -> Result<DirectionReport, String> {
    let mut samples: Vec<(usize, Sample)> = Vec::new();
    for (index, def) in rust_table.defs.iter().enumerate() {
        for sample in generate_rust_samples(rust_table, def) {
            samples.push((index, sample));
        }
    }
    let words: Vec<Word> = samples.iter().map(|(_, s)| s.word).collect();
    let c_results = match disasm {
        Some(path) => run_disasm(path, &words)?,
        None => synth_reverse_results(isa, &samples),
    };

    let decoder = Decoder::new(rust_table);
    let mut findings = Findings::default();
    let mut accepted = 0usize;
    let mut dropped = 0usize;
    for ((def_index, sample), c) in samples.iter().zip(c_results.iter()) {
        let def = &rust_table.defs[*def_index];
        let word = sample.word;
        let entry = Entry {
            idx: "0".to_string(),
            word,
        };
        let decoded = decoder.decode(&entry);
        let rust_mnemonic = decoded
            .as_ref()
            .map(|d| d.mnemonic.clone())
            .unwrap_or_else(|| def.mnemonic.clone());
        let rust_text = decoded
            .as_ref()
            .map(|d| format::instruction(&entry, d));
        let c_text = Some(c.text.as_str());
        let form_status = form_max_status(def);
        let class = word.class();

        if !c.accepted {
            dropped += 1;
            let c_form = isa.matching_forms(&word).into_iter().next();
            let c_mnemonic = c_form
                .map(|form| isa.c_mnemonic_from_xml(form, &word))
                .unwrap_or_else(|| c.mnemonic.clone());
            if c.assert_failed {
                // (g) C matched a form and rejected a value Rust names.
                let failed_mask = c_form
                    .map(|form| {
                        isa.display_state(form, &word)
                            .failed_asserts
                            .iter()
                            .fold(0u64, |acc, assert| acc | assert.mask)
                    })
                    .unwrap_or(0);
                let mut reported = false;
                for field in &def.fields {
                    let overlap = field.mask64() & failed_mask;
                    if overlap != 0 {
                        let bits = bits_string(overlap);
                        findings.add(
                            FindingKey {
                                category: Category::RustOnlyVariation,
                                form: def.mnemonic.clone(),
                                class,
                                c_mnemonic: c_mnemonic.clone(),
                                rust_mnemonic: rust_mnemonic.clone(),
                                field: field.name.clone(),
                                bits: bits.clone(),
                                status: status_label(field.status).to_string(),
                                detail: format!(
                                    "C rejects the asserted bits {} of Rust field {}",
                                    bits, field.name
                                ),
                            },
                            &word,
                            c_text,
                            rust_text.as_deref(),
                        );
                        reported = true;
                    }
                }
                if !reported {
                    let bits = bits_string(failed_mask);
                    findings.add(
                        FindingKey {
                            category: Category::RustOnlyVariation,
                            form: def.mnemonic.clone(),
                            class,
                            c_mnemonic: c_mnemonic.clone(),
                            rust_mnemonic: rust_mnemonic.clone(),
                            field: String::new(),
                            bits: bits.clone(),
                            status: status_label(form_status).to_string(),
                            detail: format!("C rejects the word's asserted bits {bits}"),
                        },
                        &word,
                        c_text,
                        rust_text.as_deref(),
                    );
                }
            } else {
                // (e) C has no form for the word.
                let detail = if c.no_match {
                    "C says no match".to_string()
                } else {
                    "C rejects the word".to_string()
                };
                findings.add(
                    FindingKey {
                        category: Category::RustOnlyInstruction,
                        form: def.mnemonic.clone(),
                        class,
                        c_mnemonic,
                        rust_mnemonic,
                        field: String::new(),
                        bits: String::new(),
                        status: status_label(form_status).to_string(),
                        detail,
                    },
                    &word,
                    c_text,
                    rust_text.as_deref(),
                );
            }
            continue;
        }
        accepted += 1;

        if c.unknown_raw || c.mnemonic == "unknown" {
            // (e) C only knows the class as raw words.
            findings.add(
                FindingKey {
                    category: Category::RustOnlyInstruction,
                    form: def.mnemonic.clone(),
                    class,
                    c_mnemonic: "unknown".to_string(),
                    rust_mnemonic,
                    field: String::new(),
                    bits: String::new(),
                    status: status_label(form_status).to_string(),
                    detail: "C says unknown".to_string(),
                },
                &word,
                c_text,
                rust_text.as_deref(),
            );
            continue;
        }

        let c_mnemonic = c.mnemonic.clone();
        if mesa::fold_mnemonic(&c_mnemonic) != mesa::fold_mnemonic(&rust_mnemonic) {
            // (f) Mnemonic mismatch.
            let detail = format!(
                "Rust says {} but C says {}",
                rust_mnemonic, c_mnemonic
            );
            findings.add(
                FindingKey {
                    category: Category::Mismatch,
                    form: def.mnemonic.clone(),
                    class,
                    c_mnemonic: c_mnemonic.clone(),
                    rust_mnemonic: rust_mnemonic.clone(),
                    field: String::new(),
                    bits: String::new(),
                    status: status_label(form_status).to_string(),
                    detail,
                },
                &word,
                c_text,
                rust_text.as_deref(),
            );
            continue;
        }

        // Same mnemonic: check whether the C form leaves Rust-named fields
        // fixed or unnamed.
        let Some(c_form) = isa.matching_forms(&word).into_iter().next() else {
            continue;
        };
        let c_fields = isa.active_fields(c_form, &word);
        let c_state = isa.display_state(c_form, &word);
        let mut c_fixed = c_form.fixed_mask;
        for assert in &c_state.asserts {
            c_fixed |= assert.mask;
        }
        let mut c_named = 0u64;
        for field in &c_fields {
            if !field.is_custom {
                c_named |= isa.field_mask(&c_form.chain, field);
            }
        }
        let c_unnamed = !(c_named | c_fixed);
        for field in &def.fields {
            let hit = field.mask64() & (c_fixed | c_unnamed);
            if hit != 0 {
                let bits = bits_string(hit);
                findings.add(
                    FindingKey {
                        category: Category::RustOnlyVariation,
                        form: def.mnemonic.clone(),
                        class,
                        c_mnemonic: c_mnemonic.clone(),
                        rust_mnemonic: rust_mnemonic.clone(),
                        field: field.name.clone(),
                        bits: bits.clone(),
                        status: status_label(field.status).to_string(),
                        detail: format!(
                            "C form {} leaves Rust field {} bits {} fixed or unnamed",
                            c_form.name, field.name, bits
                        ),
                    },
                    &word,
                    c_text,
                    rust_text.as_deref(),
                );
            }
        }
        let rust_fixed_mask = def
            .fixed
            .iter()
            .map(|fixed| fixed.range.mask64())
            .fold(0u64, |a, b| a | b);
        let fixed_hit = rust_fixed_mask & c_unnamed;
        if fixed_hit != 0 {
            let bits = bits_string(fixed_hit);
            findings.add(
                FindingKey {
                    category: Category::RustOnlyVariation,
                    form: def.mnemonic.clone(),
                    class,
                    c_mnemonic,
                    rust_mnemonic,
                    field: "fixed".to_string(),
                    bits: bits.clone(),
                    status: "fixed".to_string(),
                    detail: format!(
                        "C form {} leaves Rust fixed bits {} unnamed",
                        c_form.name, bits
                    ),
                },
                &word,
                c_text,
                rust_text.as_deref(),
            );
        }
    }

    let (findings, category_words) = findings.finish();
    Ok(DirectionReport {
        forms_total: rust_table.defs.len(),
        forms_scanned: rust_table.defs.len(),
        forms_skipped: 0,
        words: words.len(),
        accepted,
        dropped,
        findings,
        category_words,
    })
}

/// Whether Rust gives the values of a C enum field names.
///
/// The Rust table names values through predicate, bank and enum tables; a
/// plain numeric argument prints the number, not a name.
fn rust_names_enum(def: &Def, table: &Table, enum_mask: u64, word: &Word) -> bool {
    for field in &def.fields {
        if field.mask64() != enum_mask {
            continue;
        }
        match &field.kind {
            Kind::Pred { table: pred_table, .. } => {
                let value = field.kind.value(word);
                if table.pred_name(pred_table, value).is_some() {
                    return true;
                }
            }
            Kind::Reg { table: bank_table, .. } => {
                if let Some(bank) = field.kind.bank(word) {
                    if table.bank_name(bank_table, bank).is_some() {
                        return true;
                    }
                }
            }
            Kind::Enum { table: enum_table, .. } => {
                let value = field.kind.value(word);
                if table.enum_name(enum_table, value).is_some() {
                    return true;
                }
            }
            _ => {}
        }
    }
    false
}

/// Generate sample words for one C form.
fn generate_mesa_samples(isa: &MesaIsa, form: &MesaForm) -> Vec<Sample> {
    let mut samples = Vec::new();
    let mut seen: BTreeSet<(u32, u32)> = BTreeSet::new();
    let mut base = word_from_u64(form.fixed_value);
    // Repair the base against the active asserts so it is a valid word.
    for _ in 0..MAX_ASSERT_REPAIR_ROUNDS {
        let state = isa.display_state(form, &base);
        if !state.assert_failed {
            break;
        }
        let mut value = mesa::word_value(&base);
        let mut changed = false;
        for assert in &state.failed_asserts {
            let repaired = (value & !assert.mask) | assert.value;
            if repaired != value {
                value = repaired;
                changed = true;
            }
        }
        base = word_from_u64(value);
        if !changed {
            break;
        }
    }
    push_sample(&mut samples, &mut seen, sample(base));
    let fields = isa.all_bit_fields(form);
    // Pass 1: every bit field at 0 and its maximum.
    for field in &fields {
        let FieldKind::Bit { low, high } = field.kind else {
            continue;
        };
        let max = max_value(high - low + 1);
        for value in [0u64, max] {
            if samples.len() >= MAX_SAMPLES_PER_FORM {
                break;
            }
            let word = set_field_bits(base, form.fixed_mask, low, high, value);
            push_sample(&mut samples, &mut seen, sample(word));
        }
    }
    // Pass 2: every value of small enum fields.
    for field in &fields {
        if samples.len() >= MAX_SAMPLES_PER_FORM {
            break;
        }
        let FieldKind::Bit { low, high } = field.kind else {
            continue;
        };
        let Some(enum_name) = &field.enum_name else {
            continue;
        };
        let Some(table) = isa.enums.get(enum_name) else {
            continue;
        };
        if table.values.len() > MAX_ENUM_VALUES_SAMPLED {
            continue;
        }
        for value in &table.values {
            if samples.len() >= MAX_SAMPLES_PER_FORM {
                break;
            }
            let word = set_field_bits(base, form.fixed_mask, low, high, value.value);
            push_sample(&mut samples, &mut seen, sample(word));
        }
    }
    samples
}

/// Generate sample words for one Rust form.
fn generate_rust_samples(table: &Table, def: &Def) -> Vec<Sample> {
    let mut samples = Vec::new();
    let mut seen: BTreeSet<(u32, u32)> = BTreeSet::new();
    let mut base = Word { low: 0, high: 0 };
    let mut fixed_mask = 0u64;
    for fixed in &def.fixed {
        apply_fixed(&mut base, fixed);
        fixed_mask |= fixed.range.mask64();
    }
    push_sample(&mut samples, &mut seen, sample(base));

    // Pass 1: every field at 0 and its maximum.
    for field in &def.fields {
        if samples.len() >= MAX_SAMPLES_PER_FORM {
            break;
        }
        let max = field_max(field);
        for value in [0u64, max] {
            if samples.len() >= MAX_SAMPLES_PER_FORM {
                break;
            }
            let word = set_rust_field(base, fixed_mask, field, value);
            push_sample(&mut samples, &mut seen, sample(word));
        }
    }
    // Pass 2: named values (bank codes and predicates).
    for field in &def.fields {
        if samples.len() >= MAX_SAMPLES_PER_FORM {
            break;
        }
        match &field.kind {
            Kind::Reg { table: bank_table, .. } => {
                let Some(banks) = table.banks.get(bank_table) else {
                    continue;
                };
                for code in banks.keys() {
                    if samples.len() >= MAX_SAMPLES_PER_FORM {
                        break;
                    }
                    let word = set_rust_reg(base, fixed_mask, field, *code, 0);
                    push_sample(&mut samples, &mut seen, sample(word));
                }
            }
            Kind::Pred { table: pred_table, .. } => {
                let Some(preds) = table.preds.get(pred_table) else {
                    continue;
                };
                for value in preds.keys() {
                    if samples.len() >= MAX_SAMPLES_PER_FORM {
                        break;
                    }
                    let word = set_rust_field(base, fixed_mask, field, *value as u64);
                    push_sample(&mut samples, &mut seen, sample(word));
                }
            }
            Kind::Enum { table: enum_table, .. } => {
                let Some(enums) = table.enums.get(enum_table) else {
                    continue;
                };
                for value in enums.keys() {
                    if samples.len() >= MAX_SAMPLES_PER_FORM {
                        break;
                    }
                    let word = set_rust_field(base, fixed_mask, field, *value as u64);
                    push_sample(&mut samples, &mut seen, sample(word));
                }
            }
            _ => {}
        }
    }
    samples
}

/// Push a sample unless its word was already sampled for this form.
fn push_sample(samples: &mut Vec<Sample>, seen: &mut BTreeSet<(u32, u32)>, sample: Sample) {
    let key = (sample.word.low, sample.word.high);
    if seen.insert(key) {
        samples.push(sample);
    }
}

/// A word from its 64-bit value.
fn word_from_u64(value: u64) -> Word {
    Word {
        low: value as u32,
        high: (value >> HALF_BITS) as u32,
    }
}

/// The largest value a field of this bit width can hold.
fn max_value(width: u32) -> u64 {
    if width >= mesa::WORD_BITS {
        u64::MAX
    } else {
        (1u64 << width) - 1
    }
}

/// Replace one field's bits in a word while keeping the fixed pattern bits.
fn set_field_bits(base: Word, fixed_mask: u64, low: u32, high: u32, value: u64) -> Word {
    let field_mask = mesa::range_mask(low, high);
    let placed = value.wrapping_shl(low) & field_mask;
    let editable = field_mask & !fixed_mask;
    let base_value = mesa::word_value(&base);
    let new_value = (base_value & !editable) | (placed & editable);
    word_from_u64(new_value)
}

/// Apply a Rust fixed pattern to a word.
fn apply_fixed(word: &mut Word, fixed: &Fixed) {
    let range = fixed.range;
    let width = range.width();
    let mask = if width >= HALF_BITS {
        u32::MAX
    } else {
        (1u32 << width) - 1
    };
    let part = fixed.value & mask;
    match range.half {
        Half::Low => {
            word.low = (word.low & !(mask << range.lo)) | (part << range.lo);
        }
        Half::High => {
            word.high = (word.high & !(mask << range.lo)) | (part << range.lo);
        }
    }
}

/// The largest value a Rust field can hold.
fn field_max(field: &Field) -> u64 {
    let width = field.kind.width();
    max_value(width)
}

/// Set a Rust field to a value, keeping the form's fixed pattern bits.
fn set_rust_field(base: Word, fixed_mask: u64, field: &Field, value: u64) -> Word {
    let mut word_value = mesa::word_value(&base);
    match &field.kind {
        Kind::Reg { bank, num, .. } => {
            let mut shift = 0u32;
            for range in num {
                place_range(&mut word_value, *range, value, shift, fixed_mask);
                shift += range.width();
            }
            shift = 0;
            for range in bank {
                place_range(&mut word_value, *range, value, shift, fixed_mask);
                shift += range.width();
            }
        }
        Kind::Plain { ranges }
        | Kind::Imm { ranges, .. }
        | Kind::Addr { ranges }
        | Kind::Pred { ranges, .. }
        | Kind::Enum { ranges, .. } => {
            let mut shift = 0u32;
            for range in ranges {
                place_range(&mut word_value, *range, value, shift, fixed_mask);
                shift += range.width();
            }
        }
    }
    word_from_u64(word_value)
}

/// Set a Rust register's bank and number separately.
fn set_rust_reg(
    base: Word,
    fixed_mask: u64,
    field: &Field,
    bank_value: u32,
    num_value: u64,
) -> Word {
    let mut word_value = mesa::word_value(&base);
    if let Kind::Reg { bank, num, .. } = &field.kind {
        let mut shift = 0u32;
        for range in num {
            place_range(&mut word_value, *range, num_value, shift, fixed_mask);
            shift += range.width();
        }
        shift = 0;
        for range in bank {
            place_range(
                &mut word_value,
                *range,
                bank_value as u64,
                shift,
                fixed_mask,
            );
            shift += range.width();
        }
    }
    word_from_u64(word_value)
}

/// Place `value`'s bits into one range of a word, keeping fixed bits.
fn place_range(
    word_value: &mut u64,
    range: Range,
    value: u64,
    value_shift: u32,
    fixed_mask: u64,
) {
    let width = range.width();
    let mask = if width >= HALF_BITS {
        u32::MAX as u64
    } else {
        (1u64 << width) - 1
    };
    let part = (value >> value_shift) & mask;
    let shift = range.half.base() + range.lo as u32;
    let placed = (part << shift) & range.mask64();
    let editable = range.mask64() & !fixed_mask;
    *word_value = (*word_value & !editable) | (placed & editable);
}

/// Build C results from the XML alone, for when no disassembler is given.
fn synth_forward_results(isa: &MesaIsa, samples: &[(usize, Sample)]) -> Vec<CDecode> {
    samples
        .iter()
        .map(|(form_index, sample)| {
            let form = &isa.forms[*form_index];
            let state = isa.display_state(form, &sample.word);
            let mnemonic = isa.c_mnemonic_from_xml(form, &sample.word);
            CDecode {
                accepted: !state.assert_failed,
                unknown_raw: form.is_unknown_raw,
                assert_failed: state.assert_failed,
                no_match: false,
                text: format!("{mnemonic} (from XML)"),
                mnemonic,
            }
        })
        .collect()
}

/// Build C results from the XML alone for the reverse direction.
fn synth_reverse_results(isa: &MesaIsa, samples: &[(usize, Sample)]) -> Vec<CDecode> {
    samples
        .iter()
        .map(|(_, sample)| {
            let forms = isa.matching_forms(&sample.word);
            let Some(form) = forms.first() else {
                return CDecode {
                    accepted: false,
                    unknown_raw: false,
                    assert_failed: false,
                    no_match: true,
                    text: "no match (from XML)".to_string(),
                    mnemonic: "unknown".to_string(),
                };
            };
            let state = isa.display_state(form, &sample.word);
            let mnemonic = isa.c_mnemonic_from_xml(form, &sample.word);
            CDecode {
                accepted: !state.assert_failed,
                unknown_raw: form.is_unknown_raw,
                assert_failed: state.assert_failed,
                no_match: false,
                text: format!("{mnemonic} (from XML)"),
                mnemonic: if form.is_unknown_raw {
                    "unknown".to_string()
                } else {
                    mnemonic
                },
            }
        })
        .collect()
}

/// Run a batch of words through `sgx2-disasm -x -w`.
///
/// One line is expected per word. The tool exits 1 when any word did not
/// decode, which is normal here; any other failure is an error.
fn run_disasm(path: &Path, words: &[Word]) -> Result<Vec<CDecode>, String> {
    let mut input = String::with_capacity(words.len() * 18);
    for word in words {
        input.push_str(&format!("{:08x} {:08x}\n", word.low, word.high));
    }
    let mut child = Command::new(path)
        .args(["-x", "-w"])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("cannot run {}: {e}", path.display()))?;
    child
        .stdin
        .take()
        .ok_or_else(|| "disassembler has no stdin".to_string())?
        .write_all(input.as_bytes())
        .map_err(|e| format!("cannot write to {}: {e}", path.display()))?;
    let output = child
        .wait_with_output()
        .map_err(|e| format!("cannot wait for {}: {e}", path.display()))?;
    let code = output.status.code();
    if !output.status.success() && code != Some(DISASM_EXIT_ONE_OR_MORE_REJECTED) {
        return Err(format!(
            "{} failed (status {:?}): {}",
            path.display(),
            code,
            String::from_utf8_lossy(&output.stderr).trim()
        ));
    }
    let stdout = String::from_utf8_lossy(&output.stdout);
    let lines: Vec<&str> = stdout.lines().collect();
    if lines.len() != words.len() {
        return Err(format!(
            "{} printed {} lines for {} words",
            path.display(),
            lines.len(),
            words.len()
        ));
    }
    let mut results = Vec::with_capacity(words.len());
    for (index, line) in lines.iter().enumerate() {
        let (low, high, text) = split_c_line(line)
            .map_err(|e| format!("line {}: {e}", index + 1))?;
        let expected = words[index];
        if low != expected.low || high != expected.high {
            return Err(format!(
                "line {}: disassembler printed {:08x} {:08x}, expected {:08x} {:08x}",
                index + 1,
                low,
                high,
                expected.low,
                expected.high
            ));
        }
        let assert_failed =
            text.contains("unexpected bits") || text.contains("dontcare bits");
        let no_match = text.starts_with("no match");
        let conflict = text.contains("bitset conflict");
        let unknown_raw = text.starts_with("unknown");
        let accepted = !assert_failed && !no_match && !conflict;
        let mnemonic = mesa::mnemonic_from_text(&text);
        results.push(CDecode {
            accepted,
            unknown_raw,
            assert_failed,
            no_match,
            text,
            mnemonic,
        });
    }
    Ok(results)
}

/// Split one `<lo> <hi>  <text>` output line.
fn split_c_line(line: &str) -> Result<(u32, u32, String), String> {
    let bytes = line.as_bytes();
    let mut pos = 0usize;
    while pos < bytes.len() && bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    let low_start = pos;
    while pos < bytes.len() && !bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    let low_text = &line[low_start..pos];
    while pos < bytes.len() && bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    let high_start = pos;
    while pos < bytes.len() && !bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    let high_text = &line[high_start..pos];
    while pos < bytes.len() && bytes[pos].is_ascii_whitespace() {
        pos += 1;
    }
    let low = u32::from_str_radix(low_text, 16)
        .map_err(|_| format!("bad low word '{low_text}'"))?;
    let high = u32::from_str_radix(high_text, 16)
        .map_err(|_| format!("bad high word '{high_text}'"))?;
    Ok((low, high, line[pos..].to_string()))
}

/// Format a 64-bit bit mask as comma-separated ranges.
fn bits_string(mask: u64) -> String {
    runs_of(mask)
        .iter()
        .map(|range| range.to_string())
        .collect::<Vec<_>>()
        .join(",")
}

/// The label of a Rust field status.
fn status_label(status: Status) -> &'static str {
    match status {
        Status::Confirmed => "confirmed",
        Status::Probable => "probable",
        Status::Mesa => "mesa",
        Status::Guessed => "guessed",
    }
}

/// The highest status any field of a Rust form carries.
fn form_max_status(def: &Def) -> Status {
    let mut best = Status::Guessed;
    for field in &def.fields {
        best = match (best, field.status) {
            (Status::Confirmed, _) | (_, Status::Confirmed) => Status::Confirmed,
            (Status::Probable, _) | (_, Status::Probable) => Status::Probable,
            (Status::Mesa, _) | (_, Status::Mesa) => Status::Mesa,
            _ => Status::Guessed,
        };
    }
    best
}

/// Category totals for one direction: findings count and distinct words.
pub fn category_totals(report: &DirectionReport) -> Vec<(Category, usize, usize)> {
    let mut totals: BTreeMap<Category, (usize, usize)> = BTreeMap::new();
    for finding in &report.findings {
        let entry = totals.entry(finding.key.category).or_insert((0, 0));
        entry.0 += 1;
    }
    for (category, words) in &report.category_words {
        let entry = totals.entry(*category).or_insert((0, 0));
        entry.1 = *words;
    }
    totals
        .into_iter()
        .map(|(category, (findings, words))| (category, findings, words))
        .collect()
}

/// Render the whole scan report as text.
pub fn report_text(report: &ScanReport) -> String {
    let mut out = String::new();
    render_direction(&mut out, "forward (C -> Rust)", &report.forward);
    out.push('\n');
    render_direction(&mut out, "reverse (Rust -> C)", &report.reverse);
    out
}

/// Render one direction's summary and findings.
fn render_direction(out: &mut String, title: &str, report: &DirectionReport) {
    out.push_str(&format!(
        "; scan-mesa {title}: {} forms ({} scanned, {} skipped), {} words, {} accepted, {} dropped\n",
        report.forms_total,
        report.forms_scanned,
        report.forms_skipped,
        report.words,
        report.accepted,
        report.dropped
    ));
    let totals = category_totals(report);
    if totals.is_empty() {
        out.push_str(";   no findings\n");
        return;
    }
    out.push_str("; categories:\n");
    for (category, findings, words) in &totals {
        out.push_str(&format!(
            ";   {}: {findings} findings, {words} words\n",
            category.label()
        ));
    }
    for (category, _, _) in &totals {
        out.push_str(&format!("; findings {}:\n", category.label()));
        for finding in report
            .findings
            .iter()
            .filter(|f| f.key.category == *category)
        {
            let key = &finding.key;
            out.push_str(&format!(
                ";   class 0x{:02x} form={} C={} Rust={} field={} bits={} status={} count={} -- {}\n",
                key.class,
                key.form,
                key.c_mnemonic,
                if key.rust_mnemonic.is_empty() {
                    "-"
                } else {
                    &key.rust_mnemonic
                },
                if key.field.is_empty() { "-" } else { &key.field },
                if key.bits.is_empty() { "-" } else { &key.bits },
                if key.status.is_empty() { "-" } else { &key.status },
                finding.count,
                key.detail
            ));
            let example = &finding.example;
            out.push_str(&format!(
                ";     example {:08x} {:08x}  C: {}\n",
                example.low,
                example.high,
                example.c_text.as_deref().unwrap_or("(none)")
            ));
            if let Some(rust) = &example.rust_text {
                out.push_str(&format!(";     Rust: {rust}\n"));
            }
        }
    }
}

/// Escape a string for JSON.
fn json_escape(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    for ch in text.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if c.is_control() => out.push_str(&format!("\\u{:04x}", c as u32)),
            c => out.push(c),
        }
    }
    out
}

/// Render a nullable JSON string.
fn json_string(value: &str) -> String {
    format!("\"{}\"", json_escape(value))
}

/// Render an optional JSON string.
fn json_opt(value: Option<&str>) -> String {
    match value {
        Some(text) => json_string(text),
        None => "null".to_string(),
    }
}

/// Render the whole scan report as JSON.
pub fn report_json(report: &ScanReport) -> String {
    let mut out = String::new();
    out.push_str("{\n");
    out.push_str("  \"forward\": ");
    out.push_str(&direction_json(&report.forward));
    out.push_str(",\n");
    out.push_str("  \"reverse\": ");
    out.push_str(&direction_json(&report.reverse));
    out.push_str("\n}\n");
    out
}

/// Render one direction as a JSON object.
fn direction_json(report: &DirectionReport) -> String {
    let mut out = String::new();
    out.push_str("{\n");
    out.push_str(&format!(
        "    \"forms_total\": {},\n    \"forms_scanned\": {},\n    \"forms_skipped\": {},\n",
        report.forms_total, report.forms_scanned, report.forms_skipped
    ));
    out.push_str(&format!(
        "    \"words\": {},\n    \"accepted\": {},\n    \"dropped\": {},\n",
        report.words, report.accepted, report.dropped
    ));
    out.push_str("    \"categories\": [");
    let totals = category_totals(report);
    for (index, (category, findings, words)) in totals.iter().enumerate() {
        if index > 0 {
            out.push(',');
        }
        out.push_str(&format!(
            "\n      {{\"category\": {}, \"findings\": {}, \"words\": {}}}",
            json_string(category.key()),
            findings,
            words
        ));
    }
    if !totals.is_empty() {
        out.push_str("\n    ");
    }
    out.push_str("],\n    \"findings\": [");
    for (index, finding) in report.findings.iter().enumerate() {
        if index > 0 {
            out.push(',');
        }
        let key = &finding.key;
        let example = &finding.example;
        out.push_str("\n      {");
        out.push_str(&format!(
            "\"category\": {}, \"form\": {}, \"class\": {}",
            json_string(key.category.key()),
            json_string(&key.form),
            key.class
        ));
        out.push_str(&format!(
            ", \"c_mnemonic\": {}, \"rust_mnemonic\": {}, \"field\": {}, \"bits\": {}, \"status\": {}",
            json_string(&key.c_mnemonic),
            json_string(&key.rust_mnemonic),
            json_string(&key.field),
            json_string(&key.bits),
            json_string(&key.status)
        ));
        out.push_str(&format!(
            ", \"detail\": {}, \"count\": {}",
            json_string(&key.detail),
            finding.count
        ));
        out.push_str(&format!(
            ", \"example\": {{\"low\": \"{:08x}\", \"high\": \"{:08x}\", \"c_text\": {}, \"rust_text\": {}}}",
            example.low,
            example.high,
            json_opt(example.c_text.as_deref()),
            json_opt(example.rust_text.as_deref())
        ));
        out.push('}');
    }
    if !report.findings.is_empty() {
        out.push_str("\n    ");
    }
    out.push_str("]\n  }");
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::defs::Table;

    #[test]
    fn folds_the_known_spellings() {
        assert_eq!(mesa::fold_mnemonic("fsub"), "fadd");
        assert_eq!(mesa::fold_mnemonic("ffrc"), "ffract");
        assert_eq!(mesa::fold_mnemonic("move"), "vmov");
        assert_eq!(mesa::fold_mnemonic("c03"), "fop03");
        assert_eq!(mesa::fold_mnemonic("fadd"), "fadd");
    }

    #[test]
    fn parses_c_lines() {
        let (low, high, text) =
            split_c_line("0011a200 18918081  fdp4 o0.x, r0.xyzw, i0.xyzw").unwrap();
        assert_eq!(low, 0x0011_a200);
        assert_eq!(high, 0x1891_8081);
        assert_eq!(text, "fdp4 o0.x, r0.xyzw, i0.xyzw");
    }

    #[test]
    fn bits_string_uses_ranges() {
        let mask = (1u64 << 0) | (1u64 << 1) | (1u64 << HALF_BITS);
        assert_eq!(bits_string(mask), "l0-1,h0");
    }

    #[test]
    fn tiny_scan_classifies_both_directions() {
        let xml = "\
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
</isa>";
        let defs = "\
known h27-31=0x01 x:l0-31,h0-26:p
extra h27-31=0x04 x:l6-31,h0-26:p extra:l0-5:c
onlyr h27-31=0x03 y:l0-31,h0-26:p
";
        let isa = MesaIsa::parse(xml).unwrap();
        let table = Table::parse(defs).unwrap();
        let report = scan_all(&isa, &table, None).unwrap();
        // Forward: onlyc is unknown to Rust; extra's Rust field extra is
        // Rust-only; known matches cleanly.
        assert!(report
            .forward
            .findings
            .iter()
            .any(|f| f.key.category == Category::UnknownInstruction
                && f.key.form == "onlyc"));
        assert!(report.forward.findings.iter().any(|f| {
            f.key.category == Category::RustOnlyField
                && f.key.form == "extra"
                && f.key.field == "extra"
                && f.key.status == "confirmed"
        }));
        assert!(!report
            .forward
            .findings
            .iter()
            .any(|f| f.key.form == "known"));
        // Reverse: onlyr is Rust-only; extra's field is Rust-only in C.
        assert!(report.reverse.findings.iter().any(|f| {
            f.key.category == Category::RustOnlyInstruction
                && f.key.form == "onlyr"
        }));
        assert!(report.reverse.findings.iter().any(|f| {
            f.key.category == Category::RustOnlyVariation
                && f.key.form == "extra"
                && f.key.field == "extra"
                && f.key.status == "confirmed"
        }));
    }
}
