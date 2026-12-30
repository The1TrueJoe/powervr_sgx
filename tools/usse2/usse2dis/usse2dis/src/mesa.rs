// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! The Mesa isaspec description (`sgx2.xml`) as a model the scan can use.
//!
//! The file describes instruction bitsets as a hierarchy: `#instruction` is
//! the root, each class extends it with its patterns, and each form extends a
//! class until a leaf fixes every bit it does not name. A leaf is one
//! instruction form: its fixed bits come from the patterns along its extends
//! chain, and its fields are the `<field>`, `<derived>` and `<assert>` entries
//! of the cases along that chain. Cases with an expression are overrides:
//! their fields and display apply only when the expression holds.
//!
//! This module parses that model, including the small expression language the
//! overrides and derived fields use, and answers the questions the scan asks:
//! which bits a form fixes, which fields it names (and whether they are
//! meaningful or unnamed), which asserts hold for a word, and what the C
//! disassembler's mnemonic would be.

use std::collections::{BTreeMap, BTreeSet};

use crate::bits::Word;
use crate::xml::{self, Node};

/// The width of one USSE2 instruction word, in bits.
pub const WORD_BITS: u32 = 64;

/// The highest bit index in a word.
const MAX_BIT_INDEX: u32 = WORD_BITS - 1;

/// Maximum recursion depth when resolving fields and expressions.
const MAX_EXPR_DEPTH: u32 = 64;

/// How many rounds template expansion may take.
const MAX_TEMPLATE_EXPANSIONS: usize = 16;

/// Mask for shift counts, matching the C expression semantics.
const SHIFT_MASK: i64 = 63;

/// The bit mask covering bits `low..=high` of the 64-bit word.
pub fn range_mask(low: u32, high: u32) -> u64 {
    let width = high - low + 1;
    if width >= WORD_BITS {
        u64::MAX
    } else {
        ((1u64 << width) - 1) << low
    }
}

/// The 64-bit value of a word, bit `n` of the low half as bit `n` and bit `n`
/// of the high half as bit `32 + n`.
pub fn word_value(word: &Word) -> u64 {
    (word.high as u64) << 32 | word.low as u64
}

/// Extract bits `low..=high` from a word, the low bit as the least significant.
pub fn extract_bits(word: &Word, low: u32, high: u32) -> u64 {
    let width = high - low + 1;
    let mask = if width >= WORD_BITS {
        u64::MAX
    } else {
        (1u64 << width) - 1
    };
    (word_value(word) >> low) & mask
}

/// One fixed-bit pattern: the bits it fixes and the value they must hold.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Pattern {
    /// The bits the pattern fixes; `dontcare` (`x`) bits are excluded.
    pub mask: u64,
    /// The value those bits must hold.
    pub value: u64,
}

impl Pattern {
    /// Whether a word satisfies this pattern.
    pub fn matches(&self, word: &Word) -> bool {
        word_value(word) & self.mask == self.value
    }
}

/// A parsed expression in the description's small C-like language.
#[derive(Clone, PartialEq, Eq, Debug)]
pub enum Expr {
    /// A literal number.
    Num(u64),
    /// A `{FIELD}` reference.
    Field(String),
    /// A unary operation.
    Unary(UnOp, Box<Expr>),
    /// A binary operation.
    Binary(BinOp, Box<Expr>, Box<Expr>),
    /// `cond ? yes : no`.
    Ternary(Box<Expr>, Box<Expr>, Box<Expr>),
}

/// A unary expression operator.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum UnOp {
    /// Logical not `!`.
    Not,
    /// Bitwise not `~`.
    BitNot,
    /// Unary minus `-`.
    Neg,
    /// Unary plus `+`.
    Pos,
}

/// A binary expression operator.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum BinOp {
    /// `||`
    Or,
    /// `&&`
    And,
    /// `|`
    BitOr,
    /// `^`
    BitXor,
    /// `&`
    BitAnd,
    /// `==`
    Eq,
    /// `!=`
    Ne,
    /// `<`
    Lt,
    /// `<=`
    Le,
    /// `>`
    Gt,
    /// `>=`
    Ge,
    /// `<<`
    Shl,
    /// `>>`
    Shr,
    /// `+`
    Add,
    /// `-`
    Sub,
    /// `*`
    Mul,
    /// `/`
    Div,
    /// `%`
    Rem,
}

/// One enum value: its number and the text the C side prints for it.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct EnumValue {
    /// The numeric value.
    pub value: u64,
    /// The display string, as written (it may carry surrounding spaces).
    pub display: String,
}

/// An enum table from the description.
#[derive(Clone, Debug)]
pub struct MesaEnum {
    /// Its values.
    pub values: Vec<EnumValue>,
}

impl MesaEnum {
    /// The display string for a value, when the enum names it.
    pub fn display(&self, value: u64) -> Option<&str> {
        self.values
            .iter()
            .find(|v| v.value == value)
            .map(|v| v.display.as_str())
    }
}

/// Where a field's bits come from.
#[derive(Clone, Debug)]
pub enum FieldKind {
    /// A field with a bit range in the instruction word.
    Bit {
        /// The lowest bit, counted from the low word.
        low: u32,
        /// The highest bit.
        high: u32,
    },
    /// A derived field computed by an expression.
    Derived {
        /// The expression, when the XML gives one.
        expr: Option<Expr>,
    },
}

/// One field (or derived field) of a bitset case.
#[derive(Clone, Debug)]
pub struct MesaField {
    /// The field's name.
    pub name: String,
    /// Where its bits come from.
    pub kind: FieldKind,
    /// The raw `type` attribute (`uint`, `custom`, `#enum`, `#bitset`, ...).
    pub ty: String,
    /// The enum name when the type is an enum table.
    pub enum_name: Option<String>,
    /// The bitset name when the type is an operand hierarchy.
    pub bitset_type: Option<String>,
    /// Whether the type is `custom` (the C side's unnamed bits).
    pub is_custom: bool,
    /// An optional display string from the field's own attributes.
    pub display: Option<String>,
}

