use alloc::string::String;

pub const fn is_scalar(code: u32) -> bool {
    code <= 0x10_FFFF && !(code >= 0xD800 && code <= 0xDFFF)
}

pub fn cp_length(s: &str) -> usize {
    s.chars().count()
}

pub fn cp_take(s: &str, n: usize) -> &str {
    match s.char_indices().nth(n) {
        Some((idx, _)) => &s[..idx],
        None => s,
    }
}

pub const fn utf8_width(code: u32) -> usize {
    1 + if code >= 128 { 1 } else { 0 }
        + if code >= 2048 { 1 } else { 0 }
        + if code >= 65536 { 1 } else { 0 }
}

const fn is_ascii_space(b: u8) -> bool {
    b == b' ' || (b >= 9 && b <= 13)
}

pub fn trim(s: &str) -> &str {
    let bytes = s.as_bytes();
    let mut i = 0;
    let mut j = bytes.len();
    while i < j && is_ascii_space(bytes[i]) {
        i += 1;
    }
    while j > i && is_ascii_space(bytes[j - 1]) {
        j -= 1;
    }
    &s[i..j]
}

pub fn trim_end(s: &str) -> &str {
    let bytes = s.as_bytes();
    let mut j = bytes.len();
    while j > 0 && is_ascii_space(bytes[j - 1]) {
        j -= 1;
    }
    &s[..j]
}

/// ASCII-only lowercase (matching Bend's `String.to_lower`).
pub fn to_lower(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for c in s.chars() {
        if c.is_ascii_uppercase() {
            out.push(c.to_ascii_lowercase());
        } else {
            out.push(c);
        }
    }
    out
}

/// UTF-16 code unit length (matching JS `string.length` for Wire label checks).
pub fn utf16_len(s: &str) -> usize {
    s.chars().map(char::len_utf16).sum()
}

pub fn is_ascii_digits(s: &str) -> bool {
    !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit())
}

pub fn strip_leading_zeros(s: &str) -> &str {
    let bytes = s.as_bytes();
    let mut i = 0;
    while i < bytes.len() && bytes[i] == b'0' {
        i += 1;
    }
    &s[i..]
}
