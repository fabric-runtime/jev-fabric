//! The codec's machines (`crates/jev-core/src/codec.rs` and `wire.rs`):
//! strict UTF-8 decoding, the textual scan that bounds depth and work before
//! parsing, the number grammar of the parser, the encoder's fuel, and the
//! wire's exact probability-mass tolerance.

use gdp_wired::prelude::*;
use jev_core::codec::{self, Json};
use jev_core::wire;

use crate::kit::{held, Agreement, Broken, Entry, Rng};

// ---- Strict UTF-8 (codec::decode_utf8) -------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule Utf8Rule {
        inputs { b: Nat }
        state { rem: Nat = 0, code: Nat = 0, min_cp: Nat = 0, failed: bool = false, count: Nat = 0, last: Nat = 0 }
        flags {
            start = rem == 0;
            ascii = rem == 0 && b < 128;
            lead = rem == 0 && b >= 194 && b <= 244;
            cont = rem != 0 && b >= 128 && b <= 191;
            last_byte = rem != 0 && b >= 128 && b <= 191 && rem == 1;
            canonical = (code * 64 + (b - 128)) >= min_cp
                && (code * 64 + (b - 128)) <= 1114111
                && ((code * 64 + (b - 128)) < 55296 || (code * 64 + (b - 128)) > 57343);
        }
        step {
            failed = failed || (!failed && ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical)));
            count = count + (if !failed && (ascii || (last_byte && canonical)) { 1 } else { 0 });
            last = if !failed && ascii {
                b
            } else if !failed && last_byte && canonical {
                code * 64 + (b - 128)
            } else {
                last
            };
            rem = if !failed && lead {
                if b < 224 { 1 } else if b < 240 { 2 } else { 3 }
            } else if !failed && cont && !last_byte {
                rem - 1
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                rem
            };
            code = if !failed && lead {
                if b < 224 { b - 192 } else if b < 240 { b - 224 } else { b - 240 }
            } else if !failed && cont && !last_byte {
                code * 64 + (b - 128)
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                code
            };
            min_cp = if !failed && lead {
                if b < 224 { 128 } else if b < 240 { 2048 } else { 65536 }
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                min_cp
            };
        }
        law rem_bounded("a sequence has at most three bytes left") {
            rem <= 3
        }
        step_law valid_scalar("every scalar decoded is a Unicode scalar: at most U+10FFFF, never a surrogate") {
            when { !failed && (flag::ascii || (flag::last_byte && flag::canonical)) }
            then { after.last <= 1114111 && (after.last < 55296 || after.last > 57343) }
        }
        step_law no_overlong("no overlong form: a multi-byte scalar is at least the smallest of its length") {
            when { !flag::start }
            then { after.count > count => after.last >= min_cp }
        }
        step_law stray_fails("a stray continuation byte fails") {
            when { !failed && rem == 0 && b >= 128 && b <= 193 }
            then { after.failed }
        }
        step_law failed_sticks("after a failure nothing more is decoded") {
            when { failed }
            then { after.count == count && after.failed }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule Utf8Surrogates {
        inputs { b: Nat }
        state { rem: Nat = 0, code: Nat = 0, min_cp: Nat = 0, failed: bool = false, count: Nat = 0, last: Nat = 0 }
        flags {
            start = rem == 0;
            ascii = rem == 0 && b < 128;
            lead = rem == 0 && b >= 194 && b <= 244;
            cont = rem != 0 && b >= 128 && b <= 191;
            last_byte = rem != 0 && b >= 128 && b <= 191 && rem == 1;
            canonical = (code * 64 + (b - 128)) >= min_cp && (code * 64 + (b - 128)) <= 1114111;
        }
        step {
            failed = failed || (!failed && ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical)));
            count = count + (if !failed && (ascii || (last_byte && canonical)) { 1 } else { 0 });
            last = if !failed && ascii {
                b
            } else if !failed && last_byte && canonical {
                code * 64 + (b - 128)
            } else {
                last
            };
            rem = if !failed && lead {
                if b < 224 { 1 } else if b < 240 { 2 } else { 3 }
            } else if !failed && cont && !last_byte {
                rem - 1
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                rem
            };
            code = if !failed && lead {
                if b < 224 { b - 192 } else if b < 240 { b - 224 } else { b - 240 }
            } else if !failed && cont && !last_byte {
                code * 64 + (b - 128)
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                code
            };
            min_cp = if !failed && lead {
                if b < 224 { 128 } else if b < 240 { 2048 } else { 65536 }
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                min_cp
            };
        }
        law rem_bounded("a sequence has at most three bytes left") { rem <= 3 }
        step_law valid_scalar("every scalar decoded is a Unicode scalar: at most U+10FFFF, never a surrogate") {
            when { !failed && (flag::ascii || (flag::last_byte && flag::canonical)) }
            then { after.last <= 1114111 && (after.last < 55296 || after.last > 57343) }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule Utf8NoMin {
        inputs { b: Nat }
        state { rem: Nat = 0, code: Nat = 0, min_cp: Nat = 0, failed: bool = false, count: Nat = 0, last: Nat = 0 }
        flags {
            start = rem == 0;
            ascii = rem == 0 && b < 128;
            lead = rem == 0 && b >= 194 && b <= 244;
            cont = rem != 0 && b >= 128 && b <= 191;
            last_byte = rem != 0 && b >= 128 && b <= 191 && rem == 1;
            canonical = (code * 64 + (b - 128)) <= 1114111
                && ((code * 64 + (b - 128)) < 55296 || (code * 64 + (b - 128)) > 57343);
        }
        step {
            failed = failed || (!failed && ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical)));
            count = count + (if !failed && (ascii || (last_byte && canonical)) { 1 } else { 0 });
            last = if !failed && ascii {
                b
            } else if !failed && last_byte && canonical {
                code * 64 + (b - 128)
            } else {
                last
            };
            rem = if !failed && lead {
                if b < 224 { 1 } else if b < 240 { 2 } else { 3 }
            } else if !failed && cont && !last_byte {
                rem - 1
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                rem
            };
            code = if !failed && lead {
                if b < 224 { b - 192 } else if b < 240 { b - 224 } else { b - 240 }
            } else if !failed && cont && !last_byte {
                code * 64 + (b - 128)
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                code
            };
            min_cp = if !failed && lead {
                if b < 224 { 128 } else if b < 240 { 2048 } else { 65536 }
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                min_cp
            };
        }
        law rem_bounded("a sequence has at most three bytes left") { rem <= 3 }
        step_law no_overlong("no overlong form: a multi-byte scalar is at least the smallest of its length") {
            when { !flag::start }
            then { after.count > count => after.last >= min_cp }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule Utf8StrayAscii {
        inputs { b: Nat }
        state { rem: Nat = 0, code: Nat = 0, min_cp: Nat = 0, failed: bool = false, count: Nat = 0, last: Nat = 0 }
        flags {
            start = rem == 0;
            ascii = rem == 0 && (b < 128 || (b >= 128 && b <= 191));
            lead = rem == 0 && b >= 194 && b <= 244;
            cont = rem != 0 && b >= 128 && b <= 191;
            last_byte = rem != 0 && b >= 128 && b <= 191 && rem == 1;
            canonical = (code * 64 + (b - 128)) >= min_cp
                && (code * 64 + (b - 128)) <= 1114111
                && ((code * 64 + (b - 128)) < 55296 || (code * 64 + (b - 128)) > 57343);
        }
        step {
            failed = failed || (!failed && ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical)));
            count = count + (if !failed && (ascii || (last_byte && canonical)) { 1 } else { 0 });
            last = if !failed && ascii {
                b
            } else if !failed && last_byte && canonical {
                code * 64 + (b - 128)
            } else {
                last
            };
            rem = if !failed && lead {
                if b < 224 { 1 } else if b < 240 { 2 } else { 3 }
            } else if !failed && cont && !last_byte {
                rem - 1
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                rem
            };
            code = if !failed && lead {
                if b < 224 { b - 192 } else if b < 240 { b - 224 } else { b - 240 }
            } else if !failed && cont && !last_byte {
                code * 64 + (b - 128)
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                code
            };
            min_cp = if !failed && lead {
                if b < 224 { 128 } else if b < 240 { 2048 } else { 65536 }
            } else if !failed && ((ascii || (last_byte && canonical)) || ((start && !ascii && !lead) || (!start && !cont) || (last_byte && !canonical))) {
                0
            } else {
                min_cp
            };
        }
        law rem_bounded("a sequence has at most three bytes left") { rem <= 3 }
        step_law stray_fails("a stray continuation byte fails") {
            when { !failed && rem == 0 && b >= 128 && b <= 193 }
            then { after.failed }
        }
    }
}