/// One case of a bitset: an override with an expression, or the default case.
#[derive(Clone, Debug)]
pub struct MesaCase {
    /// The override expression, `None` for the default case.
    pub expr: Option<Expr>,
    /// The display template, when this case defines one.
    pub display: Option<String>,
    /// The fields defined in this case.
    pub fields: Vec<MesaField>,
    /// The asserts defined in this case.
    pub asserts: Vec<Pattern>,
}

/// One bitset: a class, a form, or an operand hierarchy.
#[derive(Clone, Debug)]
pub struct MesaBitSet {
    /// The bitset's name (`#instruction`, `fma`, `#dst`, ...).
    pub name: String,
    /// The `displayname` attribute, or the name when absent.
    pub display_name: String,
    /// The name of the bitset this one extends.
    pub extends: Option<String>,
    /// The fixed-bit patterns directly on this bitset.
    pub patterns: Vec<Pattern>,
    /// The cases: overrides in file order, then the default case last.
    pub cases: Vec<MesaCase>,
}

/// One instruction form: a leaf bitset under `#instruction`.
#[derive(Clone, Debug)]
pub struct MesaForm {
    /// The leaf bitset's name (`fma`, `unknown.c02`, ...).
    pub name: String,
    /// The name the C side prints for `{NAME}`.
    pub display_name: String,
    /// The chain from the leaf up to `#instruction`.
    pub chain: Vec<String>,
    /// The bits fixed by the patterns along the chain.
    pub fixed_mask: u64,
    /// The values of those fixed bits.
    pub fixed_value: u64,
    /// Whether this leaf is the raw-words fallback for an undescribed class.
    pub is_unknown_raw: bool,
}

/// The whole parsed description.
#[derive(Clone, Debug, Default)]
pub struct MesaIsa {
    /// The enum tables, by name.
    pub enums: BTreeMap<String, MesaEnum>,
    /// The display templates, by name.
    pub templates: BTreeMap<String, String>,
    /// The top-level named expressions, by name, as text.
    pub exprs: BTreeMap<String, String>,
    /// Every bitset, by name.
    pub bitsets: BTreeMap<String, MesaBitSet>,
    /// The bitset names in file order.
    pub bitset_order: Vec<String>,
    /// The instruction forms (leaf bitsets under `#instruction`).
    pub forms: Vec<MesaForm>,
}

/// The result of evaluating a form's display cases on one word.
#[derive(Clone, Debug, Default)]
pub struct DisplayState {
    /// The display template of the selected case.
    pub display: Option<String>,
    /// Every assert in the cases evaluated up to the display.
    pub asserts: Vec<Pattern>,
    /// Whether any of those asserts failed.
    pub assert_failed: bool,
    /// The asserts that failed.
    pub failed_asserts: Vec<Pattern>,
}

impl MesaIsa {
    /// Parse the description's text.
    pub fn parse(text: &str) -> Result<MesaIsa, String> {
        let root = xml::parse(text)?;
        let mut isa = MesaIsa::default();
        // First pass: templates, enums and named expressions, so bitsets can
        // refer to them wherever they sit in the file.
        for child in &root.children {
            match child.name.as_str() {
                "template" => {
                    let name = attr_required(child, "name")?;
                    isa.templates.insert(name, child.text.trim().to_string());
                }
                "enum" => {
                    let name = attr_required(child, "name")?;
                    let mut values = Vec::new();
                    for value in child.children_named("value") {
                        let val = attr_required(value, "val")?;
                        let number = parse_int(&val)?;
                        let display = value
                            .attr("display")
                            .or_else(|| value.attr("name"))
                            .unwrap_or("")
                            .to_string();
                        values.push(EnumValue {
                            value: number,
                            display,
                        });
                    }
                    isa.enums.insert(name, MesaEnum { values });
                }
                "expr" => {
                    if let Some(name) = child.attr("name") {
                        isa.exprs
                            .insert(name.to_string(), child.text.trim().to_string());
                    }
                }
                _ => {}
            }
        }
        // Second pass: bitsets, in file order.
        for child in &root.children {
            if child.name != "bitset" {
                continue;
            }
            let bitset = isa.parse_bitset(child)?;
            isa.bitset_order.push(bitset.name.clone());
            isa.bitsets.insert(bitset.name.clone(), bitset);
        }
        // Resolve each field's type against the enum and bitset tables.
        let enum_names: BTreeSet<String> = isa.enums.keys().cloned().collect();
        let bitset_names: BTreeSet<String> = isa.bitsets.keys().cloned().collect();
        for bitset in isa.bitsets.values_mut() {
            for case in &mut bitset.cases {
                for field in &mut case.fields {
                    field.enum_name = if enum_names.contains(&field.ty) {
                        Some(field.ty.clone())
                    } else {
                        None
                    };
                    field.bitset_type = if bitset_names.contains(&field.ty) {
                        Some(field.ty.clone())
                    } else {
                        None
                    };
                    field.is_custom = field.ty == "custom";
                }
            }
        }
        isa.build_forms();
        Ok(isa)
    }

    /// Read and parse a description file.
    pub fn load(path: &std::path::Path) -> Result<MesaIsa, String> {
        let text = std::fs::read_to_string(path)
            .map_err(|e| format!("cannot read {}: {e}", path.display()))?;
        MesaIsa::parse(&text)
    }

