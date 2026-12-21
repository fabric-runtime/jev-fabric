//! The Jev client (`crates/jev-core/src/{jev_client,jev_core,jev_http}.rs`):
//! its one budget, its cached credential, the order of its checks (validation
//! before credentials, a reservation before dispatch, a deadline before
//! dispatch), complete answer validation and no retries; and the budget's
//! small decisions (`reserve`, `account`, `settle`, `after`) and HTTPS rules.

use gdp_wired::ir::{Cond, RuleBuilder, when};
use gdp_wired::prelude::*;
use jev_core::jev_client::{self, Client as JevClient, EvalStep, Settings as JevSettings};
use jev_core::jev_core as jev_policy;
use jev_core::jev_http;

use crate::kit::{held, held_exhaustive, Agreement, Broken, Entry, Rng};

const KEY: &str = "SYNTHETIC_NOT_A_SECRET";

fn visible(s: &str) -> bool {
    s.bytes().all(|b| (33..=126).contains(&b))
}

// ---- Jev client rule -------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ClientOp {
    Invalid = 0,
    Send = 1,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ReplyKind {
    Ok = 0,
    Http = 1,
    Bad = 2,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule JevClientRule {
        params { calls: Nat, limit: Nat }
        inputs { op: ClientOp, cred: bool, late: bool, reply: ReplyKind, input: Nat, output: Nat }
        state {
            remaining: Nat = calls,
            evaluations: Nat = 0,
            tokens: Nat = 0,
            cached: bool = false,
            runs: Nat = 0,
            sent: Nat = 0,
            accepted: Nat = 0,
        }
        flags {
            reserved = op == ClientOp::Send && remaining > 0 && tokens < limit;
            resolving = op == ClientOp::Send && remaining > 0 && tokens < limit;
            keyed = cached || cred;
            go = op == ClientOp::Send && remaining > 0 && tokens < limit && (cached || cred) && !late;
            over = input > limit || output > limit;
            answered = op == ClientOp::Send && remaining > 0 && tokens < limit && (cached || cred) && !late && reply == ReplyKind::Ok;
        }
        step {
            remaining = if answered && over { 0 } else { remaining - (if go { 1 } else { 0 }) };
            evaluations = evaluations + (if go { 1 } else { 0 });
            tokens = if answered && over {
                limit + 1
            } else {
                tokens + (if answered && !over { input + output } else { 0 })
            };
            cached = if resolving { keyed } else { cached };
            runs = runs + (if resolving && !cached { 1 } else { 0 });
            sent = sent + (if go { 1 } else { 0 });
            accepted = accepted + (if answered && !over && tokens + input + output <= limit { 1 } else { 0 });
        }
        law one_budget("one budget: requests sent never pass the calls given") {
            sent <= calls
        }
        law no_retries("a request sent is an evaluation counted: no retries") {
            sent == evaluations
        }
        law calls_bounded("calls left and calls spent never pass the calls given") {
            remaining + evaluations <= calls
        }
        step_law reserve_before_dispatch("reservation before dispatch: a request goes out only with a call and tokens left") {
            then { after.sent > sent => (remaining > 0 && tokens < limit) }
        }
        step_law validation_before_creds("validation before credentials: an invalid request runs no command and sends nothing") {
            when { op == ClientOp::Invalid }
            then { after.runs == runs && after.sent == sent && after.remaining == remaining }
        }
        step_law spent_no_cred("a budget spent never resolves a credential") {
            when { remaining == 0 || tokens >= limit }
            then { after.runs == runs }
        }
        step_law cached_not_refetched("a cached credential is never fetched again") {
            when { cached }
            then { after.runs == runs }
        }
        step_law deadline_before_dispatch("a deadline passed before dispatch sends nothing and spends nothing") {
            when { late }
            then { after.sent == sent && after.remaining == remaining }
        }
        step_law failed_no_refund("a failed dispatch spends its call: nothing refunds one") {
            when { flag::go && reply == ReplyKind::Http }
            then { after.remaining + 1 == remaining }
        }
        step_law bad_never_accepted("a reply that fails validation is never accepted") {
            when { reply == ReplyKind::Bad }
            then { after.accepted == accepted }
        }
        step_law overshoot_disables("an overshoot disables every later call") {
            when { flag::answered && flag::over }
            then { after.remaining == 0 && after.tokens > limit }
        }
        step_law tokens_mono("reported tokens never go down") {
            then { after.tokens >= tokens }
        }
    }
}

