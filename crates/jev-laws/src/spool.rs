//! Reads by byte offset (`crates/jev-core/src/spool.rs`).

use gdp_wired::prelude::*;
use jev_core::spool as real;

use crate::kit::{held, held_exhaustive, Agreement, Broken, Entry, Rng};

const RING: u64 = 1_048_576;

fn big(r: &mut Rng) -> u64 {
    let pool = [
        0u64,
        1,
        2,
        3,
        15,
        16,
        2048,
        65_535,
        65_536,
        1_048_575,
        1_048_576,
        1_048_577,
        2_097_152,
        r.next(5_000_000) as u64,
    ];
    pool[r.next(pool.len())]
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ReadSpan {
        inputs { retained: Nat, count: Nat, offset: Nat, max: Nat }
        returns {
            start: Nat = if offset < retained { retained } else { offset },
            length: Nat = min(max, count - (if offset < retained { retained } else { offset })),
            omitted: Nat = (if offset < retained { retained } else { offset }) - offset,
        }
        law above_retained("a read never starts below the oldest retained byte") {
            out.start >= retained
        }
        law from_start_loss("read_from_start_discloses_loss") {
            (offset == 0) => (out.omitted == retained)
        }
        law nothing_lost("nothing_lost_nothing_omitted") {
            (retained == 0) => (out.omitted == 0)
        }
        law loss_exact("loss is disclosed exactly: the read starts at the offset plus what it omits") {
            out.start == offset + out.omitted
        }
        law bounded_max("a read returns at most max bytes") {
            out.length <= max
        }
        law within_written("a read never passes the bytes written") {
            (out.length > 0) => (out.start + out.length <= count)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ReadSpanSloppy {
        inputs { retained: Nat, count: Nat, offset: Nat, max: Nat }
        returns {
            start: Nat = offset,
            length: Nat = min(max, count - offset),
            omitted: Nat = 0,
        }
        law above_retained("a read never starts below the oldest retained byte") {
            out.start >= retained
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn RingSlices {
        params { ring: Nat }
        pre { ring == 1048576 }
        inputs { start: Nat, length: Nat }
        assume { length <= ring }
        returns {
            at: Nat = (start % 1048576) + 16,
            first: Nat = min(length, ring - (start % 1048576)),
            second: Nat = length - min(length, ring - (start % 1048576)),
        }
        law cover_once("the slices cover the span exactly once") {
            out.first + out.second == length
        }
        law first_inside("the first slice stays inside the ring") {
            out.at + out.first <= 1048592
        }
        law wrapped_no_overlap("the wrapped slice never reaches back to where the first began") {
            out.second <= out.at - 16
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn RingSlicesSloppy {
        params { ring: Nat }
        pre { ring == 1048576 }
        inputs { start: Nat, length: Nat }
        assume { length <= ring }
        returns {
            at: Nat = (start % 1048576) + 16,
            first: Nat = min(length, ring - (start % 1048576)),
            second: Nat = length,
        }
        law cover_once("the slices cover the span exactly once") {
            out.first + out.second == length
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn OverwrittenRead {
        inputs { start: Nat, length: Nat, after: Nat }
        returns {
            lost: Nat = min(length, (after - 1048576) - start),
        }
        law at_most_read("no more is lost than was read") {
            out.lost <= length
        }
        law kept_in_ring("what is kept is still in the ring") {
            (out.lost < length) => (start + out.lost >= after - 1048576)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn OverwrittenReadSloppy {
        inputs { start: Nat, length: Nat, after: Nat }
        returns {
            lost: Nat = min(length, (after - 1048576) - start) - 1,
        }
        law kept_in_ring("what is kept is still in the ring") {
            (out.lost < length) => (start + out.lost >= after - 1048576)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn KeptBytes {
        inputs { length: Nat, held: Nat, ended: bool }
        assume { held <= 3; held <= length }
        returns {
            kept: Nat = if ended { length } else { length - held },
        }
        law ended_all("ended_stream_holds_nothing_back") {
            ended => (out.kept == length)
        }
        law live_at_most_3("a live read holds back at most three bytes") {
            out.kept + 3 >= length && out.kept <= length
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn KeptBytesSloppy {
        inputs { length: Nat, held: Nat, ended: bool }
        assume { held <= 3; held <= length }
        returns {
            kept: Nat = length - held,
        }
        law ended_all("ended_stream_holds_nothing_back") {
            ended => (out.kept == length)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn LongPollAnswer {
        inputs { expired: bool, returned: bool, eof: bool }
        returns {
            answer: bool = expired || returned || eof,
        }
        law answers_at_ceiling("long_poll_answers_at_its_ceiling") {
            expired => out.answer
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn LongPollAnswerSloppy {
        inputs { expired: bool, returned: bool, eof: bool }
        returns {
            answer: bool = returned || eof,
        }
        law answers_at_ceiling("long_poll_answers_at_its_ceiling") {
            expired => out.answer
        }
    }
}

fn span_held() -> Agreement {
    let mut r = Rng::new(37);
    let mut checked = 0usize;
    for _ in 0..6000 {
        let retained = big(&mut r);
        let count = big(&mut r);
        let offset = big(&mut r);
        let max_pool = [0u64, 1, 2048, 65_536, r.next(70_000) as u64];
        let max = max_pool[r.next(max_pool.len())];
        let want = ReadSpan::run(&ReadSpanInput {
            retained,
            count,
            offset,
            max,
        });
        let got = real::span(retained, count, offset, max);
        if got.start != want.start || got.length != want.length || got.omitted != want.omitted {
            return Agreement::fail(
                checked,
                format!("span({retained}, {count}, {offset}, {max}) mismatch"),
            );
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn slices_held() -> Agreement {
    let mut r = Rng::new(41);
    let params = RingSlicesParams { ring: RING };
    let mut checked = 0usize;
    for _ in 0..5000 {
        let start = big(&mut r) + (r.next(3) as u64) * RING;
        let len_pool = [0u64, 1, 6, 16, 65_536, RING - 1, RING];
        let length = len_pool[r.next(len_pool.len())];
        let want = RingSlices::run(&params, &RingSlicesInput { start, length });
        let got = real::slices(start, length);
        let second = got.get(1).map(|s| s.length).unwrap_or(0);
        let second_at_ok = got.get(1).map(|s| s.at == 16).unwrap_or(true);
        if got[0].at != want.at
            || got[0].length != want.first
            || second != want.second
            || !second_at_ok
        {
            return Agreement::fail(checked, format!("slices({start}, {length}) mismatch"));
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn lost_held() -> Agreement {
    let mut r = Rng::new(43);
    let mut checked = 0usize;
    for _ in 0..5000 {
        let start = big(&mut r);
        let len_pool = [0u64, 1, 2048, 65_536];
        let length = len_pool[r.next(len_pool.len())];
        let after = big(&mut r) + (r.next(2) as u64) * RING;
        let want = OverwrittenRead::run(&OverwrittenReadInput {
            start,
            length,
            after,
        })
        .lost;
        let got = real::overwritten(start, length, after);
        if got != want {
            return Agreement::fail(
                checked,
                format!("overwritten({start}, {length}, {after}) = {got} vs {want}"),
            );
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

fn kept_held() -> Agreement {
    let mut r = Rng::new(43);
    let pieces: [&[u8]; 9] = [
        &[0x41],
        &[0xc3, 0xa9],
        &[0xe2, 0x82, 0xac],
        &[0xf0, 0x9f, 0x99, 0x82],
        &[0xff],
        &[0x80],
        &[0xc3],
        &[0xf0, 0x9f],
        &[0xe2],
    ];
    let mut checked = 0usize;
    for _ in 0..5000 {
        let n = r.next(6);
        let mut bytes = Vec::new();
        for _ in 0..n {
            bytes.extend_from_slice(pieces[r.next(pieces.len())]);
        }
        let h = real::held(&bytes);
        if h > 3 || h > bytes.len() {
            return Agreement::fail(checked, format!("held({bytes:?}) = {h}"));
        }
        for ended in [false, true] {
            let want = KeptBytes::run(&KeptBytesInput {
                length: bytes.len() as u64,
                held: h as u64,
                ended,
            })
            .kept;
            let got_len = real::kept(&bytes, ended).len() as u64;
            if got_len != want {
                return Agreement::fail(
                    checked,
                    format!("kept({bytes:?}, {ended}) = {got_len} vs {want}"),
                );
            }
            if !ended && got_len < bytes.len() as u64 && h == 0 {
                return Agreement::fail(checked, format!("kept({bytes:?}) held back bytes unexpectedly"));
            }
            checked += 1;
        }
    }
    Agreement::ok(checked)
}

fn answer_held() -> Agreement {
    let mut checked = 0usize;
    for expired in [false, true] {
        for returned in [false, true] {
            for eof in [false, true] {
                let want = LongPollAnswer::run(&LongPollAnswerInput {
                    expired,
                    returned,
                    eof,
                })
                .answer;
                let got = real::answer_now(expired, returned, eof);
                if got != want {
                    return Agreement::fail(
                        checked,
                        format!("answer_now({expired}, {returned}, {eof}) = {got} vs {want}"),
                    );
                }
                checked += 1;
            }
        }
    }
    Agreement::exhaustive(checked)
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::decisions(
            "spool",
            "read span",
            ReadSpan::machine(),
            ReadSpan::laws(),
            vec![Broken::decision(
                "a read from below the oldest retained byte",
                ReadSpanSloppy::machine(),
                ReadSpanSloppy::laws().remove(0),
            )],
            vec![held("SpoolCore.span", span_held)],
        ),
        Entry::decisions(
            "spool",
            "ring slices",
            RingSlices::machine(),
            RingSlices::laws(),
            vec![Broken::decision(
                "a wrapped read that does not split at the ring end",
                RingSlicesSloppy::machine(),
                RingSlicesSloppy::laws().remove(0),
            )],
            vec![held("SpoolCore.slices, every lap of the ring", slices_held)],
        ),
        Entry::decisions(
            "spool",
            "overwritten while read",
            OverwrittenRead::machine(),
            OverwrittenRead::laws(),
            vec![Broken::decision(
                "one overwritten byte passed off as read",
                OverwrittenReadSloppy::machine(),
                OverwrittenReadSloppy::laws().remove(0),
            )],
            vec![held("SpoolCore.overwritten", lost_held)],
        ),
        Entry::decisions(
            "spool",
            "kept bytes",
            KeptBytes::machine(),
            KeptBytes::laws(),
            vec![Broken::decision(
                "an ended stream that still holds back a partial character",
                KeptBytesSloppy::machine(),
                KeptBytesSloppy::laws().remove(0),
            )],
            vec![held(
                "SpoolCore.kept and held on UTF-8 and malformed bytes",
                kept_held,
            )],
        ),
        Entry::decisions(
            "spool",
            "long poll answer",
            LongPollAnswer::machine(),
            LongPollAnswer::laws(),
            vec![Broken::decision(
                "a long poll that outlives its ceiling",
                LongPollAnswerSloppy::machine(),
                LongPollAnswerSloppy::laws().remove(0),
            )],
            vec![held_exhaustive(
                "SpoolCore.answerNow on every combination",
                answer_held,
            )],
        ),
    ]
}
