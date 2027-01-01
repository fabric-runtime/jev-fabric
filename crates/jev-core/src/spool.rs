//! Pure policy for reading raw output by byte offset (`native/SpoolCore.bend`).

use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

use crate::print::{boolean, quote};
use crate::streams;

pub const RING: u64 = 1_048_576;
pub const RING_MAX: u64 = 16_777_216;
pub const HEAD_SIZE: u64 = 16;
pub const READ_DEFAULT: u64 = 65_536;
pub const READ_MAX: u64 = 4_194_304;
pub const WRITE_MAX: usize = 1_048_576;

pub const fn minus(a: u64, b: u64) -> u64 {
    a.saturating_sub(b)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Head {
    pub count: u64,
    pub closed: bool,
}

pub fn head(bytes: &[u8]) -> Head {
    if bytes.len() < 16 {
        return Head {
            count: 0,
            closed: false,
        };
    }
    let count = u64::from_le_bytes([
        bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
    ]);
    Head {
        count,
        closed: (bytes[8] & 1) != 0,
    }
}

pub const fn from(offset: u64, oldest: u64) -> u64 {
    if offset > oldest { offset } else { oldest }
}

pub const fn oldest_in(count: u64, ring: u64) -> u64 {
    minus(count, ring)
}

pub const fn oldest(count: u64) -> u64 {
    oldest_in(count, RING)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Span {
    pub start: u64,
    pub length: u64,
    pub omitted: u64,
}

pub const fn span(retained: u64, count: u64, offset: u64, max: u64) -> Span {
    let start = from(offset, retained);
    let avail = minus(count, start);
    let length = if max < avail { max } else { avail };
    Span {
        start,
        length,
        omitted: minus(start, offset),
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Slice {
    pub at: u64,
    pub length: u64,
}

pub fn slices_in(start: u64, length: u64, ring: u64) -> Vec<Slice> {
    let at = start % ring;
    let first = length.min(minus(ring, at));
    let second = minus(length, first);
    if second == 0 {
        vec![Slice {
            at: at + HEAD_SIZE,
            length: first,
        }]
    } else {
        vec![
            Slice {
                at: at + HEAD_SIZE,
                length: first,
            },
            Slice {
                at: HEAD_SIZE,
                length: second,
            },
        ]
    }
}

pub fn slices(start: u64, length: u64) -> Vec<Slice> {
    slices_in(start, length, RING)
}

pub const fn overwritten_in(start: u64, length: u64, after: u64, ring: u64) -> u64 {
    let lost = minus(oldest_in(after, ring), start);
    if length < lost { length } else { lost }
}

pub const fn overwritten(start: u64, length: u64, after: u64) -> u64 {
    overwritten_in(start, length, after, RING)
}

const fn continuation(b: u8) -> bool {
    b >= 128 && b < 192
}

const fn announced(b: u8) -> usize {
    if b < 192 {
        0
    } else if b < 224 {
        2
    } else if b < 240 {
        3
    } else if b < 248 {
        4
    } else {
        0
    }
}

/// How many trailing bytes form an incomplete UTF-8 character: 0..=3.
pub fn held(bytes: &[u8]) -> usize {
    let mut continued = 0usize;
    let mut i = bytes.len();
    let mut fuel = 4usize;
    while fuel > 0 && i > 0 {
        i -= 1;
        fuel -= 1;
        let b = bytes[i];
        if !continuation(b) {
            let needed = announced(b);
            return if needed > continued + 1 {
                continued + 1
            } else {
                0
            };
        }
        continued += 1;
    }
    0
}

pub fn kept<'a>(bytes: &'a [u8], ended: bool) -> &'a [u8] {
    if ended {
        bytes
    } else {
        &bytes[..bytes.len().saturating_sub(held(bytes))]
    }
}

const B64: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

pub fn base64_encode(bytes: &[u8]) -> String {
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    let mut i = 0;
    while i < bytes.len() {
        let b0 = bytes[i] as u32;
        let b1 = if i + 1 < bytes.len() { bytes[i + 1] as u32 } else { 0 };
        let b2 = if i + 2 < bytes.len() { bytes[i + 2] as u32 } else { 0 };
        let triple = (b0 << 16) | (b1 << 8) | b2;
        out.push(B64[((triple >> 18) & 0x3F) as usize] as char);
        out.push(B64[((triple >> 12) & 0x3F) as usize] as char);
        if i + 1 < bytes.len() {
            out.push(B64[((triple >> 6) & 0x3F) as usize] as char);
        } else {
            out.push('=');
        }
        if i + 2 < bytes.len() {
            out.push(B64[(triple & 0x3F) as usize] as char);
        } else {
            out.push('=');
        }
        i += 3;
    }
    out
}

pub fn payload(bytes: &[u8], encoded: bool) -> String {
    if encoded {
        format!("\"data\":{}", quote(&base64_encode(bytes)))
    } else {
        format!("\"text\":{}", quote(&streams::text(bytes)))
    }
}

pub struct ReadRecord<'a> {
    pub id: &'a str,
    pub stream: &'a str,
    pub start: u64,
    pub omitted: u64,
    pub bytes: &'a [u8],
    pub eof: bool,
    pub state: &'a str,
}

pub fn record(r: &ReadRecord<'_>, encoded: bool) -> String {
    format!(
        "{{\"id\":{},\"stream\":{},\"offset\":{},\"bytes\":{},\"omittedBytes\":{},{},\"next\":{},\"eof\":{},\"state\":{}}}",
        quote(r.id),
        quote(r.stream),
        r.start,
        r.bytes.len(),
        r.omitted,
        payload(r.bytes, encoded),
        r.start + r.bytes.len() as u64,
        boolean(r.eof),
        quote(r.state),
    )
}

pub const fn ended(finished: bool, next: u64, count: u64) -> bool {
    finished && next >= count
}

pub const fn answer_now(expired: bool, returned: bool, eof: bool) -> bool {
    expired || returned || eof
}

pub const fn interval(elapsed_ms: u64) -> u64 {
    if elapsed_ms < 100 {
        1
    } else if elapsed_ms < 1000 {
        5
    } else {
        20
    }
}
