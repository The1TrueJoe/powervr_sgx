// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Andrew Haines
//! A minimal XML reader for the instruction-set description.
//!
//! The description files (sgx2.xml, sgx.xml) are plain XML with elements,
//! attributes, text and comments: no namespaces, no DTDs, no processing
//! instructions beyond the declaration. This reader builds a small tree of
//! elements with their attributes, child elements and direct text, which is
//! all the scan needs. It decodes the five named entities and numeric
//! character references.
//!
//! The file is small enough to hold whole; the scan reads it once.

/// One XML element: its name, attributes, children and direct text.
#[derive(Clone, Debug, Default)]
pub struct Node {
    /// The element's tag name, without the angle brackets.
    pub name: String,
    /// The attributes in the order the file lists them, values decoded.
    pub attrs: Vec<(String, String)>,
    /// The child elements, in file order.
    pub children: Vec<Node>,
    /// The direct text content, with entities decoded and comments dropped.
    pub text: String,
}

impl Node {
    /// The value of an attribute, or `None` when the element lacks it.
    pub fn attr(&self, key: &str) -> Option<&str> {
        self.attrs
            .iter()
            .find(|(name, _)| name == key)
            .map(|(_, value)| value.as_str())
    }

    /// The first child element with this tag name.
    pub fn child(&self, name: &str) -> Option<&Node> {
        self.children.iter().find(|child| child.name == name)
    }

    /// Every child element with this tag name, in file order.
    pub fn children_named<'a>(
        &'a self,
        name: &'a str,
    ) -> impl Iterator<Item = &'a Node> + 'a {
        self.children.iter().filter(move |child| child.name == name)
    }
}

/// Parse an XML document and return its root element.
pub fn parse(text: &str) -> Result<Node, String> {
    let bytes = text.as_bytes();
    let mut pos = 0usize;
    let mut stack: Vec<Node> = Vec::new();
    let mut root: Option<Node> = None;

    while pos < bytes.len() {
        if bytes[pos] == b'<' {
            if text[pos..].starts_with("<!--") {
                // A comment may hold anything except "--"; find its close.
                let end = text[pos + 4..]
                    .find("-->")
                    .ok_or_else(|| "unterminated XML comment".to_string())?;
                pos = pos + 4 + end + 3;
                continue;
            }
            if text[pos..].starts_with("<?") {
                let end = text[pos + 2..]
                    .find("?>")
                    .ok_or_else(|| "unterminated XML declaration".to_string())?;
                pos = pos + 2 + end + 2;
                continue;
            }
            if text[pos..].starts_with("<![CDATA[") {
                let end = text[pos + 9..]
                    .find("]]>")
                    .ok_or_else(|| "unterminated CDATA section".to_string())?;
                let body = &text[pos + 9..pos + 9 + end];
                if let Some(current) = stack.last_mut() {
                    current.text.push_str(body);
                }
                pos = pos + 9 + end + 3;
                continue;
            }
            if text[pos..].starts_with("<!") {
                // A DOCTYPE or other declaration: skip to its closing '>'.
                let end = text[pos..]
                    .find('>')
                    .ok_or_else(|| "unterminated XML declaration".to_string())?;
                pos += end + 1;
                continue;
            }
            if text[pos..].starts_with("</") {
                // Closing tag: pop the matching element and attach it.
                let end = text[pos + 2..]
                    .find('>')
                    .ok_or_else(|| "unterminated closing tag".to_string())?;
                let name = text[pos + 2..pos + 2 + end].trim();
                let node = stack.pop().ok_or_else(|| {
                    format!("closing tag '{name}' has no open element")
                })?;
                if node.name != name {
                    return Err(format!(
                        "closing tag '{name}' does not match open element '{}'",
                        node.name
                    ));
                }
                attach(node, &mut stack, &mut root)?;
                pos = pos + 2 + end + 1;
                continue;
            }
            // Opening or self-closing tag.
            let end = tag_end(bytes, pos + 1)?;
            let inner = &text[pos + 1..end];
            let trimmed_end = inner.trim_end();
            let self_closing = trimmed_end.ends_with('/');
            let body = if self_closing {
                trimmed_end.trim_end_matches('/')
            } else {
                inner
            };
            let node = parse_tag(body)?;
            if self_closing {
                attach(node, &mut stack, &mut root)?;
            } else {
                stack.push(node);
            }
            pos = end + 1;
        } else {
            // Text between tags: keep it on the current element.
            let next = text[pos..].find('<').map(|i| pos + i).unwrap_or(bytes.len());
            if let Some(current) = stack.last_mut() {
                current.text.push_str(&decode_entities(&text[pos..next]));
            }
            pos = next;
        }
    }

    if let Some(node) = stack.pop() {
        return Err(format!("unclosed XML element '{}'", node.name));
    }
    root.ok_or_else(|| "XML document has no root element".to_string())
}

/// Attach a finished element to its parent, or make it the root.
fn attach(
    node: Node,
    stack: &mut [Node],
    root: &mut Option<Node>,
) -> Result<(), String> {
    if let Some(parent) = stack.last_mut() {
        parent.children.push(node);
    } else if root.is_none() {
        *root = Some(node);
    } else {
        return Err("XML document has more than one root element".to_string());
    }
    Ok(())
}

