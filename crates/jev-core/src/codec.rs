use alloc::collections::BTreeSet;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::result::{fail, CoreResult};
use crate::text::{cp_length, is_scalar, utf8_width};

pub const BYTES_MAX: usize = 1_048_576;
pub const DEPTH_MAX: u32 = 64;
pub const WORK_MAX: u32 = 32_768;
pub const LARGE_BYTES_MAX: usize = 16_777_216;
pub const PROFILE_WORK_MAX: u32 = 524_288;

pub type Member = (String, Json);

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Json {
    Null,
    Bool(bool),
    Num(String),
    Str(String),
    Arr(Vec<Json>),
    Obj(Vec<Member>),
}

pub fn field<'a>(v: &'a Json, key: &str) -> Option<&'a Json> {
    match v {
        Json::Obj(fields) => find_field(fields, key),
        _ => None,
    }
}

pub fn find_field<'a>(fields: &'a [Member], key: &str) -> Option<&'a Json> {
    fields.iter().find(|(k, _)| k == key).map(|(_, v)| v)
}

pub fn text(v: &Json) -> Option<&str> {
    match v {
        Json::Str(s) => Some(s.as_str()),
        _ => None,
    }
}

pub fn array(v: &Json) -> Option<&[Json]> {
    match v {
        Json::Arr(items) => Some(items.as_slice()),
        _ => None,
    }
}

// ---- Strict JSON parser (native/vendor/strict-json/json.bend) ---------------