    /// Parse one `<bitset>` element.
    fn parse_bitset(&self, node: &Node) -> Result<MesaBitSet, String> {
        let name = attr_required(node, "name")?;
        let extends = node.attr("extends").map(str::to_string);
        let display_name = node.attr("displayname").unwrap_or(&name).to_string();
        let mut patterns = Vec::new();
        for pattern in node.children_named("pattern") {
            patterns.push(self.parse_pattern(pattern)?);
        }
        let mut cases = Vec::new();
        for over in node.children_named("override") {
            cases.push(self.parse_case(over, true)?);
        }
        cases.push(self.parse_case(node, false)?);
        Ok(MesaBitSet {
            name,
            display_name,
            extends,
            patterns,
            cases,
        })
    }

    /// Parse a `<pattern>` or `<assert>` element's bit string.
    fn parse_pattern(&self, node: &Node) -> Result<Pattern, String> {
        let (low, high) = node_range(node)?;
        let text = node.text.trim();
        let width = (high - low + 1) as usize;
        if text.len() != width {
            return Err(format!(
                "pattern '{text}' has {} bits, expected {width}",
                text.len()
            ));
        }
        let mut match_bits = 0u64;
        let mut dontcare = 0u64;
        for ch in text.chars() {
            match_bits <<= 1;
            dontcare <<= 1;
            match ch {
                '1' => match_bits |= 1,
                '0' => {}
                'x' | 'X' => dontcare |= 1,
                other => {
                    return Err(format!("bad character '{other}' in pattern '{text}'"));
                }
            }
        }
        let full_mask = range_mask(low, high);
        let fixed_mask = full_mask & !(dontcare << low);
        Ok(Pattern {
            mask: fixed_mask,
            value: (match_bits << low) & fixed_mask,
        })
    }

    /// Parse one case: an `<override>` element or a bitset's direct children.
    fn parse_case(&self, node: &Node, is_override: bool) -> Result<MesaCase, String> {
        let expr = if is_override {
            let text = if let Some(expr) = node.attr("expr") {
                self.resolve_expr_text(expr)
            } else {
                let child = node
                    .child("expr")
                    .ok_or_else(|| "override has no expression".to_string())?;
                self.resolve_expr_text(child.text.trim())
            };
            Some(parse_expr(&text)?)
        } else {
            None
        };
        let display = node.child("display").map(|d| d.text.trim().to_string());
        let mut fields = Vec::new();
        let mut asserts = Vec::new();
        for child in &node.children {
            match child.name.as_str() {
                "field" => {
                    let name = attr_required(child, "name")?;
                    let (low, high) = node_range(child)?;
                    fields.push(MesaField {
                        name,
                        kind: FieldKind::Bit { low, high },
                        ty: child.attr("type").unwrap_or("uint").to_string(),
                        enum_name: None,
                        bitset_type: None,
                        is_custom: false,
                        display: child.attr("display").map(str::to_string),
                    });
                }
                "derived" => {
                    let name = attr_required(child, "name")?;
                    let expr_text = if let Some(expr) = child.attr("expr") {
                        self.resolve_expr_text(expr)
                    } else if let Some(inner) = child.child("expr") {
                        self.resolve_expr_text(inner.text.trim())
                    } else {
                        return Err(format!("derived field '{name}' has no expression"));
                    };
                    fields.push(MesaField {
                        name,
                        kind: FieldKind::Derived {
                            expr: Some(parse_expr(&expr_text)?),
                        },
                        ty: child.attr("type").unwrap_or("uint").to_string(),
                        enum_name: None,
                        bitset_type: None,
                        is_custom: false,
                        display: child.attr("display").map(str::to_string),
                    });
                }
                "assert" => asserts.push(self.parse_pattern(child)?),
                _ => {}
            }
        }
        Ok(MesaCase {
            expr,
            display,
            fields,
            asserts,
        })
    }

    /// If an expression names a top-level `<expr>`, return its body.
    fn resolve_expr_text(&self, text: &str) -> String {
        let trimmed = text.trim();
        if trimmed.starts_with('#') {
            if let Some(body) = self.exprs.get(trimmed) {
                return body.clone();
            }
        }
        trimmed.to_string()
    }

    /// Find the leaf bitsets under `#instruction` and build their chains.
    fn build_forms(&mut self) {
        let mut parents: BTreeSet<String> = BTreeSet::new();
        for bitset in self.bitsets.values() {
            if let Some(parent) = &bitset.extends {
                parents.insert(parent.clone());
            }
        }
        let has_root = self.bitsets.contains_key("#instruction");
        let mut forms = Vec::new();
        for name in &self.bitset_order {
            if parents.contains(name) {
                continue;
            }
            let mut chain = Vec::new();
            let mut current = Some(name.clone());
            while let Some(step) = current {
                chain.push(step.clone());
                current = self
                    .bitsets
                    .get(&step)
                    .and_then(|b| b.extends.clone());
            }
            if has_root && !chain.iter().any(|c| c == "#instruction") {
                continue;
            }
            let bitset = &self.bitsets[name];
            let mut fixed_mask = 0u64;
            let mut fixed_value = 0u64;
            for step in &chain {
                if let Some(bs) = self.bitsets.get(step) {
                    for pattern in &bs.patterns {
                        fixed_mask |= pattern.mask;
                        fixed_value |= pattern.value;
                    }
                }
            }
            let is_unknown_raw = name.starts_with("unknown.")
                || bitset.display_name == "unknown";
            forms.push(MesaForm {
                name: name.clone(),
                display_name: bitset.display_name.clone(),
                chain,
                fixed_mask,
                fixed_value,
                is_unknown_raw,
            });
        }
        self.forms = forms;
    }

    /// The form that matches a word's fixed pattern bits, if any.
    pub fn matching_forms(&self, word: &Word) -> Vec<&MesaForm> {
        let value = word_value(word);
        self.forms
            .iter()
            .filter(|form| value & form.fixed_mask == form.fixed_value)
            .collect()
    }

