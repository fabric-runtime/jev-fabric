//! Incremental, replacement-decoding UTF-8 (`native/Streams.bend`).
//!
//! An invalid or truncated sequence becomes ONE U+FFFD however many bytes it
//! had, and a byte that breaks a sequence is decoded again as a start.

use alloc::string::String;

pub const REPLACEMENT: char = '\u{FFFD}';

pub const fn scalar(code: u32) -> bool {
    code <= 0x10_FFFF && !(code >= 0xD800 && code <= 0xDFFF)
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Decoder {
    pub need: u8,
    pub code: u32,
    pub minimum: u32,
    pub text: String,
}

impl Decoder {
    pub fn empty() -> Self {
        Self {
            need: 0,
            code: 0,
            minimum: 0,
            text: String::new(),
        }
    }

    fn begin(&mut self, b: u8) {
        if b < 128 {
            self.text.push(b as char);
        } else if (194..=244).contains(&b) {
            if b < 224 {
                self.need = 1;
                self.code = (b % 32) as u32;
                self.minimum = 128;
            } else if b < 240 {
                self.need = 2;
                self.code = (b % 16) as u32;
                self.minimum = 2048;
            } else {
                self.need = 3;
                self.code = (b % 8) as u32;
                self.minimum = 65536;
            }
        } else {
            self.text.push(REPLACEMENT);
        }
    }

    pub fn step(&mut self, b: u8) {
        if self.need == 0 {
            self.begin(b);
        } else if !(128..=191).contains(&b) {
            self.need = 0;
            self.code = 0;
            self.minimum = 0;
            self.text.push(REPLACEMENT);
            self.begin(b);
        } else {
            self.code = self.code * 64 + (b - 128) as u32;
            self.need -= 1;
            if self.need == 0 {
                if self.code >= self.minimum && scalar(self.code) {
                    self.text.push(char::from_u32(self.code).unwrap_or(REPLACEMENT));
                } else {
                    self.text.push(REPLACEMENT);
                }
                self.code = 0;
                self.minimum = 0;
            }
        }
    }

    pub fn feed(&mut self, bytes: &[u8]) {
        for &b in bytes {
            self.step(b);
        }
    }

    pub fn take(&mut self) -> String {
        core::mem::take(&mut self.text)
    }

    pub fn finish(mut self) -> String {
        if self.need != 0 {
            self.text.push(REPLACEMENT);
        }
        self.text
    }
}

pub fn text(bytes: &[u8]) -> String {
    let mut d = Decoder::empty();
    d.feed(bytes);
    d.finish()
}