#[derive(Clone, Copy, PartialEq, Eq)]
enum NumState {
    Minus,
    Zero,
    Int,
    Dot,
    Frac,
    E,
    ESign,
    Exp,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Need {
    Val,
    Key,
    Colon,
    After,
    End,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Mode {
    Need,
    Str,
    Num,
    Lit,
}

enum Frame {
    Arr(Vec<Json>),
    Obj(Vec<Member>),
    Key(Vec<Member>, String),
}

const fn is_ws(c: u32) -> bool {
    c == 32 || c == 9 || c == 10 || c == 13
}

const fn is_digit(c: u32) -> bool {
    c >= 48 && c <= 57
}

const fn is_e(c: u32) -> bool {
    c == 101 || c == 69
}

const fn is_high(c: u32) -> bool {
    c >= 0xD800 && c <= 0xDBFF
}

const fn is_low(c: u32) -> bool {
    c >= 0xDC00 && c <= 0xDFFF
}

const fn hex_val(c: u32) -> Option<u32> {
    if c >= 97 && c <= 102 {
        Some(c - 87)
    } else if c >= 65 && c <= 70 {
        Some(c - 55)
    } else if c >= 48 && c <= 57 {
        Some(c - 48)
    } else {
        None
    }
}

const fn esc_read(c: u32) -> Option<char> {
    match c {
        34 => Some('"'),
        92 => Some('\\'),
        47 => Some('/'),
        110 => Some('\n'),
        114 => Some('\r'),
        116 => Some('\t'),
        98 => Some('\x08'),
        102 => Some('\x0C'),
        _ => None,
    }
}

const fn can_end(st: NumState) -> bool {
    matches!(
        st,
        NumState::Zero | NumState::Int | NumState::Frac | NumState::Exp
    )
}

const fn num_cont(st: NumState, c: u32) -> bool {
    match st {
        NumState::Minus => is_digit(c),
        NumState::Zero => c == 46 || is_e(c),
        NumState::Int => is_digit(c) || c == 46 || is_e(c),
        NumState::Dot => is_digit(c),
        NumState::Frac => is_digit(c) || is_e(c),
        NumState::E => is_digit(c) || c == 45 || c == 43,
        NumState::ESign => is_digit(c),
        NumState::Exp => is_digit(c),
    }
}

const fn num_next(st: NumState, c: u32) -> NumState {
    match st {
        NumState::Minus => {
            if c == 48 {
                NumState::Zero
            } else {
                NumState::Int
            }
        }
        NumState::Zero => {
            if c == 46 {
                NumState::Dot
            } else {
                NumState::E
            }
        }
        NumState::Int => {
            if is_digit(c) {
                NumState::Int
            } else if c == 46 {
                NumState::Dot
            } else {
                NumState::E
            }
        }
        NumState::Dot => NumState::Frac,
        NumState::Frac => {
            if is_digit(c) {
                NumState::Frac
            } else {
                NumState::E
            }
        }
        NumState::E => {
            if is_digit(c) {
                NumState::Exp
            } else {
                NumState::ESign
            }
        }
        NumState::ESign => NumState::Exp,
        NumState::Exp => NumState::Exp,
    }
}

struct Parser {
    stk: Vec<Frame>,
    mode: Mode,
    need: Need,
    end: Json,
    // String mode
    esc: bool,
    hex: u8,
    hexv: u32,
    high: u32,
    as_key: bool,
    buf: String,
    // Number mode
    lex: String,
    st: NumState,
    // Literal mode
    want: &'static [u8],
    wi: usize,
    lit: Json,
}

impl Parser {
    fn new() -> Self {
        Self {
            stk: Vec::new(),
            mode: Mode::Need,
            need: Need::Val,
            end: Json::Null,
            esc: false,
            hex: 0,
            hexv: 0,
            high: 0,
            as_key: false,
            buf: String::new(),
            lex: String::new(),
            st: NumState::Int,
            want: b"",
            wi: 0,
            lit: Json::Null,
        }
    }

    fn put(&mut self, pos: i32, v: Json) -> CoreResult<()> {
        match self.stk.pop() {
            None => {
                self.mode = Mode::Need;
                self.need = Need::End;
                self.end = v;
                Ok(())
            }
            Some(Frame::Arr(mut rev)) => {
                rev.push(v);
                self.stk.push(Frame::Arr(rev));
                self.mode = Mode::Need;
                self.need = Need::After;
                Ok(())
            }
            Some(Frame::Key(mut rev, key)) => {
                rev.push((key, v));
                self.stk.push(Frame::Obj(rev));
                self.mode = Mode::Need;
                self.need = Need::After;
                Ok(())
            }
            Some(Frame::Obj(_)) => fail(pos, "unexpected value"),
        }
    }

    fn step_need(&mut self, pos: i32, c: u32) -> CoreResult<()> {
        match self.need {
            Need::Val => {
                if is_ws(c) {
                    return Ok(());
                }
                if c == 93 {
                    match self.stk.last() {
                        Some(Frame::Arr(rev)) if rev.is_empty() => {
                            self.stk.pop();
                            return self.put(pos, Json::Arr(Vec::new()));
                        }
                        Some(Frame::Arr(_)) => return fail(pos, "trailing comma"),
                        _ => return fail(pos, "unexpected ]"),
                    }
                }
                if c == 91 {
                    self.stk.push(Frame::Arr(Vec::new()));
                    self.need = Need::Val;
                    return Ok(());
                }
                if c == 123 {
                    self.stk.push(Frame::Obj(Vec::new()));
                    self.need = Need::Key;
                    return Ok(());
                }
                if c == 34 {
                    self.mode = Mode::Str;
                    self.esc = false;
                    self.hex = 0;
                    self.hexv = 0;
                    self.high = 0;
                    self.as_key = false;
                    self.buf.clear();
                    return Ok(());
                }
                if c == 45 || is_digit(c) {
                    self.mode = Mode::Num;
                    self.lex.clear();
                    self.lex.push(char::from_u32(c).unwrap());
                    self.st = if c == 45 {
                        NumState::Minus
                    } else if c == 48 {
                        NumState::Zero
                    } else {
                        NumState::Int
                    };
                    return Ok(());
                }
                if c == 116 {
                    self.want = b"rue";
                    self.lit = Json::Bool(true);
                } else if c == 102 {
                    self.want = b"alse";
                    self.lit = Json::Bool(false);
                } else if c == 110 {
                    self.want = b"ull";
                    self.lit = Json::Null;
                } else {
                    return fail(pos, "unexpected char");
                }
                self.mode = Mode::Lit;
                self.wi = 0;
                Ok(())
            }
            Need::Key => {
                if is_ws(c) {
                    return Ok(());
                }
                if c == 125 {
                    match self.stk.last() {
                        Some(Frame::Obj(rev)) if rev.is_empty() => {
                            self.stk.pop();
                            return self.put(pos, Json::Obj(Vec::new()));
                        }
                        Some(Frame::Obj(_)) => return fail(pos, "trailing comma"),
                        _ => return fail(pos, "unexpected }"),
                    }
                }
                if c == 34 {
                    self.mode = Mode::Str;
                    self.esc = false;
                    self.hex = 0;
                    self.hexv = 0;
                    self.high = 0;
                    self.as_key = true;
                    self.buf.clear();
                    return Ok(());
                }
                fail(pos, "expected key")
            }
            Need::Colon => {
                if is_ws(c) {
                    return Ok(());
                }
                if c == 58 {
                    self.need = Need::Val;
                    return Ok(());
                }
                fail(pos, "expected colon")
            }
            Need::After => {
                if is_ws(c) {
                    return Ok(());
                }
                if c == 44 {
                    match self.stk.last() {
                        Some(Frame::Arr(_)) => {
                            self.need = Need::Val;
                            return Ok(());
                        }
                        Some(Frame::Obj(_)) => {
                            self.need = Need::Key;
                            return Ok(());
                        }
                        _ => return fail(pos, "unexpected comma"),
                    }
                }
                if c == 93 {
                    match self.stk.pop() {
                        Some(Frame::Arr(rev)) => return self.put(pos, Json::Arr(rev)),
                        _ => return fail(pos, "unexpected ]"),
                    }
                }
                if c == 125 {
                    match self.stk.pop() {
                        Some(Frame::Obj(rev)) => return self.put(pos, Json::Obj(rev)),
                        _ => return fail(pos, "unexpected }"),
                    }
                }
                fail(pos, "expected comma")
            }
            Need::End => {
                if is_ws(c) {
                    Ok(())
                } else {
                    fail(pos, "trailing junk")
                }
            }
        }
    }

    fn end_string(&mut self, pos: i32) -> CoreResult<()> {
        let s = core::mem::take(&mut self.buf);
        if self.as_key {
            match self.stk.pop() {
                Some(Frame::Obj(rev)) => {
                    self.stk.push(Frame::Key(rev, s));
                    self.mode = Mode::Need;
                    self.need = Need::Colon;
                    Ok(())
                }
                _ => fail(pos, "bad key"),
            }
        } else {
            self.put(pos, Json::Str(s))
        }
    }

    fn step_str(&mut self, pos: i32, c: u32) -> CoreResult<()> {
        if self.esc {
            if c == 117 {
                self.esc = false;
                self.hex = 4;
                self.hexv = 0;
                return Ok(());
            }
            if self.high != 0 {
                return fail(pos, "unpaired high surrogate");
            }
            let Some(ch) = esc_read(c) else {
                return fail(pos, "bad escape");
            };
            self.esc = false;
            self.buf.push(ch);
            return Ok(());
        }
        if self.hex != 0 {
            let Some(d) = hex_val(c) else {
                return fail(pos, "bad unicode escape");
            };
            if self.hex != 1 {
                self.hex -= 1;
                self.hexv = self.hexv * 16 + d;
                return Ok(());
            }
            let code = self.hexv * 16 + d;
            self.hex = 0;
            self.hexv = 0;
            if self.high == 0 {
                if is_low(code) {
                    return fail(pos, "unpaired low surrogate");
                }
                if is_high(code) {
                    self.high = code;
                } else {
                    self.buf.push(char::from_u32(code).unwrap());
                }
                return Ok(());
            }
            if !is_low(code) {
                return fail(pos, "unpaired high surrogate");
            }
            let combined = 65536 + (self.high - 55296) * 1024 + (code - 56320);
            self.buf.push(char::from_u32(combined).unwrap());
            self.high = 0;
            return Ok(());
        }
        if self.high != 0 {
            if c == 92 {
                self.esc = true;
                return Ok(());
            }
            return fail(pos, "unpaired high surrogate");
        }
        if c == 34 {
            return self.end_string(pos);
        }
        if c == 92 {
            self.esc = true;
            return Ok(());
        }
        if c < 32 {
            return fail(pos, "unescaped control");
        }
        if !is_scalar(c) {
            return fail(pos, "invalid unicode scalar");
        }
        self.buf.push(char::from_u32(c).unwrap());
        Ok(())
    }
}

pub fn parse(text: &str) -> CoreResult<Json> {
    let mut p = Parser::new();
    let mut pos: i32 = 0;
    for ch in text.chars() {
        let c = ch as u32;
        match p.mode {
            Mode::Need => p.step_need(pos, c)?,
            Mode::Str => p.step_str(pos, c)?,
            Mode::Num => {
                if num_cont(p.st, c) {
                    p.lex.push(ch);
                    p.st = num_next(p.st, c);
                } else {
                    if !can_end(p.st) {
                        return fail(pos, "incomplete number");
                    }
                    let lex = core::mem::take(&mut p.lex);
                    p.put(pos, Json::Num(lex))?;
                    p.step_need(pos, c)?;
                }
            }
            Mode::Lit => {
                if p.wi >= p.want.len() || p.want[p.wi] as u32 != c {
                    return fail(pos, "bad literal");
                }
                p.wi += 1;
                if p.wi == p.want.len() {
                    let lit = p.lit.clone();
                    p.put(pos, lit)?;
                }
            }
        }
        pos += 1;
    }
    match p.mode {
        Mode::Num => {
            if !can_end(p.st) {
                return fail(pos, "bad number");
            }
            let lex = core::mem::take(&mut p.lex);
            p.put(pos, Json::Num(lex))?;
            if p.need == Need::End {
                Ok(p.end)
            } else {
                fail(pos, "unexpected end")
            }
        }
        Mode::Need => {
            if p.need == Need::End {
                Ok(p.end)
            } else {
                fail(pos, "unexpected end")
            }
        }
        Mode::Str => fail(pos, "unterminated string"),
        Mode::Lit => fail(pos, "unexpected end"),
    }
}

// ---- Strict JSON writer -----------------------------------------------------

const HEX: &[u8; 16] = b"0123456789abcdef";

pub fn escape(s: &str) -> String {
    let mut out = String::with_capacity(s.len() + 2);
    out.push('"');
    for ch in s.chars() {
        let c = ch as u32;
        if c == 34 {
            out.push_str("\\\"");
        } else if c == 92 {
            out.push_str("\\\\");
        } else if c == 10 {
            out.push_str("\\n");
        } else if c == 13 {
            out.push_str("\\r");
        } else if c == 9 {
            out.push_str("\\t");
        } else if c == 8 {
            out.push_str("\\b");
        } else if c == 12 {
            out.push_str("\\f");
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

enum WriteJob<'a> {
    Lit(String),
    StaticLit(&'static str),
    Val(&'a Json),
    Arr { xs: &'a [Json], i: usize, first: bool },
    Obj { fs: &'a [Member], i: usize, first: bool },
}

pub fn write_with_fuel(mut fuel: u32, v: &Json) -> CoreResult<String> {
    let mut jobs = vec![WriteJob::Val(v)];
    let mut out = String::new();
    while let Some(h) = jobs.pop() {
        if fuel == 0 {
            return fail(22, "JSON encoding work limit");
        }
        fuel -= 1;
        match h {
            WriteJob::Lit(s) => out.push_str(&s),
            WriteJob::StaticLit(s) => out.push_str(s),
            WriteJob::Val(x) => match x {
                Json::Null => out.push_str("null"),
                Json::Bool(b) => out.push_str(if *b { "true" } else { "false" }),
                Json::Num(lex) => match parse(lex) {
                    Ok(Json::Num(_)) => out.push_str(lex),
                    _ => return fail(22, "invalid number lexeme"),
                },
                Json::Str(s) => out.push_str(&escape(s)),
                Json::Arr(items) => {
                    jobs.push(WriteJob::StaticLit("]"));
                    jobs.push(WriteJob::Arr {
                        xs: items.as_slice(),
                        i: 0,
                        first: true,
                    });
                    out.push('[');
                }
                Json::Obj(fields) => {
                    jobs.push(WriteJob::StaticLit("}"));
                    jobs.push(WriteJob::Obj {
                        fs: fields.as_slice(),
                        i: 0,
                        first: true,
                    });
                    out.push('{');
                }
            },
            WriteJob::Arr { xs, i, first } => {
                if i >= xs.len() {
                    continue;
                }
                jobs.push(WriteJob::Arr {
                    xs,
                    i: i + 1,
                    first: false,
                });
                jobs.push(WriteJob::Val(&xs[i]));
                if !first {
                    out.push(',');
                }
            }
            WriteJob::Obj { fs, i, first } => {
                if i >= fs.len() {
                    continue;
                }
                let (name, val) = &fs[i];
                jobs.push(WriteJob::Obj {
                    fs,
                    i: i + 1,
                    first: false,
                });
                jobs.push(WriteJob::Val(val));
                jobs.push(WriteJob::Lit(format!("{}:", escape(name))));
                if !first {
                    out.push(',');
                }
            }
        }
    }
    Ok(out)
}

pub fn write(v: &Json) -> CoreResult<String> {
    write_with_fuel(131_072, v)
}

// ---- The textual scan -------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Scan {
    pub quoted: bool,
    pub escaped: bool,
    pub depth: u32,
    pub work: u32,
}

impl Scan {
    pub const fn new() -> Self {
        Self {
            quoted: false,
            escaped: false,
            depth: 0,
            work: 0,
        }
    }
}

const fn opens(c: u32) -> bool {
    c == 91 || c == 123
}

const fn closes(c: u32) -> bool {
    c == 93 || c == 125
}

const fn structural(c: u32) -> bool {
    c == 34 || c == 44 || c == 58 || opens(c) || closes(c)
}

pub fn scan_step(s: &mut Scan, c: u32, wide: bool) {
    if s.quoted {
        if s.escaped {
            s.escaped = false;
        } else {
            s.quoted = c != 34;
            s.escaped = c == 92;
        }
        return;
    }
    s.quoted = c == 34;
    s.escaped = false;
    // Wrapping u32 arithmetic: a close at depth 0 wraps past every limit, as in 0.8.1.
    let add = if opens(c) { 1u32 } else { 0u32 };
    let sub = if closes(c) { 1u32 } else { 0u32 };
    s.depth = s.depth.wrapping_add(add).wrapping_sub(sub);
    let counted = if wide { structural(c) } else { !is_ws(c) };
    if counted {
        s.work = s.work.wrapping_add(1);
    }
}

fn scan_profile(text: &str, mut bytes: usize, work: u32, error: &str) -> CoreResult<()> {
    let mut s = Scan::new();
    let wide = work > WORK_MAX;
    for ch in text.chars() {
        let c = ch as u32;
        let size = utf8_width(c);
        if !is_scalar(c) {
            return fail(22, "invalid Unicode scalar");
        }
        if bytes < size {
            return fail(22, error);
        }
        scan_step(&mut s, c, wide);
        if s.depth > DEPTH_MAX || s.work > work {
            return fail(22, "JSON depth/work limit");
        }
        bytes -= size;
    }
    Ok(())
}

pub fn scan_text(text: &str, bytes: usize, work: u32, error: &str) -> CoreResult<()> {
    scan_profile(text, bytes, work, error)
}

// ---- AST validator ----------------------------------------------------------

fn string_cost(s: &str, mut budget: usize) -> CoreResult<usize> {
    for ch in s.chars() {
        let c = ch as u32;
        let w = utf8_width(c);
        if !is_scalar(c) || budget < w {
            return fail(22, "JSON string/byte limit");
        }
        budget -= w;
    }
    Ok(budget)
}

enum ValidJob<'a> {
    Val {
        v: &'a Json,
        depth: u32,
    },
    Items {
        xs: &'a [Json],
        i: usize,
        depth: u32,
    },
    Fields {
        fs: &'a [Member],
        i: usize,
        depth: u32,
        seen: BTreeSet<&'a str>,
    },
}

fn valid(mut fuel: u32, root: &Json, mut bytes: usize, mut cost: usize) -> CoreResult<()> {
    let mut jobs = vec![ValidJob::Val { v: root, depth: 0 }];
    while let Some(job) = jobs.pop() {
        if fuel == 0 {
            return fail(22, "JSON node limit");
        }
        fuel -= 1;
        match job {
            ValidJob::Val { v, depth } => match v {
                Json::Null | Json::Bool(_) => {}
                Json::Str(s) => {
                    bytes = string_cost(s, bytes)?;
                }
                Json::Num(lex) => {
                    let left = string_cost(lex, bytes)?;
                    if cp_length(lex) > 1024 {
                        return fail(22, "JSON numeric lexeme limit");
                    }
                    let parsed = parse(lex)?;
                    match parsed {
                        Json::Num(ref p_lex) if p_lex == lex => {}
                        _ => return fail(22, "invalid number lexeme"),
                    }
                    bytes = left;
                }
                Json::Arr(items) => {
                    if depth >= DEPTH_MAX {
                        return fail(22, "JSON depth limit");
                    }
                    jobs.push(ValidJob::Items {
                        xs: items.as_slice(),
                        i: 0,
                        depth: depth + 1,
                    });
                }
                Json::Obj(fields) => {
                    if depth >= DEPTH_MAX {
                        return fail(22, "JSON depth limit");
                    }
                    jobs.push(ValidJob::Fields {
                        fs: fields.as_slice(),
                        i: 0,
                        depth: depth + 1,
                        seen: BTreeSet::new(),
                    });
                }
            },
            ValidJob::Items { xs, i, depth } => {
                if i >= xs.len() {
                    continue;
                }
                jobs.push(ValidJob::Items {
                    xs,
                    i: i + 1,
                    depth,
                });
                jobs.push(ValidJob::Val { v: &xs[i], depth });
            }
            ValidJob::Fields {
                fs,
                i,
                depth,
                mut seen,
            } => {
                if i >= fs.len() {
                    continue;
                }
                let (key, value) = &fs[i];
                let left = string_cost(key, bytes)?;
                let length = cp_length(key);
                let count = i;
                if length > 256 || count >= 256 {
                    return fail(22, "JSON key limit");
                }
                let charge = (length + 1) * (count + 1);
                if cost < charge {
                    return fail(22, "JSON key comparison limit");
                }
                if !seen.insert(key.as_str()) {
                    return fail(22, "duplicate JSON key");
                }
                jobs.push(ValidJob::Fields {
                    fs,
                    i: i + 1,
                    depth,
                    seen,
                });
                jobs.push(ValidJob::Val { v: value, depth });
                bytes = left;
                cost -= charge;
            }
        }
    }
    Ok(())
}

fn limit_valid(bytes: usize) -> CoreResult<()> {
    if bytes > LARGE_BYTES_MAX {
        fail(22, "JSON limit exceeds 16 MiB")
    } else {
        Ok(())
    }
}

fn profile_valid(bytes: usize, work: u32) -> CoreResult<()> {
    limit_valid(bytes)?;
    if work > PROFILE_WORK_MAX {
        fail(22, format!("JSON profile work exceeds {}", PROFILE_WORK_MAX))
    } else {
        Ok(())
    }
}

pub fn validate(value: &Json) -> CoreResult<()> {
    valid(WORK_MAX, value, BYTES_MAX, BYTES_MAX)
}

pub fn read(text: &str) -> CoreResult<Json> {
    scan_profile(text, BYTES_MAX, WORK_MAX, "JSON exceeds 1 MiB")?;
    let value = parse(text)?;
    valid(WORK_MAX, &value, BYTES_MAX, BYTES_MAX)?;
    Ok(value)
}

pub fn encode(value: &Json) -> CoreResult<String> {
    valid(WORK_MAX, value, BYTES_MAX, BYTES_MAX)?;
    let text = write_with_fuel(131_072, value)?;
    scan_profile(&text, BYTES_MAX, WORK_MAX, "JSON exceeds 1 MiB")?;
    Ok(text)
}

pub fn validate_with_limit(value: &Json, bytes: usize) -> CoreResult<()> {
    limit_valid(bytes)?;
    valid(WORK_MAX, value, bytes, BYTES_MAX)
}

pub fn read_with_limit(text: &str, bytes: usize) -> CoreResult<Json> {
    limit_valid(bytes)?;
    scan_profile(text, bytes, WORK_MAX, "JSON byte limit")?;
    let value = parse(text)?;
    valid(WORK_MAX, &value, bytes, BYTES_MAX)?;
    Ok(value)
}

pub fn encode_with_limit(value: &Json, bytes: usize) -> CoreResult<String> {
    limit_valid(bytes)?;
    valid(WORK_MAX, value, bytes, BYTES_MAX)?;
    let text = write_with_fuel(131_072, value)?;
    scan_profile(&text, bytes, WORK_MAX, "JSON byte limit")?;
    Ok(text)
}

pub fn read_profile(text: &str, bytes: usize, work: u32) -> CoreResult<Json> {
    profile_valid(bytes, work)?;
    scan_profile(text, bytes, work, "JSON byte limit")?;
    let value = parse(text)?;
    valid(work, &value, bytes, (work.wrapping_mul(32)) as usize)?;
    Ok(value)
}

pub fn validate_profile(value: &Json, bytes: usize, work: u32) -> CoreResult<()> {
    profile_valid(bytes, work)?;
    valid(work, value, bytes, (work.wrapping_mul(32)) as usize)
}

pub fn encode_profile(value: &Json, bytes: usize, work: u32) -> CoreResult<String> {
    profile_valid(bytes, work)?;
    valid(work, value, bytes, (work.wrapping_mul(32)) as usize)?;
    let fuel = work.saturating_mul(4).max(131_072);
    let text = write_with_fuel(fuel, value)?;
    scan_profile(&text, bytes, work, "JSON byte limit")?;
    Ok(text)
}

// ---- Strict UTF-8 -----------------------------------------------------------

fn utf8(mut fuel: usize, bytes: &[u8], error: &str) -> CoreResult<String> {
    let mut remaining: u8 = 0;
    let mut code: u32 = 0;
    let mut minimum: u32 = 0;
    let mut out = String::with_capacity(bytes.len().min(4096));
    for &b in bytes {
        if fuel == 0 {
            return fail(22, error);
        }
        fuel -= 1;
        if remaining == 0 {
            if b < 128 {
                out.push(b as char);
            } else {
                if !(194..=244).contains(&b) {
                    return fail(22, "invalid UTF-8 lead");
                }
                if b < 224 {
                    remaining = 1;
                    code = (b % 32) as u32;
                    minimum = 128;
                } else if b < 240 {
                    remaining = 2;
                    code = (b % 16) as u32;
                    minimum = 2048;
                } else {
                    remaining = 3;
                    code = (b % 8) as u32;
                    minimum = 65536;
                }
            }
        } else {
            if !(128..=191).contains(&b) {
                return fail(22, "invalid UTF-8 continuation");
            }
            code = code * 64 + (b - 128) as u32;
            remaining -= 1;
            if remaining == 0 {
                if code < minimum || !is_scalar(code) {
                    return fail(22, "noncanonical UTF-8 scalar");
                }
                out.push(char::from_u32(code).unwrap());
            }
        }
    }
    if remaining != 0 {
        return fail(22, "truncated UTF-8");
    }
    Ok(out)
}

pub fn decode_utf8(bytes: &[u8]) -> CoreResult<String> {
    utf8(BYTES_MAX, bytes, "UTF-8 exceeds 1 MiB")
}

pub fn decode_utf8_with_limit(bytes: &[u8], limit: usize) -> CoreResult<String> {
    limit_valid(limit)?;
    utf8(limit, bytes, "UTF-8 byte limit")
}

pub fn read_bytes(bytes: &[u8]) -> CoreResult<Json> {
    let text = decode_utf8(bytes)?;
    read(&text)
}

pub fn read_bytes_with_limit(bytes: &[u8], limit: usize) -> CoreResult<Json> {
    let text = decode_utf8_with_limit(bytes, limit)?;
    read_with_limit(&text, limit)
}

pub fn read_bytes_profile(bytes: &[u8], limit: usize, work: u32) -> CoreResult<Json> {
    let text = decode_utf8_with_limit(bytes, limit)?;
    read_profile(&text, limit, work)
}

pub fn to_string_vec_contains(keys: &[&str], key: &str) -> bool {
    keys.contains(&key)
}

/// Convenience helper for building a JSON string value.
pub fn jstr(s: impl Into<String>) -> Json {
    Json::Str(s.into())
}

pub fn jnum(lex: impl Into<String>) -> Json {
    Json::Num(lex.into())
}

pub fn to_owned_err(msg: &str) -> String {
    msg.to_string()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn duplicate_keys_and_surrogates_rejected() {
        assert_eq!(read(r#"{"a":1,"a":2}"#).unwrap_err().message, "duplicate JSON key");
        assert_eq!(parse(r#""\uD800""#).unwrap_err().message, "unpaired high surrogate");
        assert_eq!(parse(r#""\uDC00""#).unwrap_err().message, "unpaired low surrogate");
        assert_eq!(parse(r#""\uD83D\uDE42""#).unwrap(), Json::Str("🙂".to_string()));
    }

    #[test]
    fn strict_utf8_checks() {
        assert_eq!(decode_utf8(&[0xC0, 0xAF]).unwrap_err().message, "invalid UTF-8 lead");
        assert_eq!(decode_utf8(&[0xED, 0xA0, 0x80]).unwrap_err().message, "noncanonical UTF-8 scalar");
        assert_eq!(decode_utf8(&[0xF0, 0x9F]).unwrap_err().message, "truncated UTF-8");
        assert_eq!(decode_utf8("🙂".as_bytes()).unwrap(), "🙂");
    }
}