    /// Evaluate an expression on a word in the scope of a form's chain.
    pub fn eval_expr(
        &self,
        expr: &Expr,
        chain: &[String],
        word: &Word,
        _depth: u32,
    ) -> i64 {
        let mut stack = Vec::new();
        self.eval_expr_inner(expr, chain, word, 0, &mut stack)
    }

    /// Evaluate an expression with the expressions currently being evaluated
    /// on a stack, so a recursive override expression stops rather than
    /// recursing without end.
    fn eval_expr_inner(
        &self,
        expr: &Expr,
        chain: &[String],
        word: &Word,
        depth: u32,
        stack: &mut Vec<*const Expr>,
    ) -> i64 {
        if depth > MAX_EXPR_DEPTH {
            return 0;
        }
        let pointer = expr as *const Expr;
        if stack.contains(&pointer) {
            return 0;
        }
        stack.push(pointer);
        let result = match expr {
            Expr::Num(value) => *value as i64,
            Expr::Field(name) => self
                .lookup_field_value_inner(chain, name, word, depth + 1, stack)
                .unwrap_or(0) as i64,
            Expr::Unary(op, inner) => {
                let value = self.eval_expr_inner(inner, chain, word, depth + 1, stack);
                match op {
                    UnOp::Not => i64::from(value == 0),
                    UnOp::BitNot => !value,
                    UnOp::Neg => value.wrapping_neg(),
                    UnOp::Pos => value,
                }
            }
            Expr::Binary(op, left, right) => {
                let a = self.eval_expr_inner(left, chain, word, depth + 1, stack);
                let b = self.eval_expr_inner(right, chain, word, depth + 1, stack);
                match op {
                    BinOp::Or => i64::from(a != 0 || b != 0),
                    BinOp::And => i64::from(a != 0 && b != 0),
                    BinOp::BitOr => a | b,
                    BinOp::BitXor => a ^ b,
                    BinOp::BitAnd => a & b,
                    BinOp::Eq => i64::from(a == b),
                    BinOp::Ne => i64::from(a != b),
                    BinOp::Lt => i64::from(a < b),
                    BinOp::Le => i64::from(a <= b),
                    BinOp::Gt => i64::from(a > b),
                    BinOp::Ge => i64::from(a >= b),
                    BinOp::Shl => a.wrapping_shl((b & SHIFT_MASK) as u32),
                    BinOp::Shr => a.wrapping_shr((b & SHIFT_MASK) as u32),
                    BinOp::Add => a.wrapping_add(b),
                    BinOp::Sub => a.wrapping_sub(b),
                    BinOp::Mul => a.wrapping_mul(b),
                    BinOp::Div => {
                        if b == 0 {
                            0
                        } else {
                            a.wrapping_div(b)
                        }
                    }
                    BinOp::Rem => {
                        if b == 0 {
                            0
                        } else {
                            a.wrapping_rem(b)
                        }
                    }
                }
            }
            Expr::Ternary(cond, yes, no) => {
                if self.eval_expr_inner(cond, chain, word, depth + 1, stack) != 0 {
                    self.eval_expr_inner(yes, chain, word, depth + 1, stack)
                } else {
                    self.eval_expr_inner(no, chain, word, depth + 1, stack)
                }
            }
        };
        stack.pop();
        result
    }

    /// Resolve a field name with an expression stack.
    fn lookup_field_value_inner(
        &self,
        chain: &[String],
        name: &str,
        word: &Word,
        depth: u32,
        stack: &mut Vec<*const Expr>,
    ) -> Option<u64> {
        if depth > MAX_EXPR_DEPTH {
            return None;
        }
        for bitset_name in chain {
            let bitset = self.bitsets.get(bitset_name)?;
            for case in &bitset.cases {
                if let Some(expr) = &case.expr {
                    // As the C decoder's field lookup does, a case whose
                    // expression is the one currently being evaluated is
                    // treated as active; any other evaluation that meets an
                    // expression already on the stack evaluates to false.
                    let top_is_expr =
                        stack.last().copied() == Some(expr as *const Expr);
                    if !top_is_expr
                        && self.eval_expr_inner(expr, chain, word, depth + 1, stack)
                            == 0
                    {
                        continue;
                    }
                }
                if let Some(field) = case.fields.iter().find(|f| f.name == name) {
                    return Some(self.field_value_inner(
                        field,
                        chain,
                        word,
                        depth + 1,
                        stack,
                    ));
                }
            }
        }
        None
    }

    /// Resolve a field name in a chain, returning the field definition.
    ///
    /// Override conditions are honored; this is what a display template
    /// sees.
    pub fn lookup_field_def(
        &self,
        chain: &[String],
        name: &str,
        word: &Word,
        depth: u32,
    ) -> Option<MesaField> {
        let mut stack = Vec::new();
        self.lookup_field_def_inner(chain, name, word, depth, &mut stack)
    }

    /// Resolve a field definition with an expression stack.
    fn lookup_field_def_inner(
        &self,
        chain: &[String],
        name: &str,
        word: &Word,
        depth: u32,
        stack: &mut Vec<*const Expr>,
    ) -> Option<MesaField> {
        if depth > MAX_EXPR_DEPTH {
            return None;
        }
        for bitset_name in chain {
            let bitset = self.bitsets.get(bitset_name)?;
            for case in &bitset.cases {
                if let Some(expr) = &case.expr {
                    let top_is_expr =
                        stack.last().copied() == Some(expr as *const Expr);
                    if !top_is_expr
                        && self.eval_expr_inner(expr, chain, word, depth + 1, stack)
                            == 0
                    {
                        continue;
                    }
                }
                if let Some(field) = case.fields.iter().find(|f| f.name == name) {
                    return Some(field.clone());
                }
            }
        }
        None
    }