#[derive(Default, Clone, Copy)]
struct ClientBugs {
    refund: bool,
    retry: bool,
    ignore_tokens: bool,
    cred_first: bool,
    spend_late: bool,
    refetch: bool,
    accept_bad: bool,
}

fn broken_client_spec(bug: ClientBugs) -> (Machine, Vec<Law>, Vec<StepLaw>) {
    let mut r = RuleBuilder::new("jev client");
    let calls = r.param("calls");
    let limit = r.param("limit");
    let op = r.input("op");
    let cred = r.input("cred");
    let late = r.input("late");
    let reply = r.input("reply");
    let input = r.input("input");
    let output = r.input("output");
    r.assume(op.at_most(1).and(cred.at_most(1)).and(late.at_most(1)).and(reply.at_most(2)));

    let remaining = r.state("remaining", calls.clone());
    let evaluations = r.state("evaluations", 0);
    let tokens = r.state("tokens", 0);
    let cached = r.state("cached", 0);
    let runs = r.state("runs", 0);
    let sent = r.state("sent", 0);
    let accepted = r.state("accepted", 0);

    let is_send = op.eq_to(1);
    let is_cred = cred.eq_to(1);
    let is_late = late.eq_to(1);
    let is_cached = cached.eq_to(1);

    let reserved = r.flag(
        "reserved",
        is_send.clone().and(remaining.gt(0)).and(if bug.ignore_tokens {
            remaining.gt(0)
        } else {
            tokens.lt(&limit)
        }),
    );
    let resolving = r.flag(
        "resolving",
        if bug.cred_first {
            is_send.clone()
        } else {
            reserved.clone()
        },
    );
    let keyed = r.flag("keyed", is_cached.clone().or(is_cred));
    let go = r.flag(
        "go",
        reserved
            .clone()
            .and(keyed.clone())
            .and(if bug.spend_late {
                Cond::yes()
            } else {
                is_late.clone().not()
            }),
    );
    let over = r.flag("over", input.gt(&limit).or(output.gt(&limit)));
    let answered = r.flag(
        "answered",
        go.clone().and(if bug.accept_bad {
            reply.eq_to(0).or(reply.eq_to(2))
        } else {
            reply.eq_to(0)
        }),
    );

    let counted = answered.clone().and(over.clone().not());
    let next_tokens = tokens.clone() + when(counted.clone(), input.clone() + output.clone(), 0);
    let spend_call = go.clone().and(if bug.refund {
        reply.eq_to(0)
    } else {
        Cond::yes()
    });

    r.set_state(
        &remaining,
        when(
            answered.clone().and(over.clone()),
            0,
            remaining.clone() - when(spend_call, 1, 0),
        ),
    );
    r.set_state(&evaluations, evaluations.clone() + when(go.clone(), 1, 0));
    r.set_state(
        &tokens,
        when(answered.clone().and(over.clone()), limit.clone() + 1, next_tokens.clone()),
    );
    r.set_state(
        &cached,
        when(resolving.clone(), when(keyed.clone(), 1, 0), cached.clone()),
    );
    r.set_state(
        &runs,
        runs.clone()
            + when(
                resolving.clone().and(if bug.refetch {
                    Cond::yes()
                } else {
                    is_cached.clone().not()
                }),
                1,
                0,
            ),
    );
    r.set_state(
        &sent,
        sent.clone()
            + when(
                go.clone(),
                if bug.retry {
                    when(reply.eq_to(1), 2, 1)
                } else {
                    1.into()
                },
                0,
            ),
    );
    r.set_state(
        &accepted,
        accepted.clone() + when(counted.and(next_tokens.at_most(&limit)), 1, 0),
    );

    let laws = vec![
        r.law("one budget: requests sent never pass the calls given", sent.at_most(&calls)),
        r.law("a request sent is an evaluation counted: no retries", sent.eq_to(&evaluations)),
        r.law("calls left and calls spent never pass the calls given", (remaining.clone() + evaluations.clone()).at_most(&calls)),
    ];

    let after_sent = gdp_wired::ir::Term::var("sent'");
    let after_runs = gdp_wired::ir::Term::var("runs'");
    let after_rem = gdp_wired::ir::Term::var("remaining'");
    let after_acc = gdp_wired::ir::Term::var("accepted'");

    let steps = vec![
        r.step_law(
            "reservation before dispatch: a request goes out only with a call and tokens left",
            None,
            after_sent.gt(&sent).implies(remaining.gt(0).and(tokens.lt(&limit))),
        ),
        r.step_law(
            "a budget spent never resolves a credential",
            Some(remaining.eq_to(0).or(tokens.at_least(&limit))),
            after_runs.eq_to(&runs),
        ),
        r.step_law(
            "a cached credential is never fetched again",
            Some(is_cached),
            after_runs.eq_to(&runs),
        ),
        r.step_law(
            "a deadline passed before dispatch sends nothing and spends nothing",
            Some(is_late),
            after_sent.eq_to(&sent).and(after_rem.eq_to(&remaining)),
        ),
        r.step_law(
            "a failed dispatch spends its call: nothing refunds one",
            Some(go.and(reply.eq_to(1))),
            (after_rem + 1).eq_to(&remaining),
        ),
        r.step_law(
            "a reply that fails validation is never accepted",
            Some(reply.eq_to(2)),
            after_acc.eq_to(&accepted),
        ),
    ];
    (r.build(), laws, steps)
}

