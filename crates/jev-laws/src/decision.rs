//! Decisions (`crates/jev-core/src/decision/`): which profile a request selects,
//! how a profile merges into the request, why an explicit provider ignores
//! ambient targets, alias canonicalization, and how a decision spends the
//! shared budget.

use gdp_wired::prelude::*;
use jev_core::codec::{self, Json};
use jev_core::decision::{config as decision_config, decision_core, profiles as decision_profiles};
use jev_core::jev_core as jev_policy;

use crate::kit::{held, held_exhaustive, Agreement, Broken, Entry, Rng};

// ---- Choose profile --------------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ChooseProfile {
        inputs { explicit: Nat, provider: bool, ambient: Nat, dflt: Nat }
        returns {
            profile: Nat = if explicit > 0 {
                explicit
            } else if provider {
                0
            } else if ambient > 0 {
                ambient
            } else {
                dflt
            },
        }
        law explicit_wins("explicit_profile_wins: a nonempty explicit selector wins over provider, ambient and default") {
            explicit > 0 => out.profile == explicit
        }
        law provider_suppresses("explicit_provider_suppresses_profiles: with no explicit selector, a named provider selects no profile") {
            (explicit == 0 && provider) => out.profile == 0
        }
        law ambient_over_default("ambient_profile_wins_over_default") {
            (explicit == 0 && !provider && ambient > 0) => out.profile == ambient
        }
        law fallback_default("absent_selectors_use_document_default") {
            (explicit == 0 && !provider && ambient == 0) => out.profile == dflt
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ChooseProfileAmbientFirst {
        inputs { explicit: Nat, provider: bool, ambient: Nat, dflt: Nat }
        returns {
            profile: Nat = if ambient > 0 {
                ambient
            } else if explicit > 0 {
                explicit
            } else if provider {
                0
            } else {
                dflt
            },
        }
        law explicit_wins("explicit_profile_wins: a nonempty explicit selector wins over provider, ambient and default") {
            explicit > 0 => out.profile == explicit
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn ChooseProfileProviderIgnored {
        inputs { explicit: Nat, provider: bool, ambient: Nat, dflt: Nat }
        returns {
            profile: Nat = if explicit > 0 {
                explicit
            } else if ambient > 0 {
                ambient
            } else {
                dflt
            },
        }
        law provider_suppresses("explicit_provider_suppresses_profiles: with no explicit selector, a named provider selects no profile") {
            (explicit == 0 && provider) => out.profile == 0
        }
    }
}

const NAMES: [&str; 4] = ["", "router", "direct", "local"];

fn choose_held() -> Agreement {
    let mut checked = 0usize;
    for (e, &es) in NAMES.iter().enumerate() {
        for provider in [false, true] {
            let prov = if provider {
                Some(Json::Str("openai".to_string()))
            } else {
                None
            };
            for (a, &as_) in NAMES.iter().enumerate() {
                for (d, &ds) in NAMES.iter().enumerate() {
                    checked += 1;
                    let got = decision_profiles::choose_profile(es, prov.as_ref(), as_, ds);
                    let idx = ChooseProfile::run(&ChooseProfileInput {
                        explicit: e as u64,
                        provider,
                        ambient: a as u64,
                        dflt: d as u64,
                    })
                    .profile as usize;
                    if got != NAMES[idx] {
                        return Agreement::fail(
                            checked,
                            format!("choose_profile({es}, {provider}, {as_}, {ds}) = {got}"),
                        );
                    }
                }
            }
        }
    }
    Agreement::exhaustive(checked)
}

fn bypass_held() -> Agreement {
    let mut r = Rng::new(31);
    let providers = ["openai", "gemini", "openrouter", "vercel-ai-gateway", "typesafe"];
    for t in 0..600 {
        let count = r.next(4);
        let mut profiles = Vec::with_capacity(count);
        for i in 0..count {
            profiles.push((
                NAMES[i + 1].to_string(),
                Json::Obj(vec![
                    ("provider".to_string(), Json::Str(providers[r.next(5)].to_string())),
                    ("model".to_string(), Json::Str(format!("m{}", r.next(5)))),
                ]),
            ));
        }
        let default = if r.next(2) == 1 && !profiles.is_empty() {
            profiles[0].0.clone()
        } else {
            String::new()
        };
        let doc = decision_profiles::Document { profiles, default };
        let req = Json::Obj(vec![(
            "provider".to_string(),
            Json::Str(providers[r.next(5)].to_string()),
        )]);
        let ambient = NAMES[r.next(NAMES.len())];
        match decision_profiles::apply_document(&req, &doc, ambient) {
            Ok(sel) => {
                if !sel.profile.is_empty()
                    || codec::encode(&sel.request).ok() != codec::encode(&req).ok()
                {
                    return Agreement::fail(t, "apply_document altered provider-only request");
                }
            }
            Err(e) => return Agreement::fail(t, format!("apply_document failed: {}", e.message)),
        }
    }
    Agreement::ok(600)
}

// ---- Merge one key (with 2-run relational non-interference) ----------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn MergeOneKey {
        inputs { base_a: Nat, over_a: Nat, base_b: Nat, over_b: Nat }
        returns {
            out_a: Nat = if over_a > 0 { over_a } else { base_a },
            out_b: Nat = if over_b > 0 { over_b } else { base_b },
        }
        law replaced_whole("provider_options_replaced_whole: an overridden field is exactly the replacement") {
            over_a > 0 => out.out_a == over_a
        }
        law absent_kept("a field the overrides lack is kept") {
            over_a == 0 => out.out_a == base_a
        }
        law shadowed_irrelevant("shadowed_provider_options_are_irrelevant: an overridden old value never reaches the result") {
            (over_a == over_b && over_a > 0) => out.out_a == out.out_b
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn MergeOneKeyDeep {
        inputs { base_a: Nat, over_a: Nat, base_b: Nat, over_b: Nat }
        returns {
            out_a: Nat = if base_a > 0 { base_a } else { over_a },
            out_b: Nat = if base_b > 0 { base_b } else { over_b },
        }
        law replaced_whole("provider_options_replaced_whole: an overridden field is exactly the replacement") {
            over_a > 0 => out.out_a == over_a
        }
    }
}

fn raw_values() -> Vec<Json> {
    vec![
        Json::Obj(vec![(
            "order".to_string(),
            Json::Arr(vec![Json::Str("x".to_string())]),
        )]),
        Json::Obj(Vec::new()),
        Json::Obj(vec![(
            "nested".to_string(),
            Json::Obj(vec![(
                "deep".to_string(),
                Json::Arr(vec![Json::Num("1".to_string())]),
            )]),
        )]),
        Json::Str("a".to_string()),
        Json::Num("0.5".to_string()),
        Json::Null,
    ]
}

fn raw_id(v: Option<&Json>, table: &[String]) -> u64 {
    let Some(val) = v else {
        return 0;
    };
    let enc = codec::encode(val).unwrap();
    table.iter().position(|x| x == &enc).map(|i| (i + 1) as u64).unwrap_or(0)
}

fn merge_held() -> Agreement {
    let mut r = Rng::new(37);
    let keys = ["providerOptions", "provider", "model", "temperature"];
    let vals = raw_values();
    let table: Vec<String> = vals.iter().map(|v| codec::encode(v).unwrap()).collect();
    let mut checked = 0usize;

    for _ in 0..800 {
        let mut pick_obj = || -> Vec<(String, Json)> {
            let mut fs = Vec::new();
            for &k in &keys {
                if r.next(2) == 1 {
                    fs.push((k.to_string(), vals[r.next(vals.len())].clone()));
                }
            }
            fs
        };
        let base_fs = pick_obj();
        let over_fs = pick_obj();
        let base = Json::Obj(base_fs.clone());
        let over = Json::Obj(over_fs.clone());
        let got = match decision_profiles::merge(&base, &over) {
            Ok(v) => v,
            Err(e) => return Agreement::fail(checked, format!("merge failed: {}", e.message)),
        };
        for &k in &keys {
            checked += 1;
            let b_id = raw_id(codec::field(&base, k), &table);
            let o_id = raw_id(codec::field(&over, k), &table);
            let want = MergeOneKey::run(&MergeOneKeyInput {
                base_a: b_id,
                over_a: o_id,
                base_b: 0,
                over_b: 0,
            })
            .out_a;
            if raw_id(codec::field(&got, k), &table) != want {
                return Agreement::fail(checked, format!("merge mismatch at {k}"));
            }
        }
        let got_keys: Vec<&str> = match &got {
            Json::Obj(fs) => fs.iter().map(|(k, _)| k.as_str()).collect(),
            _ => Vec::new(),
        };
        let over_names: Vec<&str> = over_fs.iter().map(|(k, _)| k.as_str()).collect();
        let mut expected: Vec<&str> = base_fs
            .iter()
            .map(|(k, _)| k.as_str())
            .filter(|k| !over_names.contains(k))
            .collect();
        expected.extend(over_names);
        if got_keys != expected {
            return Agreement::fail(checked, format!("merge order {got_keys:?} vs {expected:?}"));
        }
    }
    Agreement::ok(checked)
}

// ---- Target model (with 2-run relational non-interference) -----------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn TargetModel {
        inputs {
            explicit_a: bool, request_a: Nat, ambient_a: Nat, preset_a: Nat,
            explicit_b: bool, request_b: Nat, ambient_b: Nat, preset_b: Nat,
        }
        returns {
            model_a: Nat = if request_a > 0 { request_a } else if explicit_a { preset_a } else if ambient_a > 0 { ambient_a } else { preset_a },
            model_b: Nat = if request_b > 0 { request_b } else if explicit_b { preset_b } else if ambient_b > 0 { ambient_b } else { preset_b },
        }
        law explicit_discards_ambient("explicit_provider_discards_ambient_target: with an explicit provider, the ambient model cannot change the result") {
            (explicit_a && explicit_b && request_a == request_b && preset_a == preset_b) => out.model_a == out.model_b
        }
        law request_wins("a request model always wins") {
            request_a > 0 => out.model_a == request_a
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn TargetModelInherit {
        inputs {
            explicit_a: bool, request_a: Nat, ambient_a: Nat, preset_a: Nat,
            explicit_b: bool, request_b: Nat, ambient_b: Nat, preset_b: Nat,
        }
        returns {
            model_a: Nat = if request_a > 0 { request_a } else if ambient_a > 0 { ambient_a } else { preset_a },
            model_b: Nat = if request_b > 0 { request_b } else if ambient_b > 0 { ambient_b } else { preset_b },
        }
        law explicit_discards_ambient("explicit_provider_discards_ambient_target: with an explicit provider, the ambient model cannot change the result") {
            (explicit_a && explicit_b && request_a == request_b && preset_a == preset_b) => out.model_a == out.model_b
        }
    }
}

fn target_held() -> Agreement {
    let mut r = Rng::new(41);
    let models = ["", "request-model"];
    let ambient = ["", "ambient-a", "ambient-b"];
    let endpoints = [
        "",
        "https://ambient-a.test/x",
        "https://ambient-b.test/y",
        "http://example.com/",
    ];
    let providers = [
        ("openai", "gpt-6-luna"),
        ("gemini", "gemini-decision-2"),
        ("openrouter", "~typesafe/jev-latest"),
        ("typesafe", "jev-latest"),
        ("cloudflare-workers-ai", "typesafe/jev"),
        ("custom", ""),
    ];
    let mut checked = 0usize;

    for _ in 0..600 {
        let (provider, preset_model) = providers[r.next(providers.len())];
        let m = models[r.next(2)];
        let mut fields = vec![("provider".to_string(), Json::Str(provider.to_string()))];
        if !m.is_empty() {
            fields.push(("model".to_string(), Json::Str(m.to_string())));
        }
        let req_val = Json::Obj(fields);
        let has_explicit = r.next(2) == 1;
        let ma = ambient[r.next(3)];
        let mb = ambient[r.next(3)];
        let ea = endpoints[r.next(4)];
        let eb = endpoints[r.next(4)];
        let account = if r.next(2) == 1 {
            "0123456789abcdef0123456789abcdef"
        } else {
            "bad"
        };
        let settings = decision_config::preset(provider).unwrap();
        let explicit_val = if has_explicit {
            codec::field(&req_val, "provider")
        } else {
            None
        };
        let a = decision_config::configure_explicit(&req_val, &settings, ma, ea, account, explicit_val);
        let b = decision_config::configure_explicit(&req_val, &settings, mb, eb, account, explicit_val);
        checked += 1;

        if has_explicit {
            let same = match (&a, &b) {
                (Ok(sa), Ok(sb)) => {
                    sa.provider == sb.provider
                        && sa.api == sb.api
                        && sa.endpoint == sb.endpoint
                        && sa.model == sb.model
                        && sa.key_env == sb.key_env
                        && sa.auth == sb.auth
                        && sa.allow_local == sb.allow_local
                }
                (Err(ea), Err(eb)) => ea.code == eb.code && ea.message == eb.message,
                _ => false,
            };
            if !same {
                return Agreement::fail(
                    checked,
                    format!("configure_explicit differs on ambient {ma}/{ea} vs {mb}/{eb}"),
                );
            }
        }

        if let Ok(sa) = a {
            if provider != "cloudflare-workers-ai" {
                let names = [
                    "",
                    if m.is_empty() { "x" } else { m },
                    if ma.is_empty() { "y" } else { ma },
                    preset_model,
                ];
                let want = TargetModel::run(&TargetModelInput {
                    explicit_a: has_explicit,
                    request_a: u64::from(!m.is_empty()),
                    ambient_a: if ma.is_empty() { 0 } else { 2 },
                    preset_a: 3,
                    explicit_b: false,
                    request_b: 0,
                    ambient_b: 0,
                    preset_b: 0,
                })
                .model_a as usize;
                if sa.model != names[want] {
                    return Agreement::fail(
                        checked,
                        format!("configure model {}, the rule says {}", sa.model, names[want]),
                    );
                }
            }
        }
    }
    Agreement::ok(checked)
}

// ---- Canonical provider ----------------------------------------------------

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn CanonicalProvider {
        inputs { p: Nat }
        returns {
            c1: Nat = if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else { p },
            c2: Nat = if (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else { p }) == 1 {
                2
            } else if (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else { p }) == 3
                || (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else { p }) == 4
            {
                5
            } else if p == 1 {
                2
            } else if p == 3 || p == 4 {
                5
            } else {
                p
            },
        }
        law idempotent("canonical_provider_is_idempotent: canonicalizing twice is canonicalizing once") {
            out.c2 == out.c1
        }
    }
}

gdp_fun! {
    crate = ::gdp_wired::ir;
    pub fn CanonicalProviderSwap {
        inputs { p: Nat }
        returns {
            c1: Nat = if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else if p == 2 { 1 } else { p },
            c2: Nat = if (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else if p == 2 { 1 } else { p }) == 1 {
                2
            } else if (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else if p == 2 { 1 } else { p }) == 3
                || (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else if p == 2 { 1 } else { p }) == 4
            {
                5
            } else if (if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else if p == 2 { 1 } else { p }) == 2 {
                1
            } else {
                if p == 1 { 2 } else if p == 3 || p == 4 { 5 } else if p == 2 { 1 } else { p }
            },
        }
        law idempotent("canonical_provider_is_idempotent: canonicalizing twice is canonicalizing once") {
            out.c2 == out.c1
        }
    }
}

fn canonical_held() -> Agreement {
    let names = [
        "",
        "vercel-ai-gateway",
        "vercel",
        "gemini-decisions",
        "google-decisions",
        "gemini",
        "openai",
        "google",
        "custom",
        "Vercel-AI-Gateway",
    ];
    let mut checked = 0usize;
    for (i, &p) in names.iter().enumerate() {
        checked += 1;
        let c1 = decision_config::canonical(p);
        let c2 = decision_config::canonical(c1);
        if c2 != c1 {
            return Agreement::fail(checked, format!("canonical({p}) not idempotent"));
        }
        let out = CanonicalProvider::run(&CanonicalProviderInput { p: i as u64 }).c1 as usize;
        if names[out] != c1 {
            return Agreement::fail(checked, format!("canonical({p}) = {c1}, rule says {}", names[out]));
        }
    }
    Agreement::exhaustive(checked)
}

// ---- Decision budget -------------------------------------------------------

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum BudgetOp {
    Reserve = 0,
    Account = 1,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, serde::Serialize, serde::Deserialize, GdpChoice)]