    /// Find a field definition in a chain, ignoring override conditions.
    ///
    /// Used to work out a derived field's bit mask, where no word is needed.
    fn find_field_any(&self, chain: &[String], name: &str) -> Option<&MesaField> {
        for bitset_name in chain {
            if let Some(bitset) = self.bitsets.get(bitset_name) {
                for case in &bitset.cases {
                    if let Some(field) = case.fields.iter().find(|f| f.name == name) {
                        return Some(field);
                    }
                }
            }
        }
        None
    }

    /// Read one field's value from a word.
    pub fn field_value(&self, field: &MesaField, chain: &[String], word: &Word) -> u64 {
        let mut stack = Vec::new();
        self.field_value_inner(field, chain, word, 0, &mut stack)
    }

    /// Read one field's value with an expression stack.
    fn field_value_inner(
        &self,
        field: &MesaField,
        chain: &[String],
        word: &Word,
        depth: u32,
        stack: &mut Vec<*const Expr>,
    ) -> u64 {
        match &field.kind {
            FieldKind::Bit { low, high } => extract_bits(word, *low, *high),
            FieldKind::Derived { expr: Some(expr) } => {
                self.eval_expr_inner(expr, chain, word, depth + 1, stack) as u64
            }
            FieldKind::Derived { expr: None } => 0,
        }
    }

    /// The bits a field covers, for a derived field through its expression.
    pub fn field_mask(&self, chain: &[String], field: &MesaField) -> u64 {
        self.field_mask_depth(chain, field, 0)
    }

    /// The bits a field covers, with a recursion guard for derived fields.
    fn field_mask_depth(
        &self,
        chain: &[String],
        field: &MesaField,
        depth: u32,
    ) -> u64 {
        if depth > MAX_EXPR_DEPTH {
            return 0;
        }
        match &field.kind {
            FieldKind::Bit { low, high } => range_mask(*low, *high),
            FieldKind::Derived { expr: Some(expr) } => {
                let mut mask = 0u64;
                for name in expr_field_names(expr) {
                    if let Some(inner) = self.find_field_any(chain, &name) {
                        mask |= self.field_mask_depth(chain, inner, depth + 1);
                    }
                }
                mask
            }
            FieldKind::Derived { expr: None } => 0,
        }
    }

    /// The fields active for a word: default-case fields plus the fields of
    /// every override whose expression holds. The first definition of a name
    /// wins, as in the C decoder's field lookup.
    pub fn active_fields(&self, form: &MesaForm, word: &Word) -> Vec<MesaField> {
        let mut out = Vec::new();
        let mut seen: BTreeSet<String> = BTreeSet::new();
        for bitset_name in &form.chain {
            let Some(bitset) = self.bitsets.get(bitset_name) else {
                continue;
            };
            for case in &bitset.cases {
                if let Some(expr) = &case.expr {
                    if self.eval_expr(expr, &form.chain, word, 0) == 0 {
                        continue;
                    }
                }
                for field in &case.fields {
                    if seen.insert(field.name.clone()) {
                        out.push(field.clone());
                    }
                }
            }
        }
        out
    }

    /// Every bit-level field a form defines in any case, for sampling.
    pub fn all_bit_fields(&self, form: &MesaForm) -> Vec<MesaField> {
        let mut out = Vec::new();
        let mut seen: BTreeSet<(String, u32, u32)> = BTreeSet::new();
        for bitset_name in &form.chain {
            let Some(bitset) = self.bitsets.get(bitset_name) else {
                continue;
            };
            for case in &bitset.cases {
                for field in &case.fields {
                    if let FieldKind::Bit { low, high } = &field.kind {
                        let key = (field.name.clone(), *low, *high);
                        if seen.insert(key) {
                            out.push(field.clone());
                        }
                    }
                }
            }
        }
        out
    }

    /// Evaluate the display cases for a word, collecting the asserts checked.
    ///
    /// This mirrors the C decoder's `find_display`: the chain is walked from
    /// the leaf up, the first case whose expression holds and which has a
    /// display is selected, and the asserts of every case evaluated on the
    /// way are checked.
    pub fn display_state(&self, form: &MesaForm, word: &Word) -> DisplayState {
        let mut asserts = Vec::new();
        let mut failed = Vec::new();
        for bitset_name in &form.chain {
            let Some(bitset) = self.bitsets.get(bitset_name) else {
                continue;
            };
            for case in &bitset.cases {
                if let Some(expr) = &case.expr {
                    if self.eval_expr(expr, &form.chain, word, 0) == 0 {
                        continue;
                    }
                }
                for assert in &case.asserts {
                    asserts.push(*assert);
                    if !assert.matches(word) {
                        failed.push(*assert);
                    }
                }
                if case.display.is_some() {
                    return DisplayState {
                        display: case.display.clone(),
                        asserts,
                        assert_failed: !failed.is_empty(),
                        failed_asserts: failed,
                    };
                }
            }
        }
        DisplayState {
            display: None,
            asserts,
            assert_failed: !failed.is_empty(),
            failed_asserts: failed,
        }
    }

    /// The C-side mnemonic for a form and word, worked out from the XML.
    ///
    /// This is the fallback for when no C disassembler is given, and it also
    /// names forms for grouping. It expands the active display template and
    /// substitutes the leading placeholders, then takes the first token the
    /// way `check-usse2dis.py` does.
    pub fn c_mnemonic_from_xml(&self, form: &MesaForm, word: &Word) -> String {
        let state = self.display_state(form, word);
        let display = state
            .display
            .unwrap_or_else(|| form.display_name.clone());
        let expanded = self.expand_templates(&display);
        let substituted = self.substitute_display(form, &expanded, word);
        mnemonic_from_text(&substituted)
    }