fn client_held() -> Agreement {
    let replies = [ReplyKind::Ok, ReplyKind::Ok, ReplyKind::Http, ReplyKind::Bad];
    let mut checked = 0usize;
    for t in 0..500u32 {
        let mut r = Rng::new(1000 + t);
        let calls = r.next(4) as u64;
        let limit = if r.next(3) == 0 {
            0
        } else {
            r.next(30) as u64
        };
        let mut rule = JevClientRule::new(JevClientRuleParams { calls, limit }).unwrap();
        let mut client = JevClient {
            settings: JevSettings {
                endpoint: "https://example.invalid/".to_string(),
                model: "jev-latest".to_string(),
                command: r#"["cred"]"#.to_string(),
                timeout: 1000,
            },
            budget: jev_policy::Budget {
                remaining: calls,
                evaluations: 0,
                tokens: 0,
                limit,
            },
            key: String::new(),
        };
        let mut runs = 0u64;
        let mut sent = 0u64;
        let mut accepted = 0u64;

        for _ in 0..10 {
            let op = if r.next(5) == 0 {
                ClientOp::Invalid
            } else {
                ClientOp::Send
            };
            let cred = r.next(4) > 0;
            let late = r.next(6) == 0;
            let reply = replies[r.next(replies.len())];
            let input = if r.next(8) == 0 { 40 } else { r.next(8) as u64 };
            let output = r.next(8) as u64;

            let request_json = if op == ClientOp::Invalid {
                r#"{"state":{}}"#
            } else {
                r#"{"state":{},"questions":{"q":{"type":"noul","instructions":"x"}}}"#
            };
            let mut clock = 0u64;
            let mut step = jev_client::start_evaluation(client, request_json);
            let (next_client, res) = loop {
                step = match step {
                    EvalStep::NeedStartNow(w) => {
                        clock += if late { 1000 } else { 1 };
                        w.resume(clock)
                    }
                    EvalStep::NeedCredential { walk, key, .. } => {
                        let resolved = if !key.is_empty() {
                            jev_http::check_credential(&key)
                        } else {
                            runs += 1;
                            if cred {
                                jev_http::check_credential("SYNTHETIC_NOT_A_SECRET\n")
                            } else {
                                jev_http::cred_captured(Ok((1, 0, &[])))
                            }
                        };
                        walk.resume(resolved)
                    }
                    EvalStep::NeedPostNow(w) => {
                        clock += if late { 1000 } else { 1 };
                        w.resume(clock)
                    }
                    EvalStep::NeedPost { walk, .. } => {
                        sent += 1;
                        let text = if reply == ReplyKind::Ok {
                            format!(
                                r#"{{"model":"jev","answers":{{"q":{{"type":"noul","noul":0.5}}}},"usage":{{"input_tokens":{input},"output_tokens":{output}}}}}"#
                            )
                        } else {
                            r#"{"model":"jev"}"#.to_string()
                        };
                        let raw = if reply == ReplyKind::Http {
                            jev_http::pooled_status(500, Vec::new())
                        } else {
                            jev_http::pooled_status(200, text.into_bytes())
                        };
                        walk.resume(raw)
                    }
                    EvalStep::Done(c, r) => break (c, r),
                };
            };
            client = next_client;
            if res.is_ok() {
                accepted += 1;
            }

            rule.step(JevClientRuleInput {
                op,
                cred,
                late,
                reply,
                input,
                output,
            })
            .unwrap();
            checked += 1;
            let st = rule.state();
            if st.remaining != client.budget.remaining
                || st.evaluations != client.budget.evaluations
                || st.tokens != client.budget.tokens
                || st.cached != !client.key.is_empty()
                || st.runs != runs
                || st.sent != sent
                || st.accepted != accepted
            {
                return Agreement::fail(checked, "jev client mismatch");
            }
        }
    }
    Agreement::ok(checked)
}

