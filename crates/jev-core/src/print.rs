use alloc::string::String;

const HEX: &[u8; 16] = b"0123456789abcdef";

/// JSON string quoting for hand-built records (`native/Json.bend`):
/// every control below 32 is `\u00xx` (newline is `\u000a`), `"` is `\"`,
/// `\` is `\\`, everything else written raw.
pub fn quote(text: &str) -> String {
    let mut out = String::with_capacity(text.len() + 2);
    out.push('"');
    for ch in text.chars() {
        let c = ch as u32;
        if c == 34 {
            out.push_str("\\\"");
        } else if c == 92 {
            out.push_str("\\\\");
        } else if c < 32 {
            out.push_str("\\u00");
            out.push(HEX[((c >> 4) & 0xF) as usize] as char);
            out.push(HEX[(c & 0xF) as usize] as char);
        } else {
            out.push(ch);
        }
    }
    out.push('"');
    out
}

pub const fn boolean(value: bool) -> &'static str {
    if value { "true" } else { "false" }
}