    /// Expand `{TEMPLATE}` references in a display string.
    fn expand_templates(&self, text: &str) -> String {
        let mut out = text.to_string();
        for _ in 0..MAX_TEMPLATE_EXPANSIONS {
            let mut changed = false;
            let mut next = String::with_capacity(out.len());
            let mut rest = out.as_str();
            while let Some(open) = rest.find('{') {
                next.push_str(&rest[..open]);
                let after = &rest[open + 1..];
                let Some(close) = after.find('}') else {
                    next.push('{');
                    rest = after;
                    continue;
                };
                let name = &after[..close];
                if let Some(body) = self.templates.get(name) {
                    next.push_str(body);
                    changed = true;
                } else {
                    next.push('{');
                    next.push_str(name);
                    next.push('}');
                }
                rest = &after[close + 1..];
            }
            next.push_str(rest);
            out = next;
            if !changed {
                break;
            }
        }
        out
    }

    /// Substitute a display template's placeholders for one word.
    fn substitute_display(&self, form: &MesaForm, display: &str, word: &Word) -> String {
        let mut out = String::with_capacity(display.len());
        let mut rest = display;
        while let Some(open) = rest.find('{') {
            out.push_str(&rest[..open]);
            let after = &rest[open + 1..];
            let Some(close) = after.find('}') else {
                out.push('{');
                rest = after;
                continue;
            };
            let name = &after[..close];
            if name == "NAME" {
                out.push_str(&form.display_name);
            } else if let Some(field) = self.lookup_field_def(&form.chain, name, word, 0)
            {
                let value = self.field_value(&field, &form.chain, word);
                if let Some(enum_name) = &field.enum_name {
                    if let Some(table) = self.enums.get(enum_name) {
                        if let Some(text) = table.display(value) {
                            out.push_str(text);
                        } else {
                            out.push_str(&value.to_string());
                        }
                    } else {
                        out.push_str(&value.to_string());
                    }
                } else if field.ty == "bool" {
                    if let Some(text) = &field.display {
                        if value != 0 {
                            out.push_str(text);
                        }
                    } else {
                        out.push_str(&value.to_string());
                    }
                } else if field.ty == "uint" || field.ty == "int" {
                    out.push_str(&value.to_string());
                } else if field.is_custom || field.bitset_type.is_some() {
                    // Custom fields and operands do not carry the mnemonic.
                } else {
                    out.push_str(&value.to_string());
                }
            }
            rest = &after[close + 1..];
        }
        out.push_str(rest);
        out
    }
}

/// The base mnemonic from a line of USSE text.
///
/// Strips a leading `(pred)` item, takes the first token up to whitespace, a
/// comma or `[`, and cuts the suffix at the first `.`.
pub fn mnemonic_from_text(text: &str) -> String {
    let mut rest = text.trim();
    if rest.starts_with('(') {
        if let Some(close) = rest.find(')') {
            rest = rest[close + 1..].trim_start();
        }
    }
    if rest.is_empty() {
        return "unknown".to_string();
    }
    if rest.starts_with("no match") {
        return "unknown".to_string();
    }
    if rest.starts_with("unknown") {
        return "unknown".to_string();
    }
    let end = rest
        .find(|c: char| c.is_whitespace() || c == ',' || c == '[')
        .unwrap_or(rest.len());
    let token = &rest[..end];
    let base = token.split('.').next().unwrap_or(token);
    if base.is_empty() {
        "unknown".to_string()
    } else {
        base.to_string()
    }
}

/// Fold the known spelling differences between the C and Rust tables.
///
/// The same folds `check-usse2dis.py` applies: fsub is fadd with negb, ffrc
/// is ffract, move is vmov, and c03 is the dot class's other width codes.
pub fn fold_mnemonic(name: &str) -> String {
    match name {
        "fsub" => "fadd".to_string(),
        "ffrc" => "ffract".to_string(),
        "move" => "vmov".to_string(),
        "c03" => "fop03".to_string(),
        other => other.to_string(),
    }
}

/// Collect the `{FIELD}` names an expression refers to.
fn expr_field_names(expr: &Expr) -> Vec<String> {
    let mut out = Vec::new();
    fn walk(expr: &Expr, out: &mut Vec<String>) {
        match expr {
            Expr::Num(_) => {}
            Expr::Field(name) => out.push(name.clone()),
            Expr::Unary(_, inner) => walk(inner, out),
            Expr::Binary(_, a, b) => {
                walk(a, out);
                walk(b, out);
            }
            Expr::Ternary(c, a, b) => {
                walk(c, out);
                walk(a, out);
                walk(b, out);
            }
        }
    }
    walk(expr, &mut out);
    out
}

/// A required attribute of an element.
fn attr_required(node: &Node, key: &str) -> Result<String, String> {
    node.attr(key)
        .map(str::to_string)
        .ok_or_else(|| format!("<{}> has no '{key}' attribute", node.name))
}

/// Parse a decimal or `0x` number.
fn parse_int(text: &str) -> Result<u64, String> {
    let trimmed = text.trim();
    if let Some(hex) = trimmed.strip_prefix("0x").or_else(|| trimmed.strip_prefix("0X")) {
        u64::from_str_radix(hex, 16)
            .map_err(|_| format!("'{trimmed}' is not a hex number"))
    } else {
        trimmed
            .parse::<u64>()
            .map_err(|_| format!("'{trimmed}' is not a number"))
    }
}

/// Read a `<field>`, `<derived>`, `<pattern>` or `<assert>` bit range.
fn node_range(node: &Node) -> Result<(u32, u32), String> {
    if let Some(pos) = node.attr("pos") {
        let bit = parse_int(pos)? as u32;
        return Ok((bit, bit));
    }
    let low = node
        .attr("low")
        .ok_or_else(|| format!("<{}> has no bit range", node.name))?;
    let high = node
        .attr("high")
        .ok_or_else(|| format!("<{}> has no bit range", node.name))?;
    let low = parse_int(low)? as u32;
    let high = parse_int(high)? as u32;
    if low > high || high > MAX_BIT_INDEX {
        return Err(format!("<{}> has a bad bit range {low}..{high}", node.name));
    }
    Ok((low, high))
}