pub enum UsageKind {
    Known = 0,
    Unknown = 1,
    Invalid = 2,
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule DecisionBudget {
        params { calls: Nat, limit: Nat }
        inputs { op: BudgetOp, usage: UsageKind, input: Nat, output: Nat }
        state { remaining: Nat = calls, evaluations: Nat = 0, tokens: Nat = 0 }
        flags {
            reserved = op == BudgetOp::Reserve && remaining > 0 && tokens < limit;
            accounting = op == BudgetOp::Account;
            known = op == BudgetOp::Account && usage == UsageKind::Known;
            unbounded = op == BudgetOp::Account && usage != UsageKind::Known;
            over = op == BudgetOp::Account && usage == UsageKind::Known
                && (input > limit || output > limit || input + output > limit - tokens);
        }
        step {
            remaining = if over || unbounded { 0 } else { remaining - (if reserved { 1 } else { 0 }) };
            evaluations = evaluations + (if reserved { 1 } else { 0 });
            tokens = if over { limit + 1 } else { tokens + (if known { input + output } else { 0 }) };
        }
        law tokens_capped("reported tokens never pass the limit but by the one saturating step") {
            tokens <= limit + 1
        }
        law calls_bounded("calls left and calls spent never pass the calls given") {
            remaining + evaluations <= calls
        }
        step_law reserve_needs_budget("a reservation needs a call and tokens left") {
            then { after.evaluations > evaluations => (remaining > 0 && tokens < limit) }
        }
        step_law unbounded_stops("unknown or invalid usage stops the budget") {
            when { flag::unbounded }
            then { after.remaining == 0 }
        }
        step_law overshoot_disables("reported_overshoot_disables_calls: an overshoot disables every later call") {
            when { flag::over }
            then { after.remaining == 0 && after.tokens > limit }
        }
        step_law accounting_no_refund("accounting_never_refunds_a_call: accounting never gives a call back") {
            when { flag::accounting }
            then { after.remaining <= remaining && after.evaluations == evaluations }
        }
        step_law tokens_mono("reported tokens never go down") {
            then { after.tokens >= tokens }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule DecisionBudgetKeepUnknown {
        params { calls: Nat, limit: Nat }
        inputs { op: BudgetOp, usage: UsageKind, input: Nat, output: Nat }
        state { remaining: Nat = calls, evaluations: Nat = 0, tokens: Nat = 0 }
        flags {
            reserved = op == BudgetOp::Reserve && remaining > 0 && tokens < limit;
            known = op == BudgetOp::Account && usage == UsageKind::Known;
            unbounded = op == BudgetOp::Account && usage != UsageKind::Known;
            over = op == BudgetOp::Account && usage == UsageKind::Known
                && (input > limit || output > limit || input + output > limit - tokens);
        }
        step {
            remaining = if over { 0 } else { remaining - (if reserved { 1 } else { 0 }) };
            evaluations = evaluations + (if reserved { 1 } else { 0 });
            tokens = if over { limit + 1 } else { tokens + (if known { input + output } else { 0 }) };
        }
        law tokens_capped("reported tokens never pass the limit but by the one saturating step") {
            tokens <= limit + 1
        }
        law calls_bounded("calls left and calls spent never pass the calls given") {
            remaining + evaluations <= calls
        }
        step_law unbounded_stops("unknown or invalid usage stops the budget") {
            when { flag::unbounded }
            then { after.remaining == 0 }
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule DecisionBudgetOvershootPerReport {
        params { calls: Nat, limit: Nat }
        inputs { op: BudgetOp, usage: UsageKind, input: Nat, output: Nat }
        state { remaining: Nat = calls, evaluations: Nat = 0, tokens: Nat = 0 }
        flags {
            reserved = op == BudgetOp::Reserve && remaining > 0 && tokens < limit;
            known = op == BudgetOp::Account && usage == UsageKind::Known;
            unbounded = op == BudgetOp::Account && usage != UsageKind::Known;
            over = op == BudgetOp::Account && usage == UsageKind::Known && (input > limit || output > limit);
        }
        step {
            remaining = if over || unbounded { 0 } else { remaining - (if reserved { 1 } else { 0 }) };
            evaluations = evaluations + (if reserved { 1 } else { 0 });
            tokens = if over { limit + 1 } else { tokens + (if known { input + output } else { 0 }) };
        }
        law tokens_capped("reported tokens never pass the limit but by the one saturating step") {
            tokens <= limit + 1
        }
    }
}

gdp_rule! {
    crate = ::gdp_wired::ir;
    pub rule DecisionBudgetRefund {
        params { calls: Nat, limit: Nat }
        inputs { op: BudgetOp, usage: UsageKind, input: Nat, output: Nat }
        state { remaining: Nat = calls, evaluations: Nat = 0, tokens: Nat = 0 }
        flags {
            reserved = op == BudgetOp::Reserve && remaining > 0 && tokens < limit;
            accounting = op == BudgetOp::Account;
            known = op == BudgetOp::Account && usage == UsageKind::Known;
            unbounded = op == BudgetOp::Account && usage != UsageKind::Known;
            over = op == BudgetOp::Account && usage == UsageKind::Known
                && (input > limit || output > limit || input + output > limit - tokens);
        }
        step {
            remaining = if over || unbounded {
                0
            } else {
                remaining - (if reserved { 1 } else { 0 }) + (if known { 1 } else { 0 })
            };
            evaluations = evaluations + (if reserved { 1 } else { 0 });
            tokens = if over { limit + 1 } else { tokens + (if known { input + output } else { 0 }) };
        }
        law tokens_capped("reported tokens never pass the limit but by the one saturating step") {
            tokens <= limit + 1
        }
        law calls_bounded("calls left and calls spent never pass the calls given") {
            remaining + evaluations <= calls
        }
        step_law accounting_no_refund("accounting_never_refunds_a_call: accounting never gives a call back") {
            when { flag::accounting }
            then { after.remaining <= remaining && after.evaluations == evaluations }
        }
    }
}

fn budget_held() -> Agreement {
    let mut r = Rng::new(43);
    let usages = [UsageKind::Known, UsageKind::Unknown, UsageKind::Invalid];
    let mut checked = 0usize;
    for _ in 0..600 {
        let calls = r.next(6) as u64;
        let limit = r.next(30) as u64;
        let mut rule = DecisionBudget::new(DecisionBudgetParams { calls, limit }).unwrap();
        let mut b = jev_policy::Budget {
            remaining: calls,
            evaluations: 0,
            tokens: 0,
            limit,
        };
        for _ in 0..12 {
            let op = if r.next(2) == 0 {
                BudgetOp::Reserve
            } else {
                BudgetOp::Account
            };
            let usage = usages[r.next(usages.len())];
            let input = r.next(30) as u64;
            let output = r.next(30) as u64;
            if op == BudgetOp::Reserve {
                if let Some(next) = jev_policy::reserve(b) {
                    b = next;
                }
            } else {
                let u = match usage {
                    UsageKind::Known => decision_core::Usage::Known { input, output },
                    UsageKind::Unknown => decision_core::Usage::Unknown,
                    UsageKind::Invalid => decision_core::Usage::Invalid,
                };
                b = decision_core::account(b, u).0;
            }
            rule.step(DecisionBudgetInput {
                op,
                usage,
                input,
                output,
            })
            .unwrap();
            checked += 1;
            let st = rule.state();
            if st.remaining != b.remaining
                || st.evaluations != b.evaluations
                || st.tokens != b.tokens
            {
                return Agreement::fail(checked, "decision budget mismatch");
            }
        }
    }
    Agreement::ok(checked)
}

pub fn entries() -> Vec<Entry> {
    vec![
        Entry::decisions(
            "decision profiles",
            "choose profile",
            ChooseProfile::machine(),
            ChooseProfile::laws(),
            vec![
                Broken::decision(
                    "an ambient selector that wins over the explicit one",
                    ChooseProfileAmbientFirst::machine(),
                    ChooseProfileAmbientFirst::laws().remove(0),
                ),
                Broken::decision(
                    "a named provider that still takes the ambient profile",
                    ChooseProfileProviderIgnored::machine(),
                    ChooseProfileProviderIgnored::laws().remove(0),
                ),
            ],
            vec![
                held_exhaustive(
                    "Profiles.chooseProfile (every selector over four names)",
                    choose_held,
                ),
                held(
                    "Profiles.applyDocument (a provider-only request bypasses the document)",
                    bypass_held,
                ),
            ],
        ),
        Entry::decisions(
            "decision profiles",
            "merge one key",
            MergeOneKey::machine(),
            MergeOneKey::laws(),
            vec![Broken::decision(
                "a merge that keeps the old providerOptions",
                MergeOneKeyDeep::machine(),
                MergeOneKeyDeep::laws().remove(0),
            )],
            vec![held(
                "Profiles.merge (every key, and the field order)",
                merge_held,
            )],
        ),
        Entry::decisions(
            "decision targets",
            "target model",
            TargetModel::machine(),
            TargetModel::laws(),
            vec![Broken::decision(
                "an explicit provider that inherits DECISION_MODEL",
                TargetModelInherit::machine(),
                TargetModelInherit::laws().remove(0),
            )],
            vec![held(
                "Config.configureExplicit (ambient model and endpoint changed, failures included)",
                target_held,
            )],
        ),
        Entry::decisions(
            "decision targets",
            "canonical provider",
            CanonicalProvider::machine(),
            CanonicalProvider::laws(),
            vec![Broken::decision(
                "an alias map that swaps vercel back",
                CanonicalProviderSwap::machine(),
                CanonicalProviderSwap::laws().remove(0),
            )],
            vec![held_exhaustive("Config.canonical", canonical_held)],
        ),
        Entry::rule(
            "the decision budget",
            "decision budget",
            DecisionBudget::machine(),
            DecisionBudget::laws(),
            DecisionBudget::step_laws(),
            vec![
                Broken::rule(
                    "unknown usage that keeps the calls",
                    DecisionBudgetKeepUnknown::machine(),
                    DecisionBudgetKeepUnknown::laws(),
                    DecisionBudgetKeepUnknown::step_laws(),
                ),
                Broken::rule(
                    "an overshoot checked only per report, not against what is left",
                    DecisionBudgetOvershootPerReport::machine(),
                    DecisionBudgetOvershootPerReport::laws(),
                    DecisionBudgetOvershootPerReport::step_laws(),
                ),
                Broken::rule(
                    "accounting that refunds a call",
                    DecisionBudgetRefund::machine(),
                    DecisionBudgetRefund::laws(),
                    DecisionBudgetRefund::step_laws(),
                ),
            ],
            vec![held(
                "Core.reserve and Decision.account (rule.compare)",
                budget_held,
            )],
        ),
    ]
}
