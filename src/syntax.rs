use egui::text::LayoutJob;
use egui::{Color32, FontId, TextFormat};

const C_KEYWORDS: &[&str] = &[
    "if", "else", "for", "while", "do", "switch", "case", "default", "break", "continue",
    "return", "goto", "sizeof", "struct", "union", "enum", "typedef", "static", "extern",
    "const", "volatile", "inline", "register",
];

const C_TYPES: &[&str] = &[
    "void", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "bool",
    "int8_t", "int16_t", "int32_t", "int64_t", "uint8_t", "uint16_t", "uint32_t", "uint64_t",
    "size_t",
];

const GHIDRA_TYPES: &[&str] = &[
    "undefined", "undefined1", "undefined2", "undefined4", "undefined8", "byte", "ushort",
    "uint", "ulong", "longlong", "ulonglong", "code", "pointer", "string",
];

fn fmt(color: Color32) -> TextFormat {
    TextFormat {
        font_id: FontId::monospace(12.5),
        color,
        ..Default::default()
    }
}

const CPP_KEYWORDS: &[&str] = &[
    "if", "else", "for", "while", "do", "switch", "case", "default", "break", "continue",
    "return", "goto", "sizeof", "struct", "union", "enum", "typedef", "static", "extern",
    "const", "volatile", "inline", "register", "class", "namespace", "template", "typename",
    "public", "private", "protected", "virtual", "new", "delete", "this", "nullptr", "using",
    "static_cast", "reinterpret_cast", "const_cast", "auto", "constexpr", "noexcept", "operator",
];

const RUST_KEYWORDS: &[&str] = &[
    "fn", "let", "mut", "if", "else", "loop", "while", "for", "in", "match", "return", "break",
    "continue", "as", "pub", "unsafe", "extern", "static", "const", "struct", "enum", "type",
    "impl", "use", "mod", "crate", "self", "Self", "super", "where", "ref", "move", "true", "false",
];

const RUST_TYPES: &[&str] = &[
    "u8", "u16", "u32", "u64", "u128", "usize", "i8", "i16", "i32", "i64", "i128", "isize",
    "f32", "f64", "bool", "char", "str", "Option", "Some", "None", "c_int", "c_uint", "c_char",
    "c_uchar", "c_short", "c_ushort", "c_long", "c_ulong", "c_void", "c_float", "c_double",
    "uint32_t", "uint64_t", "uint16_t", "uint8_t", "int32_t", "int64_t",
];

pub fn highlight_c_code(code: &str) -> LayoutJob {
    highlight_with(code, C_KEYWORDS, C_TYPES, false)
}

pub fn highlight_cpp(code: &str) -> LayoutJob {
    highlight_with(code, CPP_KEYWORDS, C_TYPES, false)
}

pub fn highlight_rust(code: &str) -> LayoutJob {
    highlight_with(code, RUST_KEYWORDS, RUST_TYPES, true)
}

/// keywords, types and Ghidra's own type names coloured; `rust`: `'a` is a lifetime, not a character
fn highlight_with(code: &str, keywords: &[&str], types: &[&str], rust: bool) -> LayoutJob {
    let mut job = LayoutJob::default();
    let c_default = Color32::from_rgb(0xE2, 0xE8, 0xF0);
    let c_kw = Color32::from_rgb(0xFF, 0x7B, 0x9C);
    let c_type = Color32::from_rgb(0x38, 0xBD, 0xF8);
    let c_ghidra = Color32::from_rgb(0xC0, 0x84, 0xFC);
    let c_num = Color32::from_rgb(0xFB, 0xBF, 0x24);
    let c_str = Color32::from_rgb(0x4A, 0xDE, 0x80);
    let c_comment = Color32::from_rgb(0x64, 0x74, 0x8B);
    let c_func = Color32::from_rgb(0x60, 0xA5, 0xFA);

    let bytes = code.as_bytes();
    let mut i = 0;
    let n = bytes.len();

    while i < n {
        // Line comment
        if i + 1 < n && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            let start = i;
            while i < n && bytes[i] != b'\n' {
                i += 1;
            }
            job.append(&code[start..i], 0.0, fmt(c_comment));
            continue;
        }
        // Block comment
        if i + 1 < n && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            let start = i;
            i += 2;
            while i + 1 < n && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            i = (i + 2).min(n);
            job.append(&code[start..i], 0.0, fmt(c_comment));
            continue;
        }
        // Rust lifetime ('a, 'static): not a character literal
        if rust && bytes[i] == b'\'' && i + 2 < n && (bytes[i + 1].is_ascii_alphabetic() || bytes[i + 1] == b'_') && bytes[i + 2] != b'\'' {
            let start = i;
            i += 1;
            while i < n && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_') { i += 1; }
            job.append(&code[start..i], 0.0, fmt(c_kw));
            continue;
        }
        // String / char literal
        if bytes[i] == b'"' || bytes[i] == b'\'' {
            let quote = bytes[i];
            let start = i;
            i += 1;
            while i < n {
                if bytes[i] == b'\\' && i + 1 < n {
                    i += 2;
                    continue;
                }
                if bytes[i] == quote {
                    i += 1;
                    break;
                }
                i += 1;
            }
            job.append(&code[start..i], 0.0, fmt(c_str));
            continue;
        }
        // Number / hex
        if bytes[i].is_ascii_digit() {
            let start = i;
            while i < n
                && (bytes[i].is_ascii_hexdigit()
                    || bytes[i] == b'x'
                    || bytes[i] == b'X'
                    || bytes[i] == b'u'
                    || bytes[i] == b'U'
                    || bytes[i] == b'l'
                    || bytes[i] == b'L')
            {
                i += 1;
            }
            job.append(&code[start..i], 0.0, fmt(c_num));
            continue;
        }
        // Identifier
        if bytes[i].is_ascii_alphabetic() || bytes[i] == b'_' {
            let start = i;
            while i < n && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_') {
                i += 1;
            }
            let word = &code[start..i];
            let color = if keywords.contains(&word) {
                c_kw
            } else if types.contains(&word) {
                c_type
            } else if GHIDRA_TYPES.contains(&word) {
                c_ghidra
            } else if i < n && bytes[i] == b'(' {
                c_func
            } else {
                c_default
            };
            job.append(word, 0.0, fmt(color));
            continue;
        }

        // Single UTF-8 char
        let ch = code[i..].chars().next().unwrap();
        let next = i + ch.len_utf8();
        job.append(&code[i..next], 0.0, fmt(c_default));
        i = next;
    }

    job
}