/// One expression token.
#[derive(Clone, PartialEq, Eq, Debug)]
enum Token {
    Num(u64),
    Field(String),
    Op(String),
}

/// Tokenize an expression.
fn tokenize(text: &str) -> Result<Vec<Token>, String> {
    let mut tokens = Vec::new();
    let bytes = text.as_bytes();
    let mut pos = 0usize;
    while pos < bytes.len() {
        let byte = bytes[pos];
        if byte.is_ascii_whitespace() {
            pos += 1;
            continue;
        }
        if byte == b'{' {
            let rest = &text[pos + 1..];
            let close = rest
                .find('}')
                .ok_or_else(|| format!("unclosed field reference in '{text}'"))?;
            tokens.push(Token::Field(rest[..close].trim().to_string()));
            pos += 1 + close + 1;
            continue;
        }
        if byte.is_ascii_digit() {
            let start = pos;
            if text[pos..].starts_with("0x") || text[pos..].starts_with("0X") {
                pos += 2;
                while pos < bytes.len() && bytes[pos].is_ascii_hexdigit() {
                    pos += 1;
                }
            } else {
                while pos < bytes.len() && bytes[pos].is_ascii_digit() {
                    pos += 1;
                }
            }
            let number = parse_int(&text[start..pos])?;
            tokens.push(Token::Num(number));
            continue;
        }
        // Two-character operators first.
        let two = if pos + 1 < bytes.len() {
            Some(&text[pos..pos + 2])
        } else {
            None
        };
        if let Some(op) = two {
            if matches!(
                op,
                "||" | "&&" | "==" | "!=" | "<=" | ">=" | "<<" | ">>"
            ) {
                tokens.push(Token::Op(op.to_string()));
                pos += 2;
                continue;
            }
        }
        let ch = byte as char;
        if "+-*/%&|^~!<>?:()".contains(ch) {
            tokens.push(Token::Op(ch.to_string()));
            pos += 1;
            continue;
        }
        return Err(format!("bad character '{ch}' in expression '{text}'"));
    }
    Ok(tokens)
}

/// Parse an expression's text.
pub fn parse_expr(text: &str) -> Result<Expr, String> {
    let tokens = tokenize(text)?;
    let mut parser = ExprParser {
        tokens: &tokens,
        pos: 0,
        text,
    };
    let expr = parser.parse_ternary()?;
    if parser.pos != tokens.len() {
        return Err(format!("trailing tokens in expression '{text}'"));
    }
    Ok(expr)
}

/// Recursive-descent parser for the expression language.
struct ExprParser<'a> {
    tokens: &'a [Token],
    pos: usize,
    text: &'a str,
}