fn utf8_held() -> Agreement {
    let interesting = [
        0u8, 65, 127, 128, 143, 159, 160, 191, 192, 193, 194, 223, 224, 237, 239, 240, 243, 244,
        245, 255,
    ];
    let mut checked = 0usize;
    for t in 0..1500u32 {
        let mut r = Rng::new(31 + t);
        let mut rule = Utf8Rule::new(Utf8RuleParams {}).unwrap();
        let mut bytes: Vec<u8> = Vec::new();
        for _ in 0..10 {
            let b = if r.next(3) == 0 {
                r.next(256) as u8
            } else {
                interesting[r.next(interesting.len())]
            };
            bytes.push(b);
            rule.step(Utf8RuleInput { b: b as u64 }).unwrap();
            checked += 1;
            let st = rule.state();
            match codec::decode_utf8(&bytes) {
                Ok(s) => {
                    let cps: Vec<u64> = s.chars().map(|c| c as u64).collect();
                    if st.failed
                        || st.rem != 0
                        || st.count != cps.len() as u64
                        || cps.last().is_some_and(|&last| st.last != last)
                    {
                        return Agreement::fail(checked, format!("utf8 mismatch on {bytes:?}"));
                    }
                }
                Err(e) => {
                    if e.message == "truncated UTF-8" {
                        if st.failed {
                            return Agreement::fail(checked, format!("utf8 truncated mismatch on {bytes:?}"));
                        }
                    } else if !st.failed {
                        return Agreement::fail(checked, format!("utf8 error mismatch on {bytes:?}"));
                    }
                }
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Textual scan (codec::scan_step) ---------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ScanChar {
    Open = 0,
    Close = 1,
    Quote = 2,
    Slash = 3,
    Space = 4,
    Other = 5,
}

fn scan_char_ch(c: ScanChar) -> char {
    match c {
        ScanChar::Open => '[',
        ScanChar::Close => ']',
        ScanChar::Quote => '"',
        ScanChar::Slash => '\\',
        ScanChar::Space => ' ',
        ScanChar::Other => 'a',
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ScanRule {
        params { max_d: Nat, max_w: Nat }
        inputs { c: ScanChar }
        state { quoted: bool = false, escaped: bool = false, depth: Nat = 0, work: Nat = 0, failed: bool = false }
        flags {
            in_string = quoted;
            ends = quoted && !escaped && c == ScanChar::Quote;
            underflow = !quoted && c == ScanChar::Close && depth == 0;
        }
        step {
            quoted = if failed { quoted } else if quoted { !ends } else { c == ScanChar::Quote };
            escaped = if failed { escaped } else { quoted && !escaped && c == ScanChar::Slash };
            depth = if failed {
                depth
            } else if !quoted && c == ScanChar::Open {
                depth + 1
            } else if !quoted && c == ScanChar::Close {
                depth - 1
            } else {
                depth
            };
            work = if failed {
                work
            } else {
                work + (if !quoted && c != ScanChar::Space { 1 } else { 0 })
            };
            failed = failed
                || underflow
                || (if !quoted && c == ScanChar::Open { depth + 1 } else if !quoted && c == ScanChar::Close { depth - 1 } else { depth }) > max_d
                || (work + (if !quoted && c != ScanChar::Space { 1 } else { 0 })) > max_w;
        }
        law bounded("depth and work never pass their limits unless the scan failed") {
            failed || (depth <= max_d && work <= max_w)
        }
        step_law string_ignored("inside a string nothing counts toward depth or work") {
            when { flag::in_string }
            then { after.depth == depth && after.work == work }
        }
        step_law escaped_stays("an escaped character never ends a string") {
            when { !failed && quoted && escaped }
            then { after.quoted }
        }
        step_law close_underflow("a close at depth 0 fails (no saturating underflow)") {
            when { !quoted && depth == 0 && c == ScanChar::Close }
            then { after.failed }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ScanCountStrings {
        params { max_d: Nat, max_w: Nat }
        inputs { c: ScanChar }
        state { quoted: bool = false, escaped: bool = false, depth: Nat = 0, work: Nat = 0, failed: bool = false }
        flags {
            in_string = quoted;
            ends = quoted && !escaped && c == ScanChar::Quote;
            underflow = !quoted && c == ScanChar::Close && depth == 0;
        }
        step {
            quoted = if failed { quoted } else if quoted { !ends } else { c == ScanChar::Quote };
            escaped = if failed { escaped } else { quoted && !escaped && c == ScanChar::Slash };
            depth = if failed {
                depth
            } else if !quoted && c == ScanChar::Open {
                depth + 1
            } else if !quoted && c == ScanChar::Close {
                depth - 1
            } else {
                depth
            };
            work = if failed { work } else { work + (if c != ScanChar::Space { 1 } else { 0 }) };
            failed = failed
                || underflow
                || (if !quoted && c == ScanChar::Open { depth + 1 } else if !quoted && c == ScanChar::Close { depth - 1 } else { depth }) > max_d
                || (work + (if c != ScanChar::Space { 1 } else { 0 })) > max_w;
        }
        law bounded("depth and work never pass their limits unless the scan failed") {
            failed || (depth <= max_d && work <= max_w)
        }
        step_law string_ignored("inside a string nothing counts toward depth or work") {
            when { flag::in_string }
            then { after.depth == depth && after.work == work }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ScanIgnoreEscape {
        params { max_d: Nat, max_w: Nat }
        inputs { c: ScanChar }
        state { quoted: bool = false, escaped: bool = false, depth: Nat = 0, work: Nat = 0, failed: bool = false }
        flags {
            ends = quoted && c == ScanChar::Quote;
            underflow = !quoted && c == ScanChar::Close && depth == 0;
        }
        step {
            quoted = if failed { quoted } else if quoted { !ends } else { c == ScanChar::Quote };
            escaped = if failed { escaped } else { quoted && c == ScanChar::Slash };
            depth = if failed {
                depth
            } else if !quoted && c == ScanChar::Open {
                depth + 1
            } else if !quoted && c == ScanChar::Close {
                depth - 1
            } else {
                depth
            };
            work = if failed { work } else { work + (if !quoted && c != ScanChar::Space { 1 } else { 0 }) };
            failed = failed
                || underflow
                || (if !quoted && c == ScanChar::Open { depth + 1 } else if !quoted && c == ScanChar::Close { depth - 1 } else { depth }) > max_d
                || (work + (if !quoted && c != ScanChar::Space { 1 } else { 0 })) > max_w;
        }
        law bounded("depth and work never pass their limits unless the scan failed") {
            failed || (depth <= max_d && work <= max_w)
        }
        step_law escaped_stays("an escaped character never ends a string") {
            when { !failed && quoted && escaped }
            then { after.quoted }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ScanSaturate {
        params { max_d: Nat, max_w: Nat }
        inputs { c: ScanChar }
        state { quoted: bool = false, escaped: bool = false, depth: Nat = 0, work: Nat = 0, failed: bool = false }
        flags {
            ends = quoted && !escaped && c == ScanChar::Quote;
        }
        step {
            quoted = if failed { quoted } else if quoted { !ends } else { c == ScanChar::Quote };
            escaped = if failed { escaped } else { quoted && !escaped && c == ScanChar::Slash };
            depth = if failed {
                depth
            } else if !quoted && c == ScanChar::Open {
                depth + 1
            } else if !quoted && c == ScanChar::Close {
                depth - 1
            } else {
                depth
            };
            work = if failed { work } else { work + (if !quoted && c != ScanChar::Space { 1 } else { 0 }) };
            failed = failed
                || (if !quoted && c == ScanChar::Open { depth + 1 } else if !quoted && c == ScanChar::Close { depth - 1 } else { depth }) > max_d
                || (work + (if !quoted && c != ScanChar::Space { 1 } else { 0 })) > max_w;
        }
        law bounded("depth and work never pass their limits unless the scan failed") {
            failed || (depth <= max_d && work <= max_w)
        }
        step_law close_underflow("a close at depth 0 fails (no saturating underflow)") {
            when { !quoted && depth == 0 && c == ScanChar::Close }
            then { after.failed }
        }
    }
}

fn scan_held() -> Agreement {
    let chars = [
        ScanChar::Open,
        ScanChar::Close,
        ScanChar::Quote,
        ScanChar::Slash,
        ScanChar::Space,
        ScanChar::Other,
    ];
    let mut checked = 0usize;
    for t in 0..1500u32 {
        let mut r = Rng::new(41 + t);
        let max_d = 1 + r.next(4) as u64;
        let max_w = 2 + r.next(10) as u64;
        let mut rule = ScanRule::new(ScanRuleParams { max_d, max_w }).unwrap();
        let mut s = codec::Scan {
            quoted: false,
            escaped: false,
            depth: 0,
            work: 0,
        };
        let mut stopped = false;
        for _ in 0..14 {
            let c = chars[r.next(chars.len())];
            if !stopped {
                codec::scan_step(&mut s, scan_char_ch(c) as u32, false);
            }
            let over = s.depth as u64 > max_d || s.work as u64 > max_w;
            rule.step(ScanRuleInput { c }).unwrap();
            checked += 1;
            let st = rule.state();
            if stopped || over {
                if !st.failed {
                    return Agreement::fail(checked, "scan expected failed=true");
                }
            } else if st.failed
                || st.quoted != s.quoted
                || st.escaped != s.escaped
                || st.depth != s.depth as u64
                || st.work != s.work as u64
            {
                return Agreement::fail(checked, "scan state mismatch");
            }
            stopped = stopped || over;
        }
    }
    Agreement::ok(checked)
}

fn scan_at_64_held() -> Agreement {
    let chars = [
        ScanChar::Open,
        ScanChar::Close,
        ScanChar::Quote,
        ScanChar::Slash,
        ScanChar::Space,
        ScanChar::Other,
    ];
    let mut checked = 0usize;
    for t in 0..400u32 {
        let mut r = Rng::new(43 + t);
        let mut rule = ScanRule::new(ScanRuleParams {
            max_d: 64,
            max_w: 32768,
        })
        .unwrap();
        let mut text = String::new();
        for _ in 0..80 {
            let c = if r.next(3) == 0 {
                chars[r.next(chars.len())]
            } else {
                ScanChar::Open
            };
            text.push(scan_char_ch(c));
            let ok = codec::scan_text(&text, 1 << 20, 32768, "x").is_ok();
            rule.step(ScanRuleInput { c }).unwrap();
            checked += 1;
            if rule.state().failed != !ok {
                return Agreement::fail(checked, "scan_text at 64 mismatch");
            }
            if !ok {
                break;
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Number grammar --------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum NumState {
    Minus = 0,
    Zero = 1,
    Int = 2,
    Dot = 3,
    Frac = 4,
    ExpE = 5,
    ESign = 6,
    Exp = 7,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum NumChar {
    Zero = 0,
    Digit = 1,
    Minus = 2,
    Plus = 3,
    Dot = 4,
    ExpE = 5,
    End = 6,
}

fn nc_char(c: NumChar) -> char {
    match c {
        NumChar::Zero => '0',
        NumChar::Digit => '7',
        NumChar::Minus => '-',
        NumChar::Plus => '+',
        NumChar::Dot => '.',
        NumChar::ExpE => 'e',
        NumChar::End => ']',
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule NumberGrammar {
        inputs { c: NumChar }
        state { st: NumState = NumState::Int, started: bool = false, done: bool = false, failed: bool = false }
        flags {
            digit = c == NumChar::Zero || c == NumChar::Digit;
            cont = (st == NumState::Minus && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Zero && (c == NumChar::Dot || c == NumChar::ExpE))
                || (st == NumState::Int && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::Dot || c == NumChar::ExpE))
                || (st == NumState::Dot && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Frac && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::ExpE))
                || (st == NumState::ExpE && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::Minus || c == NumChar::Plus))
                || (st == NumState::ESign && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Exp && (c == NumChar::Zero || c == NumChar::Digit));
            can_end = st == NumState::Zero || st == NumState::Int || st == NumState::Frac || st == NumState::Exp;
        }
        step {
            st = if !done && !failed && !started {
                if c == NumChar::Minus { NumState::Minus } else if c == NumChar::Zero { NumState::Zero } else { NumState::Int }
            } else if !done && !failed && started && cont {
                if st == NumState::Minus {
                    if c == NumChar::Zero { NumState::Zero } else { NumState::Int }
                } else if st == NumState::Zero {
                    if c == NumChar::Dot { NumState::Dot } else { NumState::ExpE }
                } else if st == NumState::Int {
                    if digit { NumState::Int } else if c == NumChar::Dot { NumState::Dot } else { NumState::ExpE }
                } else if st == NumState::Dot {
                    NumState::Frac
                } else if st == NumState::Frac {
                    if digit { NumState::Frac } else { NumState::ExpE }
                } else if st == NumState::ExpE {
                    if digit { NumState::Exp } else { NumState::ESign }
                } else {
                    NumState::Exp
                }
            } else {
                st
            };
            started = started || (!done && !failed && !started);
            done = done || (!done && !failed && started && !cont && can_end);
            failed = failed
                || (!done && !failed && started && !cont && !can_end)
                || (!done && !failed && !started && !(c == NumChar::Minus || digit));
        }
        law valid_end("a number ends only in a state that can end it: never after a sign, a dot or an e") {
            done => (st == NumState::Zero || st == NumState::Int || st == NumState::Frac || st == NumState::Exp)
        }
        step_law no_leading_zero_digit("a leading zero is never followed by a digit") {
            when { started && !done && !failed && st == NumState::Zero && flag::digit }
            then { after.st == NumState::Zero }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule NumberDotEnds {
        inputs { c: NumChar }
        state { st: NumState = NumState::Int, started: bool = false, done: bool = false, failed: bool = false }
        flags {
            digit = c == NumChar::Zero || c == NumChar::Digit;
            cont = (st == NumState::Minus && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Zero && (c == NumChar::Dot || c == NumChar::ExpE))
                || (st == NumState::Int && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::Dot || c == NumChar::ExpE))
                || (st == NumState::Dot && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Frac && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::ExpE))
                || (st == NumState::ExpE && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::Minus || c == NumChar::Plus))
                || (st == NumState::ESign && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Exp && (c == NumChar::Zero || c == NumChar::Digit));
            can_end = st == NumState::Zero || st == NumState::Int || st == NumState::Frac || st == NumState::Exp || st == NumState::Dot;
        }
        step {
            st = if !done && !failed && !started {
                if c == NumChar::Minus { NumState::Minus } else if c == NumChar::Zero { NumState::Zero } else { NumState::Int }
            } else if !done && !failed && started && cont {
                if st == NumState::Minus {
                    if c == NumChar::Zero { NumState::Zero } else { NumState::Int }
                } else if st == NumState::Zero {
                    if c == NumChar::Dot { NumState::Dot } else { NumState::ExpE }
                } else if st == NumState::Int {
                    if digit { NumState::Int } else if c == NumChar::Dot { NumState::Dot } else { NumState::ExpE }
                } else if st == NumState::Dot {
                    NumState::Frac
                } else if st == NumState::Frac {
                    if digit { NumState::Frac } else { NumState::ExpE }
                } else if st == NumState::ExpE {
                    if digit { NumState::Exp } else { NumState::ESign }
                } else {
                    NumState::Exp
                }
            } else {
                st
            };
            started = started || (!done && !failed && !started);
            done = done || (!done && !failed && started && !cont && can_end);
            failed = failed
                || (!done && !failed && started && !cont && !can_end)
                || (!done && !failed && !started && !(c == NumChar::Minus || digit));
        }
        law valid_end("a number ends only in a state that can end it: never after a sign, a dot or an e") {
            done => (st == NumState::Zero || st == NumState::Int || st == NumState::Frac || st == NumState::Exp)
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule NumberZeroGoesOn {
        inputs { c: NumChar }
        state { st: NumState = NumState::Int, started: bool = false, done: bool = false, failed: bool = false }
        flags {
            digit = c == NumChar::Zero || c == NumChar::Digit;
            cont = (st == NumState::Minus && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Zero && (c == NumChar::Dot || c == NumChar::ExpE || c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Int && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::Dot || c == NumChar::ExpE))
                || (st == NumState::Dot && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Frac && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::ExpE))
                || (st == NumState::ExpE && (c == NumChar::Zero || c == NumChar::Digit || c == NumChar::Minus || c == NumChar::Plus))
                || (st == NumState::ESign && (c == NumChar::Zero || c == NumChar::Digit))
                || (st == NumState::Exp && (c == NumChar::Zero || c == NumChar::Digit));
            can_end = st == NumState::Zero || st == NumState::Int || st == NumState::Frac || st == NumState::Exp;
        }
        step {
            st = if !done && !failed && !started {
                if c == NumChar::Minus { NumState::Minus } else if c == NumChar::Zero { NumState::Zero } else { NumState::Int }
            } else if !done && !failed && started && cont {
                if st == NumState::Minus {
                    if c == NumChar::Zero { NumState::Zero } else { NumState::Int }
                } else if st == NumState::Zero {
                    if c == NumChar::Dot { NumState::Dot } else if digit { NumState::Int } else { NumState::ExpE }
                } else if st == NumState::Int {
                    if digit { NumState::Int } else if c == NumChar::Dot { NumState::Dot } else { NumState::ExpE }
                } else if st == NumState::Dot {
                    NumState::Frac
                } else if st == NumState::Frac {
                    if digit { NumState::Frac } else { NumState::ExpE }
                } else if st == NumState::ExpE {
                    if digit { NumState::Exp } else { NumState::ESign }
                } else {
                    NumState::Exp
                }
            } else {
                st
            };
            started = started || (!done && !failed && !started);
            done = done || (!done && !failed && started && !cont && can_end);
            failed = failed
                || (!done && !failed && started && !cont && !can_end)
                || (!done && !failed && !started && !(c == NumChar::Minus || digit));
        }
        step_law no_leading_zero_digit("a leading zero is never followed by a digit") {
            when { started && !done && !failed && st == NumState::Zero && flag::digit }
            then { after.st == NumState::Zero }
        }
    }
}

fn number_held() -> Agreement {
    let mut r = Rng::new(53);
    let starts = [NumChar::Minus, NumChar::Zero, NumChar::Digit];
    let rest = [
        NumChar::Zero,
        NumChar::Digit,
        NumChar::Digit,
        NumChar::Minus,
        NumChar::Plus,
        NumChar::Dot,
        NumChar::ExpE,
    ];
    for t in 0..4000 {
        let mut tokens = vec![starts[r.next(starts.len())]];
        for _ in 0..r.next(6) {
            tokens.push(rest[r.next(rest.len())]);
        }
        tokens.push(NumChar::End);
        let mut rule = NumberGrammar::new(NumberGrammarParams {}).unwrap();
        let mut consumed_all = true;
        for &tok in &tokens {
            let before_live = !rule.state().done && !rule.state().failed;
            rule.step(NumberGrammarInput { c: tok }).unwrap();
            let after_ended = rule.state().done || rule.state().failed;
            if tok != NumChar::End && before_live && after_ended {
                consumed_all = false;
            }
        }
        let accepts = consumed_all && rule.state().done;
        let lex: String = tokens
            .iter()
            .filter(|&&x| x != NumChar::End)
            .map(|&x| nc_char(x))
            .collect();
        let text = format!("[{lex}]");
        let real = codec::parse(&text);
        if real.is_ok() != accepts {
            return Agreement::fail(
                t,
                format!(
                    "number: {text} is {} by parser, {} by rule",
                    if real.is_ok() { "accepted" } else { "refused" },
                    if accepts { "accepted" } else { "refused" }
                ),
            );
        }
        if let Ok(Json::Arr(items)) = real {
            let first = match items.first() {
                Some(Json::Num(s)) => s.as_str(),
                _ => "",
            };
            if first != lex {
                return Agreement::fail(t, format!("number: {text} parsed to {first}"));
            }
        }
    }
    Agreement::ok(4000)
}

// ---- Encoder fuel ----------------------------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule EncoderFuel {
        params { fuel: Nat }
        inputs { job: bool }
        state { used: Nat = 0, written: Nat = 0, failed: bool = false }
        flags {
            runs = job && !failed && used < fuel;
            starves = job && !failed && used >= fuel;
        }
        step {
            used = used + (if runs { 1 } else { 0 });
            written = written + (if runs { 1 } else { 0 });
            failed = failed || starves;
        }
        law bounded("encoding_without_fuel_fails: no job runs past the fuel") {
            used <= fuel
        }
        step_law empty_fails("a job with no fuel left fails the encoding") {
            when { job && used >= fuel }
            then { after.failed }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule EncoderFuelFree {
        params { fuel: Nat }
        inputs { job: bool }
        state { used: Nat = 0, written: Nat = 0, failed: bool = false }
        flags {
            runs = job && !failed;
        }
        step {
            used = used + (if runs { 1 } else { 0 });
            written = written + (if runs { 1 } else { 0 });
            failed = failed;
        }
        law bounded("encoding_without_fuel_fails: no job runs past the fuel") {
            used <= fuel
        }
    }
}

fn jobs_of(v: &Json) -> usize {
    match v {
        Json::Arr(items) => 3 + items.len() + items.iter().map(jobs_of).sum::<usize>(),
        Json::Obj(fields) => {
            3 + 2 * fields.len() + fields.iter().map(|(_, x)| jobs_of(x)).sum::<usize>()
        }
        _ => 1,
    }
}

fn random_json(r: &mut Rng, depth: usize) -> Json {
    let k = if depth > 3 { r.next(4) } else { r.next(6) };
    match k {
        0 => Json::Null,
        1 => Json::Bool(r.next(2) == 0),
        2 => Json::Num(["0", "-1500", "12"][r.next(3)].to_string()),
        3 => Json::Str(["", "a", "\"\n"][r.next(3)].to_string()),
        4 => {
            let n = r.next(4);
            Json::Arr((0..n).map(|_| random_json(r, depth + 1)).collect())
        }
        _ => {
            let n = r.next(4);
            Json::Obj(
                (0..n)
                    .map(|i| (format!("k{i}"), random_json(r, depth + 1)))
                    .collect(),
            )
        }
    }
}

fn fuel_held() -> Agreement {
    let mut checked = 0usize;
    for t in 0..800u32 {
        let mut r = Rng::new(61 + t);
        let v = random_json(&mut r, 0);
        let jobs = jobs_of(&v);
        let f = (jobs as i64 + r.next(5) as i64 - 2).max(0) as u64;
        let mut rule = EncoderFuel::new(EncoderFuelParams { fuel: f }).unwrap();
        for _ in 0..jobs {
            rule.step(EncoderFuelInput { job: true }).unwrap();
            checked += 1;
        }
        let end_failed = rule.state().failed;
        match codec::write_with_fuel(f as u32, &v) {
            Ok(text) => {
                if end_failed {
                    return Agreement::fail(checked, format!("fuel {f} for {jobs} jobs: writer wrote, rule failed"));
                }
                if codec::parse(&text).is_err() {
                    return Agreement::fail(checked, "encoder fuel: output that does not parse back");
                }
            }
            Err(e) => {
                if !end_failed {
                    return Agreement::fail(checked, format!("fuel {f} for {jobs} jobs: writer failed, rule wrote"));
                }
                if e.message != "JSON encoding work limit" {
                    return Agreement::fail(checked, format!("encoder fuel: {}", e.message));
                }
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Exact probability mass tolerance --------------------------------------

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ProbabilityMass {
        params { unit: Nat }
        inputs { total: Nat, all_le_unit: bool }
        state { taken: Nat = 0 }
        flags {
            ok = all_le_unit && total * 100 >= unit * 98 && total * 100 <= unit * 102;
        }
        step {
            taken = taken + (if ok { 1 } else { 0 });
        }
        step_law mass_window("a distribution is taken only with its mass within [0.98, 1.02]") {
            then { after.taken > taken => (total * 100 >= unit * 98 && total * 100 <= unit * 102) }
        }
        step_law bounded_probs("no probability above 1 is taken") {
            then { after.taken > taken => all_le_unit }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule ProbabilityMassLoose {
        params { unit: Nat }
        inputs { total: Nat, all_le_unit: bool }
        state { taken: Nat = 0 }
        flags {
            ok = all_le_unit && total * 100 >= unit * 98 && total * 100 <= unit * 103;
        }
        step {
            taken = taken + (if ok { 1 } else { 0 });
        }
        step_law mass_window("a distribution is taken only with its mass within [0.98, 1.02]") {
            then { after.taken > taken => (total * 100 >= unit * 98 && total * 100 <= unit * 102) }
        }
    }
}

const UNIT: u64 = 1_000_000;

fn lex_of(p: u64, r: &mut Rng) -> String {
    let whole = p / UNIT;
    let frac = p % UNIT;
    let plain = format!("{whole}.{frac:06}");
    match r.next(3) {
        0 => plain,
        1 => format!("{p}e-6"),
        _ => format!("{plain}{}", "0".repeat(r.next(20))),
    }
}

fn mass_held() -> Agreement {
    let targets = [980_000i64, 979_999, 1_020_000, 1_020_001, 1_000_000, 500_000];
    let mut checked = 0usize;
    for t in 0..600u32 {
        let mut r = Rng::new(71 + t);
        for _ in 0..4 {
            let n = 1 + r.next(4);
            let target = targets[r.next(targets.len())];
            let mut ps: Vec<u64> = (0..n).map(|_| r.next((UNIT as usize) / n) as u64).collect();
            let rest_sum: i64 = ps[1..].iter().map(|&x| x as i64).sum();
            let fix = target - rest_sum;
            let jitter = if r.next(4) == 0 { r.next(3) as i64 - 1 } else { 0 };
            ps[0] = (fix + jitter).max(0) as u64;
            if r.next(8) == 0 {
                ps[0] = UNIT + 1;
            }
            let criteria: String = (0..n)
                .map(|j| format!("\"k{j}\":null"))
                .collect::<Vec<_>>()
                .join(",");
            let req_text = format!(
                r#"{{"state":{{}},"questions":{{"q":{{"type":"choice","instructions":"x","criteria":{{{criteria}}}}}}}}}"#
            );
            let probs: String = ps
                .iter()
                .enumerate()
                .map(|(j, &p)| format!("\"k{j}\":{}", lex_of(p, &mut r)))
                .collect::<Vec<_>>()
                .join(",");
            let resp_text = format!(
                r#"{{"model":"jev","answers":{{"q":{{"type":"choice","choice":"k0","confidence":1,"probabilities":{{{probs}}}}}}},"usage":{{"input_tokens":0,"output_tokens":0}}}}"#
            );
            let parsed_req = wire::request(&req_text).expect("valid mass test request");
            let real_ok = wire::response(&resp_text, &parsed_req).is_ok();

            let mut rule = ProbabilityMass::new(ProbabilityMassParams { unit: UNIT }).unwrap();
            let total: u64 = ps.iter().sum();
            let all_le_unit = ps.iter().all(|&p| p <= UNIT);
            rule.step(ProbabilityMassInput { total, all_le_unit }).unwrap();
            checked += 1;
            let taken = rule.state().taken == 1;
            if taken != real_ok {
                return Agreement::fail(
                    checked,
                    format!("mass: {ps:?} is real={real_ok} vs rule={taken}"),
                );
            }
        }
    }
    Agreement::ok(checked)
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::rule(
            "strict UTF-8",
            "utf-8",
            Utf8Rule::machine(),
            Utf8Rule::laws(),
            Utf8Rule::step_laws(),
            vec![
                Broken::rule(
                    "surrogates decoded",
                    Utf8Surrogates::machine(),
                    Utf8Surrogates::laws(),
                    Utf8Surrogates::step_laws(),
                ),
                Broken::rule(
                    "no minimum per sequence length (overlong forms)",
                    Utf8NoMin::machine(),
                    Utf8NoMin::laws(),
                    Utf8NoMin::step_laws(),
                ),
                Broken::rule(
                    "a stray continuation byte taken as a character",
                    Utf8StrayAscii::machine(),
                    Utf8StrayAscii::laws(),
                    Utf8StrayAscii::step_laws(),
                ),
            ],
            vec![held(
                "Codec.decodeUtf8 on every prefix of random bytes",
                utf8_held,
            )],
        ),
        Entry::rule(
            "the textual scan",
            "scan",
            ScanRule::machine(),
            ScanRule::laws(),
            ScanRule::step_laws(),
            vec![
                Broken::rule(
                    "work counted inside strings",
                    ScanCountStrings::machine(),
                    ScanCountStrings::laws(),
                    ScanCountStrings::step_laws(),
                ),
                Broken::rule(
                    "an escaped quote ends the string",
                    ScanIgnoreEscape::machine(),
                    ScanIgnoreEscape::laws(),
                    ScanIgnoreEscape::step_laws(),
                ),
                Broken::rule(
                    "a saturating close at depth 0",
                    ScanSaturate::machine(),
                    ScanSaturate::laws(),
                    ScanSaturate::step_laws(),
                ),
            ],
            vec![
                held("Codec.scanStep and Codec.scanText", scan_held),
                held(
                    "Codec.scanText at depth 64 and work 32768",
                    scan_at_64_held,
                ),
            ],
        ),
        Entry::rule(
            "the number grammar",
            "number",
            NumberGrammar::machine(),
            NumberGrammar::laws(),
            NumberGrammar::step_laws(),
            vec![
                Broken::rule(
                    "a number ended after its dot",
                    NumberDotEnds::machine(),
                    NumberDotEnds::laws(),
                    NumberDotEnds::step_laws(),
                ),
                Broken::rule(
                    "a leading zero followed by digits",
                    NumberZeroGoesOn::machine(),
                    NumberZeroGoesOn::laws(),
                    NumberZeroGoesOn::step_laws(),
                ),
            ],
            vec![held("json.parse on random lexemes", number_held)],
        ),
        Entry::rule(
            "the encoder",
            "encoder fuel",
            EncoderFuel::machine(),
            EncoderFuel::laws(),
            EncoderFuel::step_laws(),
            vec![Broken::rule(
                "an encoder that runs without fuel",
                EncoderFuelFree::machine(),
                EncoderFuelFree::laws(),
                EncoderFuelFree::step_laws(),
            )],
            vec![held(
                "json.writeWithFuel (its job count, exactly)",
                fuel_held,
            )],
        ),
        Entry::rule(
            "exact probability mass",
            "probability mass",
            ProbabilityMass::machine(),
            ProbabilityMass::laws(),
            ProbabilityMass::step_laws(),
            vec![Broken::rule(
                "a tolerance of 1.03",
                ProbabilityMassLoose::machine(),
                ProbabilityMassLoose::laws(),
                ProbabilityMassLoose::step_laws(),
            )],
            vec![held("Wire.response (exact decimals)", mass_held)],
        ),
    ]
}