/// Find the '>' that closes a tag, skipping any inside quoted attribute values.
fn tag_end(bytes: &[u8], start: usize) -> Result<usize, String> {
    let mut pos = start;
    let mut quote: Option<u8> = None;
    while pos < bytes.len() {
        let byte = bytes[pos];
        match quote {
            Some(q) => {
                if byte == q {
                    quote = None;
                }
            }
            None => {
                if byte == b'"' || byte == b'\'' {
                    quote = Some(byte);
                } else if byte == b'>' {
                    return Ok(pos);
                }
            }
        }
        pos += 1;
    }
    Err("unterminated XML tag".to_string())
}

/// Parse the inside of an opening tag: a name followed by attributes.
fn parse_tag(body: &str) -> Result<Node, String> {
    let mut rest = body.trim_start();
    let name_end = rest
        .find(|c: char| c.is_whitespace())
        .unwrap_or(rest.len());
    let name = rest[..name_end].to_string();
    if name.is_empty() {
        return Err("XML tag has no name".to_string());
    }
    rest = &rest[name_end..];
    let mut attrs = Vec::new();
    loop {
        rest = rest.trim_start();
        if rest.is_empty() {
            break;
        }
        // Attribute name runs to whitespace or '='.
        let key_end = rest
            .find(|c: char| c.is_whitespace() || c == '=')
            .unwrap_or(rest.len());
        let key = rest[..key_end].to_string();
        if key.is_empty() {
            return Err(format!("XML tag '{name}' has a bad attribute"));
        }
        rest = rest[key_end..].trim_start();
        if let Some(after_eq) = rest.strip_prefix('=') {
            let after_eq = after_eq.trim_start();
            let mut chars = after_eq.chars();
            let quote = chars
                .next()
                .filter(|c| *c == '"' || *c == '\'')
                .ok_or_else(|| {
                    format!("attribute '{key}' of '{name}' is not quoted")
                })?;
            let value_body = &after_eq[quote.len_utf8()..];
            let close = value_body
                .find(quote)
                .ok_or_else(|| format!("attribute '{key}' of '{name}' is unclosed"))?;
            let value = decode_entities(&value_body[..close]);
            attrs.push((key, value));
            rest = &value_body[close + quote.len_utf8()..];
        } else {
            // A valueless attribute; keep it with an empty value.
            attrs.push((key, String::new()));
        }
    }
    Ok(Node {
        name,
        attrs,
        children: Vec::new(),
        text: String::new(),
    })
}

/// Decode the XML entities and numeric character references in a text run.
fn decode_entities(text: &str) -> String {
    if !text.contains('&') {
        return text.to_string();
    }
    let mut out = String::with_capacity(text.len());
    let mut rest = text;
    while let Some(amp) = rest.find('&') {
        out.push_str(&rest[..amp]);
        let after = &rest[amp + 1..];
        let Some(semi) = after.find(';') else {
            out.push('&');
            rest = after;
            continue;
        };
        let entity = &after[..semi];
        let decoded = match entity {
            "lt" => Some('<'),
            "gt" => Some('>'),
            "amp" => Some('&'),
            "quot" => Some('"'),
            "apos" => Some('\''),
            _ => decode_numeric_entity(entity),
        };
        if let Some(ch) = decoded {
            out.push(ch);
        } else {
            out.push('&');
            out.push_str(entity);
            out.push(';');
        }
        rest = &after[semi + 1..];
    }
    out.push_str(rest);
    out
}

/// Decode `#123` or `#x1f` to a character, or `None` when it is not one.
fn decode_numeric_entity(entity: &str) -> Option<char> {
    let body = entity.strip_prefix('#')?;
    let value = if let Some(hex) = body.strip_prefix('x').or_else(|| body.strip_prefix('X'))
    {
        u32::from_str_radix(hex, 16).ok()?
    } else {
        body.parse::<u32>().ok()?
    };
    char::from_u32(value)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_elements_attributes_and_text() {
        let doc = parse(
            "<?xml version=\"1.0\"?>\n<!-- hi -->\n\
             <root a=\"1\" b='two'>\n  <child x=\"&lt;&amp;&gt;\">body</child>\n\
             <empty/></root>",
        )
        .unwrap();
        assert_eq!(doc.name, "root");
        assert_eq!(doc.attr("a"), Some("1"));
        assert_eq!(doc.attr("b"), Some("two"));
        assert_eq!(doc.children.len(), 2);
        let child = &doc.children[0];
        assert_eq!(child.name, "child");
        assert_eq!(child.attr("x"), Some("<&>"));
        assert_eq!(child.text.trim(), "body");
        assert_eq!(doc.children[1].name, "empty");
    }

    #[test]
    fn decodes_numeric_references() {
        assert_eq!(decode_entities("&#65;&#x42;"), "AB");
    }

    #[test]
    fn rejects_unclosed_elements() {
        assert!(parse("<root><child></root>").is_err());
        assert!(parse("<root>").is_err());
    }
}