impl<'a> ExprParser<'a> {
    fn peek(&self) -> Option<&'a Token> {
        self.tokens.get(self.pos)
    }

    fn peek_op(&self, op: &str) -> bool {
        matches!(self.peek(), Some(Token::Op(found)) if found == op)
    }

    fn take_op(&mut self, op: &str) -> bool {
        if self.peek_op(op) {
            self.pos += 1;
            true
        } else {
            false
        }
    }

    fn expect_op(&mut self, op: &str) -> Result<(), String> {
        if self.take_op(op) {
            Ok(())
        } else {
            Err(format!("expected '{op}' in expression '{}'", self.text))
        }
    }

    fn parse_ternary(&mut self) -> Result<Expr, String> {
        let cond = self.parse_or()?;
        if self.take_op("?") {
            let yes = self.parse_ternary()?;
            self.expect_op(":")?;
            let no = self.parse_ternary()?;
            return Ok(Expr::Ternary(
                Box::new(cond),
                Box::new(yes),
                Box::new(no),
            ));
        }
        Ok(cond)
    }

    fn parse_or(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_and()?;
        while self.take_op("||") {
            let right = self.parse_and()?;
            left = Expr::Binary(BinOp::Or, Box::new(left), Box::new(right));
        }
        Ok(left)
    }

    fn parse_and(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_bitor()?;
        while self.take_op("&&") {
            let right = self.parse_bitor()?;
            left = Expr::Binary(BinOp::And, Box::new(left), Box::new(right));
        }
        Ok(left)
    }

    fn parse_bitor(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_bitxor()?;
        while self.take_op("|") {
            let right = self.parse_bitxor()?;
            left = Expr::Binary(BinOp::BitOr, Box::new(left), Box::new(right));
        }
        Ok(left)
    }

    fn parse_bitxor(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_bitand()?;
        while self.take_op("^") {
            let right = self.parse_bitand()?;
            left = Expr::Binary(BinOp::BitXor, Box::new(left), Box::new(right));
        }
        Ok(left)
    }

    fn parse_bitand(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_equality()?;
        while self.take_op("&") {
            let right = self.parse_equality()?;
            left = Expr::Binary(BinOp::BitAnd, Box::new(left), Box::new(right));
        }
        Ok(left)
    }

    fn parse_equality(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_relational()?;
        loop {
            if self.take_op("==") {
                let right = self.parse_relational()?;
                left = Expr::Binary(BinOp::Eq, Box::new(left), Box::new(right));
            } else if self.take_op("!=") {
                let right = self.parse_relational()?;
                left = Expr::Binary(BinOp::Ne, Box::new(left), Box::new(right));
            } else {
                break;
            }
        }
        Ok(left)
    }

    fn parse_relational(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_shift()?;
        loop {
            let op = if self.take_op("<=") {
                Some(BinOp::Le)
            } else if self.take_op(">=") {
                Some(BinOp::Ge)
            } else if self.take_op("<") {
                Some(BinOp::Lt)
            } else if self.take_op(">") {
                Some(BinOp::Gt)
            } else {
                None
            };
            match op {
                Some(op) => {
                    let right = self.parse_shift()?;
                    left = Expr::Binary(op, Box::new(left), Box::new(right));
                }
                None => break,
            }
        }
        Ok(left)
    }

    fn parse_shift(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_add()?;
        loop {
            if self.take_op("<<") {
                let right = self.parse_add()?;
                left = Expr::Binary(BinOp::Shl, Box::new(left), Box::new(right));
            } else if self.take_op(">>") {
                let right = self.parse_add()?;
                left = Expr::Binary(BinOp::Shr, Box::new(left), Box::new(right));
            } else {
                break;
            }
        }
        Ok(left)
    }

    fn parse_add(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_mul()?;
        loop {
            if self.take_op("+") {
                let right = self.parse_mul()?;
                left = Expr::Binary(BinOp::Add, Box::new(left), Box::new(right));
            } else if self.take_op("-") {
                let right = self.parse_mul()?;
                left = Expr::Binary(BinOp::Sub, Box::new(left), Box::new(right));
            } else {
                break;
            }
        }
        Ok(left)
    }

    fn parse_mul(&mut self) -> Result<Expr, String> {
        let mut left = self.parse_unary()?;
        loop {
            if self.take_op("*") {
                let right = self.parse_unary()?;
                left = Expr::Binary(BinOp::Mul, Box::new(left), Box::new(right));
            } else if self.take_op("/") {
                let right = self.parse_unary()?;
                left = Expr::Binary(BinOp::Div, Box::new(left), Box::new(right));
            } else if self.take_op("%") {
                let right = self.parse_unary()?;
                left = Expr::Binary(BinOp::Rem, Box::new(left), Box::new(right));
            } else {
                break;
            }
        }
        Ok(left)
    }

    fn parse_unary(&mut self) -> Result<Expr, String> {
        if self.take_op("!") {
            let inner = self.parse_unary()?;
            return Ok(Expr::Unary(UnOp::Not, Box::new(inner)));
        }
        if self.take_op("~") {
            let inner = self.parse_unary()?;
            return Ok(Expr::Unary(UnOp::BitNot, Box::new(inner)));
        }
        if self.take_op("-") {
            let inner = self.parse_unary()?;
            return Ok(Expr::Unary(UnOp::Neg, Box::new(inner)));
        }
        if self.take_op("+") {
            let inner = self.parse_unary()?;
            return Ok(Expr::Unary(UnOp::Pos, Box::new(inner)));
        }
        self.parse_primary()
    }

    fn parse_primary(&mut self) -> Result<Expr, String> {
        match self.peek() {
            Some(Token::Num(value)) => {
                self.pos += 1;
                Ok(Expr::Num(*value))
            }
            Some(Token::Field(name)) => {
                self.pos += 1;
                Ok(Expr::Field(name.clone()))
            }
            Some(Token::Op(op)) if op == "(" => {
                self.pos += 1;
                let inner = self.parse_ternary()?;
                self.expect_op(")")?;
                Ok(inner)
            }
            other => Err(format!(
                "expected a value in expression '{}', found {other:?}",
                self.text
            )),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_and_evaluates_an_expression() {
        let expr = parse_expr("({SIGN} | ({ZERO} << 2)) == 5 && {COMB}").unwrap();
        // SIGN = 1, ZERO = 1, COMB = 1 -> 1 | 4 = 5, true.
        let isa = MesaIsa {
            bitsets: BTreeMap::from([(
                "x".to_string(),
                MesaBitSet {
                    name: "x".to_string(),
                    display_name: "x".to_string(),
                    extends: None,
                    patterns: vec![],
                    cases: vec![MesaCase {
                        expr: None,
                        display: None,
                        fields: vec![
                            MesaField {
                                name: "SIGN".to_string(),
                                kind: FieldKind::Bit { low: 0, high: 0 },
                                ty: "uint".to_string(),
                                enum_name: None,
                                bitset_type: None,
                                is_custom: false,
                                display: None,
                            },
                            MesaField {
                                name: "ZERO".to_string(),
                                kind: FieldKind::Bit { low: 1, high: 1 },
                                ty: "uint".to_string(),
                                enum_name: None,
                                bitset_type: None,
                                is_custom: false,
                                display: None,
                            },
                            MesaField {
                                name: "COMB".to_string(),
                                kind: FieldKind::Bit { low: 2, high: 2 },
                                ty: "uint".to_string(),
                                enum_name: None,
                                bitset_type: None,
                                is_custom: false,
                                display: None,
                            },
                        ],
                        asserts: vec![],
                    }],
                },
            )]),
            ..Default::default()
        };
        let word = Word { low: 0b111, high: 0 };
        let chain = vec!["x".to_string()];
        assert_eq!(isa.eval_expr(&expr, &chain, &word, 0), 1);
    }

    #[test]
    fn parses_a_tiny_description() {
        let xml = "\
<isa>
  <enum name=\"#pred\">
    <value val=\"0\" display=\"\"/>
    <value val=\"1\" display=\"(p0) \"/>
  </enum>
  <bitset name=\"#instruction\" size=\"64\">
    <doc>root</doc>
  </bitset>
  <bitset name=\"alpha\" extends=\"#instruction\">
    <display>{NAME} {X}</display>
    <field name=\"X\" low=\"0\" high=\"58\" type=\"uint\"/>
    <pattern low=\"59\" high=\"63\">00001</pattern>
  </bitset>
</isa>";
        let isa = MesaIsa::parse(xml).unwrap();
        assert_eq!(isa.forms.len(), 1);
        let form = &isa.forms[0];
        assert_eq!(form.name, "alpha");
        assert_eq!(form.fixed_mask, 0xf800_0000_0000_0000);
        assert_eq!(form.fixed_value, 1u64 << 59);
        let word = Word::parse("00000000", "08000000").unwrap();
        assert_eq!(isa.c_mnemonic_from_xml(form, &word), "alpha");
    }
}