fn validation_first_held() -> Agreement {
    let bad = [
        "",
        "{",
        r#"{"state":{}}"#,
        r#"{"state":{},"questions":{}}"#,
        "[]",
        "xxxxxxxxxx",
    ];
    let mut checked = 0usize;
    for text in bad {
        let client = JevClient {
            settings: JevSettings {
                endpoint: "https://example.invalid/".to_string(),
                model: "jev-latest".to_string(),
                command: r#"["cred"]"#.to_string(),
                timeout: 1000,
            },
            budget: jev_policy::budget(1, 10),
            key: String::new(),
        };
        match jev_client::start_evaluation(client, text) {
            EvalStep::Done(_, res) => {
                if res.is_ok() {
                    return Agreement::fail(checked, "accepted invalid request");
                }
            }
            _ => {
                return Agreement::fail(checked, format!("an invalid request ({text}) reached an effect"));
            }
        }
        checked += 1;
    }
    Agreement::ok(checked)
}

// ---- Reserve ---------------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn Reserve {
        inputs { remaining: Nat, evaluations: Nat, tokens: Nat, limit: Nat }
        returns {
            ok: bool = remaining > 0 && tokens < limit,
            remaining: Nat = if remaining > 0 && tokens < limit { remaining - 1 } else { remaining },
            evaluations: Nat = if remaining > 0 && tokens < limit { evaluations + 1 } else { evaluations },
            tokens: Nat = tokens,
        }
        law exhausted("exhausted_never_reserves: no call left, no reservation") {
            remaining == 0 => !out.ok
        }
        law zero_tokens("zero_token_budget_blocks: tokens at the limit, no reservation") {
            tokens >= limit => !out.ok
        }
        law consumes_one("reservation_consumes_one: a reservation takes exactly one call and counts one evaluation") {
            out.ok => (out.remaining + 1 == remaining && out.evaluations == evaluations + 1)
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ReserveIgnoreZero {
        inputs { remaining: Nat, evaluations: Nat, tokens: Nat, limit: Nat }
        returns {
            ok: bool = tokens < limit,
        }
        law exhausted("exhausted_never_reserves: no call left, no reservation") {
            remaining == 0 => !out.ok
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ReserveIgnoreTokens {
        inputs { remaining: Nat, evaluations: Nat, tokens: Nat, limit: Nat }
        returns {
            ok: bool = remaining > 0,
        }
        law zero_tokens("zero_token_budget_blocks: tokens at the limit, no reservation") {
            tokens >= limit => !out.ok
        }
    }
}

fn reserve_held() -> Agreement {
    let mut checked = 0usize;
    for remaining in 0..5u64 {
        for evaluations in 0..4u64 {
            for tokens in 0..6u64 {
                for limit in 0..6u64 {
                    let want = Reserve::run(&ReserveInput {
                        remaining,
                        evaluations,
                        tokens,
                        limit,
                    });
                    let got = jev_policy::reserve(jev_policy::Budget {
                        remaining,
                        evaluations,
                        tokens,
                        limit,
                    });
                    let same = if want.ok {
                        got.is_some_and(|b| {
                            b.remaining == want.remaining
                                && b.evaluations == want.evaluations
                                && b.tokens == tokens
                                && b.limit == limit
                        })
                    } else {
                        got.is_none()
                    };
                    if !same {
                        return Agreement::fail(
                            checked,
                            format!("reserve({remaining}, {evaluations}, {tokens}, {limit})"),
                        );
                    }
                    checked += 1;
                }
            }
        }
    }
    Agreement::exhaustive(checked)
}

// ---- Account ---------------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn Account {
        inputs { remaining: Nat, tokens: Nat, reported: Nat }
        returns {
            remaining: Nat = remaining,
            tokens: Nat = tokens + reported,
        }
        law never_refunds("accounting_never_refunds_a_call: accounting adds the tokens and leaves the calls") {
            out.remaining == remaining && out.tokens == tokens + reported
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn AccountRefund {
        inputs { remaining: Nat, tokens: Nat, reported: Nat }
        returns {
            remaining: Nat = remaining + 1,
            tokens: Nat = tokens + reported,
        }
        law never_refunds("accounting_never_refunds_a_call: accounting adds the tokens and leaves the calls") {
            out.remaining == remaining && out.tokens == tokens + reported
        }
    }
}

fn account_held() -> Agreement {
    let mut r = Rng::new(7);
    for t in 0..2000 {
        let b = jev_policy::Budget {
            remaining: r.next(10) as u64,
            evaluations: r.next(10) as u64,
            tokens: r.next(1000) as u64,
            limit: r.next(1000) as u64,
        };
        let reported = r.next(1000) as u64;
        let got = jev_policy::account(b, reported);
        let want = Account::run(&AccountInput {
            remaining: b.remaining,
            tokens: b.tokens,
            reported,
        });
        if got.remaining != want.remaining
            || got.tokens != want.tokens
            || got.evaluations != b.evaluations
            || got.limit != b.limit
        {
            return Agreement::fail(t, format!("account({b:?}, {reported})"));
        }
    }
    Agreement::ok(2000)
}

// ---- Settle ----------------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum JobState {
    Running = 0,
    Completed = 1,
    Attention = 2,
    Failed = 3,
    Cancelled = 4,
    TimedOut = 5,
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn Settle {
        inputs { state: JobState, result: JobState }
        returns {
            next: JobState = if state == JobState::Running { result } else { state },
        }
        law cancelled_terminal("cancelled_is_terminal: a cancelled state never changes") {
            state == JobState::Cancelled => out.next == JobState::Cancelled
        }
        law completed_terminal("completed_is_terminal: a completed state never changes") {
            state == JobState::Completed => out.next == JobState::Completed
        }
        law failed_terminal("failure_is_terminal: a failed state never changes") {
            state == JobState::Failed => out.next == JobState::Failed
        }
        law timeout_terminal("timeout_is_terminal: a timedOut state never changes") {
            state == JobState::TimedOut => out.next == JobState::TimedOut
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn SettleSloppy {
        inputs { state: JobState, result: JobState }
        returns {
            next: JobState = if state == JobState::Running || state == JobState::Failed { result } else { state },
        }
        law failed_terminal("failure_is_terminal: a failed state never changes") {
            state == JobState::Failed => out.next == JobState::Failed
        }
    }
}

fn to_policy_state(s: JobState) -> jev_policy::State {
    match s {
        JobState::Running => jev_policy::State::Running,
        JobState::Completed => jev_policy::State::Completed,
        JobState::Attention => jev_policy::State::Attention,
        JobState::Failed => jev_policy::State::Failed,
        JobState::Cancelled => jev_policy::State::Cancelled,
        JobState::TimedOut => jev_policy::State::TimedOut,
    }
}

fn settle_held() -> Agreement {
    let states = [
        JobState::Running,
        JobState::Completed,
        JobState::Attention,
        JobState::Failed,
        JobState::Cancelled,
        JobState::TimedOut,
    ];
    let mut checked = 0usize;
    for &state in &states {
        for &result in &states {
            let want = Settle::run(&SettleInput { state, result }).next;
            let got = jev_policy::settle(to_policy_state(state), to_policy_state(result));
            if got != to_policy_state(want) {
                return Agreement::fail(checked, format!("settle({state:?}, {result:?})"));
            }
            checked += 1;
        }
    }
    Agreement::exhaustive(checked)
}

// ---- After receipt ---------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum ReceiptKind {
    Executed = 0,
    Stale = 1,
    Blocked = 2,
    Unknown = 3,
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn AfterReceipt {
        inputs { receipt: ReceiptKind }
        returns {
            verify: bool = receipt == ReceiptKind::Executed,
            inspect: bool = receipt == ReceiptKind::Unknown,
            reobserve: bool = receipt == ReceiptKind::Stale,
            escalate: bool = receipt == ReceiptKind::Blocked,
        }
        law unknown_inspect("unknown_requires_inspection: an unknown receipt asks for inspection, never verification") {
            receipt == ReceiptKind::Unknown => (out.inspect && !out.verify)
        }
        law executed_verify("dispatch_requires_verification: an executed receipt asks for verification") {
            receipt == ReceiptKind::Executed => out.verify
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn AfterReceiptSloppy {
        inputs { receipt: ReceiptKind }
        returns {
            verify: bool = receipt == ReceiptKind::Executed || receipt == ReceiptKind::Unknown,
            inspect: bool = false,
            reobserve: bool = receipt == ReceiptKind::Stale,
            escalate: bool = receipt == ReceiptKind::Blocked,
        }
        law unknown_inspect("unknown_requires_inspection: an unknown receipt asks for inspection, never verification") {
            receipt == ReceiptKind::Unknown => (out.inspect && !out.verify)
        }
    }
}

fn after_held() -> Agreement {
    let receipts = [
        (ReceiptKind::Executed, jev_policy::Receipt::Executed),
        (ReceiptKind::Stale, jev_policy::Receipt::Stale),
        (ReceiptKind::Blocked, jev_policy::Receipt::Blocked),
        (ReceiptKind::Unknown, jev_policy::Receipt::Unknown),
    ];
    let mut checked = 0usize;
    for &(rk, pr) in &receipts {
        let want = AfterReceipt::run(&AfterReceiptInput { receipt: rk });
        let got = jev_policy::after(pr);
        let flags = [want.verify, want.inspect, want.reobserve, want.escalate];
        let count_true = flags.iter().filter(|&&b| b).count();
        let expected_next = match got {
            jev_policy::Next::Verify => want.verify,
            jev_policy::Next::Inspect => want.inspect,
            jev_policy::Next::Reobserve => want.reobserve,
            jev_policy::Next::Escalate => want.escalate,
        };
        if !expected_next || count_true != 1 {
            return Agreement::fail(checked, format!("after({rk:?})"));
        }
        checked += 1;
    }
    Agreement::exhaustive(checked)
}

// ---- HTTPS request ---------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn HttpsRequest {
        inputs {
            https: bool,
            url_visible: bool,
            url_len: Nat,
            key_len: Nat,
            key_visible: bool,
            object: bool,
            nul: bool,
            body_len: Nat,
            timeout: Nat,
        }
        returns {
            sent: bool = https
                && url_visible
                && url_len <= 4096
                && key_len > 0
                && key_len <= 16384
                && key_visible
                && object
                && !nul
                && body_len <= 1048576
                && timeout >= 1
                && timeout <= 3600000,
        }
        law https_only("https_only: nothing but an https:// URL is ever sent") {
            !https => !out.sent
        }
        law key_required("rejected_http_has_no_request: an empty or invisible key is never sent") {
            (key_len == 0 || !key_visible) => !out.sent
        }
        law body_bounded("a body past 1 MiB, or not a JSON object, is never sent") {
            (body_len > 1048576 || !object) => !out.sent
        }
        law timeout_range("the timeout is 1 ms to an hour") {
            (timeout == 0 || timeout > 3600000) => !out.sent
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn HttpsRequestSloppy {
        inputs {
            https: bool,
            url_visible: bool,
            url_len: Nat,
            key_len: Nat,
            key_visible: bool,
            object: bool,
            nul: bool,
            body_len: Nat,
            timeout: Nat,
        }
        returns {
            sent: bool = url_visible
                && url_len <= 4096
                && key_len > 0
                && key_len <= 16384
                && key_visible
                && object
                && !nul
                && body_len <= 1048576
                && timeout >= 1
                && timeout <= 3600000,
        }
        law https_only("https_only: nothing but an https:// URL is ever sent") {
            !https => !out.sent
        }
    }
}

fn send_held() -> Agreement {
    let mut r = Rng::new(17);
    let urls = [
        "https://h/".to_string(),
        "http://h/".to_string(),
        "https://h /".to_string(),
        format!("https://{}", "h".repeat(4088)),
        format!("https://{}", "h".repeat(4089)),
        "https://é/".to_string(),
        "HTTPS://h/".to_string(),
    ];
    let keys = [
        "".to_string(),
        "k".to_string(),
        "a b".to_string(),
        "x\ny".to_string(),
        "k".repeat(16384),
        "k".repeat(16385),
        KEY.to_string(),
    ];
    let bodies = [
        "{}".to_string(),
        "[]".to_string(),
        "{\0}".to_string(),
        format!("{{{}", " ".repeat(1_048_575)),
        format!("{{{}", " ".repeat(1_048_576)),
        "".to_string(),
    ];
    let timeouts = [0u64, 1, 1000, 3_600_000, 3_600_001];

    for t in 0..3000 {
        let url = &urls[r.next(urls.len())];
        let key = &keys[r.next(keys.len())];
        let body = &bodies[r.next(bodies.len())];
        let timeout = timeouts[r.next(timeouts.len())];
        let want = HttpsRequest::run(&HttpsRequestInput {
            https: url.starts_with("https://"),
            url_visible: visible(url),
            url_len: url.len() as u64,
            key_len: key.len() as u64,
            key_visible: visible(key),
            object: body.starts_with('{'),
            nul: body.contains('\0'),
            body_len: body.len() as u64,
            timeout,
        })
        .sent;
        let got = jev_http::request(url, key, body, timeout);
        if got.is_ok() != want {
            return Agreement::fail(t, "jev_http::request mismatch");
        }
        if let Err(e) = got {
            if e.message != "Invalid HTTPS request configuration"
                || (!key.is_empty() && e.message.contains(key.as_str()))
            {
                return Agreement::fail(t, "a rejected request names more than the fixed error");
            }
        }
    }
    Agreement::ok(3000)
}

fn credential_held() -> Agreement {
    let mut r = Rng::new(19);
    let samples = [
        " ".to_string(),
        "a b".to_string(),
        "x\ny".to_string(),
        "".to_string(),
        "\0".to_string(),
        "é".to_string(),
        "k".repeat(16385),
    ];
    for t in 0..500 {
        let prefix = &samples[r.next(samples.len())];
        let take = r.next(KEY.len());
        let raw = format!("{prefix}{}", &KEY[..take]);
        let trimmed = raw.trim();
        let ok = !trimmed.is_empty() && trimmed.len() <= 16384 && visible(trimmed);
        let got = jev_http::check_credential(&raw);
        if got.is_ok() != ok {
            return Agreement::fail(t, "check_credential mismatch");
        }
        if let Err(e) = got {
            if e.code != 1 || e.message != "Invalid private credential" {
                return Agreement::fail(t, "rejected credential message");
            }
        }
    }
    Agreement::ok(500)
}

fn transport_held() -> Agreement {
    let mut r = Rng::new(23);
    for t in 0..500 {
        let code = r.next(3) as i32;
        let flags = if r.next(2) == 0 { 0u32 } else { 1u32 << r.next(4) };
        let got_ok = jev_http::captured(Ok((code, flags, b"{}\n200".to_vec()))).is_ok();
        if got_ok != (code == 0 && flags == 0) {
            return Agreement::fail(t, format!("captured({code}, {flags})"));
        }
    }
    Agreement::ok(500)
}

pub fn entries() -> Vec<Entry> {
    let bad_client = |what: &'static str, bug: ClientBugs, pick_law: Option<usize>, pick_step: Option<usize>| {
        let (m, laws, steps) = broken_client_spec(bug);
        let l = match pick_law {
            Some(i) => vec![laws[i].clone()],
            None => laws,
        };
        let s = match pick_step {
            Some(i) => vec![steps[i].clone()],
            None => Vec::new(),
        };
        Broken::rule(what, m, l, s)
    };

    vec![
        Entry::rule(
            "the Jev client",
            "jev client",
            JevClientRule::machine(),
            JevClientRule::laws(),
            JevClientRule::step_laws(),
            vec![
                bad_client("a failed dispatch refunded", ClientBugs { refund: true, ..Default::default() }, None, Some(4)),
                bad_client("a failed dispatch retried", ClientBugs { retry: true, ..Default::default() }, Some(1), None),
                bad_client("a reservation that ignores the reported tokens", ClientBugs { ignore_tokens: true, ..Default::default() }, None, Some(0)),
                bad_client("the credential resolved before the reservation", ClientBugs { cred_first: true, ..Default::default() }, None, Some(1)),
                bad_client("a dispatch after the deadline", ClientBugs { spend_late: true, ..Default::default() }, None, Some(3)),
                bad_client("a cached key fetched again", ClientBugs { refetch: true, ..Default::default() }, None, Some(2)),
                bad_client("a reply that fails validation accepted", ClientBugs { accept_bad: true, ..Default::default() }, None, Some(5)),
            ],
            vec![
                held("JevCore.evaluation, the walk Jev.evaluate drives (answered from a script)", client_held),
                held("JevCore.evaluation validates before any effect", validation_first_held),
            ],
        ),
        Entry::decisions(
            "the Jev budget",
            "reserve",
            Reserve::machine(),
            Reserve::laws(),
            vec![
                Broken::decision(
                    "a reservation from an exhausted budget",
                    ReserveIgnoreZero::machine(),
                    ReserveIgnoreZero::laws().remove(0),
                ),
                Broken::decision(
                    "a reservation past the token limit",
                    ReserveIgnoreTokens::machine(),
                    ReserveIgnoreTokens::laws().remove(0),
                ),
            ],
            vec![held_exhaustive(
                "Core.reserve (every value below 5, 4, 6, 6)",
                reserve_held,
            )],
        ),
        Entry::decisions(
            "the Jev budget",
            "account",
            Account::machine(),
            Account::laws(),
            vec![Broken::decision(
                "accounting that refunds a call",
                AccountRefund::machine(),
                AccountRefund::laws().remove(0),
            )],
            vec![held("Core.account", account_held)],
        ),
        Entry::decisions(
            "terminal states and receipts",
            "settle",
            Settle::machine(),
            Settle::laws(),
            vec![Broken::decision(
                "a failed state settled again",
                SettleSloppy::machine(),
                SettleSloppy::laws().remove(0),
            )],
            vec![held_exhaustive("Core.settle (every pair)", settle_held)],
        ),
        Entry::decisions(
            "terminal states and receipts",
            "after",
            AfterReceipt::machine(),
            AfterReceipt::laws(),
            vec![Broken::decision(
                "an unknown receipt taken as verified",
                AfterReceiptSloppy::machine(),
                AfterReceiptSloppy::laws().remove(0),
            )],
            vec![held_exhaustive("Core.after (every receipt)", after_held)],
        ),
        Entry::decisions(
            "what HTTPS may send",
            "https request",
            HttpsRequest::machine(),
            HttpsRequest::laws(),
            vec![Broken::decision(
                "a plain http:// URL sent",
                HttpsRequestSloppy::machine(),
                HttpsRequestSloppy::laws().remove(0),
            )],
            vec![
                held("HttpCore.request", send_held),
                held("CredentialCore.check (rejections name no key)", credential_held),
                held("HttpCore.captured (a failed transport gives no bytes)", transport_held),
            ],
        ),
    ]
}