pub fn highlight_asm(asm: &str) -> LayoutJob {
    let mut job = LayoutJob::default();
    let c_addr = Color32::from_rgb(0x64, 0x74, 0x8B);
    let c_mnem = Color32::from_rgb(0x38, 0xBD, 0xF8);
    let c_reg = Color32::from_rgb(0xFF, 0x7B, 0x9C);
    let c_imm = Color32::from_rgb(0xFB, 0xBF, 0x24);
    let c_default = Color32::from_rgb(0xE2, 0xE8, 0xF0);

    for line in asm.split_inclusive('\n') {
        let trimmed = line.trim_start();
        if trimmed.starts_with(';') {
            job.append(line, 0.0, fmt(c_addr));
            continue;
        }
        if let Some(colon) = line.find(':') {
            job.append(&line[..=colon], 0.0, fmt(c_addr));
            let rest = &line[colon + 1..];
            let ws_len = rest.len() - rest.trim_start().len();
            job.append(&rest[..ws_len], 0.0, fmt(c_default));
            let after_ws = &rest[ws_len..];
            let mnem_end = after_ws
                .find(|c: char| c.is_whitespace())
                .unwrap_or(after_ws.len());
            job.append(&after_ws[..mnem_end], 0.0, fmt(c_mnem));

            // Color operands simply (registers vs immediates)
            let operands = &after_ws[mnem_end..];
            let mut idx = 0;
            let bytes = operands.as_bytes();
            while idx < bytes.len() {
                if bytes[idx] == b'#' {
                    let start = idx;
                    idx += 1;
                    while idx < bytes.len()
                        && (bytes[idx].is_ascii_hexdigit()
                            || bytes[idx] == b'x'
                            || bytes[idx] == b'X'
                            || bytes[idx] == b'-')
                    {
                        idx += 1;
                    }
                    job.append(&operands[start..idx], 0.0, fmt(c_imm));
                } else if bytes[idx].is_ascii_alphabetic() {
                    let start = idx;
                    while idx < bytes.len() && bytes[idx].is_ascii_alphanumeric() {
                        idx += 1;
                    }
                    let tok = &operands[start..idx];
                    let is_reg = matches!(tok, "sp" | "lr" | "fp" | "xzr" | "wzr" | "pc")
                        || ((tok.starts_with('x') || tok.starts_with('w') || tok.starts_with('v') || tok.starts_with('q') || tok.starts_with('s') || tok.starts_with('d'))
                            && tok.len() <= 3
                            && tok[1..].chars().all(|c| c.is_ascii_digit()));
                    job.append(tok, 0.0, fmt(if is_reg { c_reg } else { c_default }));
                } else {
                    let ch = operands[idx..].chars().next().unwrap();
                    let next = idx + ch.len_utf8();
                    job.append(&operands[idx..next], 0.0, fmt(c_default));
                    idx = next;
                }
            }
        } else {
            job.append(line, 0.0, fmt(c_default));
        }
    }

    job
}
