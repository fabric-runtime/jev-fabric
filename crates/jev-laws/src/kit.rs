//! Shared runner harness and Markdown generator for all native Rust `gdp-wired`
//! law suites in `crates/jev-laws`.

use std::time::Instant;

use gdp_wired::prelude::*;

pub struct Agreement {
    pub checked: usize,
    pub failure: Option<String>,
    pub exhaustive: bool,
}

impl Agreement {
    pub fn ok(checked: usize) -> Self {
        Self {
            checked,
            failure: None,
            exhaustive: false,
        }
    }

    pub fn exhaustive(checked: usize) -> Self {
        Self {
            checked,
            failure: None,
            exhaustive: true,
        }
    }

    pub fn fail(checked: usize, msg: impl Into<String>) -> Self {
        Self {
            checked,
            failure: Some(msg.into()),
            exhaustive: false,
        }
    }
}

pub struct Held {
    pub against: &'static str,
    pub exhaustive: bool,
    pub run: Box<dyn Fn() -> Agreement>,
}

pub struct Broken {
    pub what: &'static str,
    pub machine: Machine,
    pub laws: Vec<Law>,
    pub steps: Vec<StepLaw>,
    pub is_decision: bool,
}

impl Broken {
    pub fn rule(what: &'static str, machine: Machine, laws: Vec<Law>, steps: Vec<StepLaw>) -> Self {
        Self {
            what,
            machine,
            laws,
            steps,
            is_decision: false,
        }
    }

    pub fn decision(what: &'static str, machine: Machine, law: Law) -> Self {
        Self {
            what,
            machine,
            laws: vec![law],
            steps: Vec::new(),
            is_decision: true,
        }
    }
}

pub struct Entry {
    pub area: &'static str,
    pub name: &'static str,
    pub is_decision: bool,
    pub machine: Machine,
    pub laws: Vec<Law>,
    pub steps: Vec<StepLaw>,
    pub broken: Vec<Broken>,
    pub held: Vec<Held>,
}

impl Entry {
    pub fn rule(
        area: &'static str,
        name: &'static str,
        machine: Machine,
        laws: Vec<Law>,
        steps: Vec<StepLaw>,
        broken: Vec<Broken>,
        held: Vec<Held>,
    ) -> Self {
        Self {
            area,
            name,
            is_decision: false,
            machine,
            laws,
            steps,
            broken,
            held,
        }
    }

    pub fn decisions(
        area: &'static str,
        name: &'static str,
        machine: Machine,
        laws: Vec<Law>,
        broken: Vec<Broken>,
        held: Vec<Held>,
    ) -> Self {
        Self {
            area,
            name,
            is_decision: true,
            machine,
            laws,
            steps: Vec::new(),
            broken,
            held,
        }
    }
}

pub fn held(against: &'static str, f: impl Fn() -> Agreement + 'static) -> Held {
    Held {
        against,
        exhaustive: false,
        run: Box::new(f),
    }
}

pub fn held_exhaustive(against: &'static str, f: impl Fn() -> Agreement + 'static) -> Held {
    Held {
        against,
        exhaustive: true,
        run: Box::new(f),
    }
}

#[allow(dead_code)]
pub struct Row {
    pub area: &'static str,
    pub law: String,
    pub how: String,
    pub verdict: String,
    pub ok: bool,
}

/// Small deterministic xorshift32 PRNG matching the original test seeds.
pub struct Rng(u32);

impl Rng {
    pub fn new(seed: u32) -> Self {
        Self(if seed == 0 { 1 } else { seed })
    }

    pub fn next(&mut self, n: usize) -> usize {
        let mut s = self.0;
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        self.0 = s;
        if n == 0 {
            0
        } else {
            (s as usize) % n
        }
    }
}

fn elapsed_ms(t0: Instant) -> u128 {
    t0.elapsed().as_millis()
}

pub fn run_entry(e: &Entry) -> Vec<Row> {
    let mut rows = Vec::new();
    let name = e.name;

    if e.is_decision {
        for law in &e.laws {
            let t0 = Instant::now();
            let v = prove_decision(&e.machine, std::slice::from_ref(law));
            let ok = v.proven && v.checked;
            rows.push(Row {
                area: e.area,
                law: law.name.clone(),
                how: format!("fun '{name}' (prove_decision)"),
                verdict: if ok {
                    format!("proven, checked ({} ms)", elapsed_ms(t0))
                } else {
                    format!(
                        "NOT PROVEN: {:?} {:?} {:?}",
                        v.goal, v.stuck, v.why
                    )
                },
                ok,
            });
        }
    } else {
        let t0 = Instant::now();
        let v = if e.steps.is_empty() {
            prove_rule(&e.machine, &e.laws)
        } else {
            prove_steps(&e.machine, &e.laws, &e.steps)
        };
        let ok = v.proven && v.checked;
        let how = if e.steps.is_empty() {
            format!("rule '{name}' (prove_rule)")
        } else {
            format!("rule '{name}' (prove_steps)")
        };
        let dt = elapsed_ms(t0);
        for l in &e.laws {
            rows.push(Row {
                area: e.area,
                law: l.name.clone(),
                how: how.clone(),
                verdict: if ok {
                    format!("proven, checked ({dt} ms for the rule)")
                } else {
                    format!("NOT PROVEN: {:?} {:?} {:?}", v.goal, v.stuck, v.why)
                },
                ok,
            });
        }
        for s in &e.steps {
            rows.push(Row {
                area: e.area,
                law: s.name.clone(),
                how: how.clone(),
                verdict: if ok {
                    format!("proven, checked ({dt} ms for the rule)")
                } else {
                    format!("NOT PROVEN: {:?} {:?} {:?}", v.goal, v.stuck, v.why)
                },
                ok,
            });
        }
    }

    for b in &e.broken {
        let t0 = Instant::now();
        let v = if b.is_decision {
            prove_decision(&b.machine, &b.laws)
        } else if b.steps.is_empty() {
            prove_rule(&b.machine, &b.laws)
        } else {
            prove_steps(&b.machine, &b.laws, &b.steps)
        };
        let refuted = !v.proven && v.stuck.as_deref() == Some("sat");
        let dt = elapsed_ms(t0);
        let detail = if v.witness.is_some() {
            " (a state breaks it)"
        } else {
            ""
        };
        rows.push(Row {
            area: e.area,
            law: format!("broken: {}", b.what),
            how: format!("the same laws on the broken '{name}'"),
            verdict: if refuted {
                format!(
                    "refused at {}{detail} ({dt} ms)",
                    v.goal.as_deref().unwrap_or("?")
                )
            } else if v.proven {
                "PROVEN: the broken variant got through".to_string()
            } else {
                format!("INCONCLUSIVE: {:?} {:?}", v.stuck, v.why)
            },
            ok: refuted,
        });
    }

    for h in &e.held {
        let t0 = Instant::now();
        let a = (h.run)();
        let ok = a.failure.is_none() && a.checked > 0 && (!h.exhaustive || a.exhaustive);
        let dt = elapsed_ms(t0);
        rows.push(Row {
            area: e.area,
            law: format!("held to {}", h.against),
            how: format!("'{name}' run beside the real code"),
            verdict: if let Some(msg) = a.failure {
                format!("DIFFERS: {msg}")
            } else {
                let unit = if a.exhaustive {
                    "cases (every one)"
                } else {
                    "steps"
                };
                format!("agrees on {} {unit} ({dt} ms)", a.checked)
            },
            ok,
        });
    }

    rows
}

const INTRO: &str = "\
# Laws

Every rule below is stated natively in Rust with [`gdp-wired`](https://github.com/monotykamary/gdp-wired)
(`gdp_rule!`, `gdp_fun!`, `#[derive(GdpChoice)]` in `crates/jev-laws`), proven by `gdp-wired-solver`
and independently checked by `gdp-wired-kernel` (zero solver trust) on every CI run
(`cargo run --release -p jev-laws`). For each rule, the suite also keeps a broken variant and asserts
that the prover refuses it, and runs the rule directly in-process beside the real Rust implementation
in `crates/jev-core` and `crates/jev-fabric`.

What this proves: the policy rules themselves — bounded queues and rings, strict UTF-8 and JSON
scanning, budget accounting, store-format adoption and refusal, spool offset/loss disclosure,
watch cadence, serve hub accounting, and decision target/profile selection. What it does not prove:
OS process isolation, kernel scheduling, network I/O, or TLS (covered by the black-box conformance
suite in `test/conformance/` and `test/rust/`).

*Generated by `cargo run --release -p jev-laws -- --doc`. Do not edit by hand.*
";

pub fn render_markdown(entries: &[Entry]) -> String {
    let mut areas: Vec<&'static str> = Vec::new();
    for e in entries {
        if !areas.contains(&e.area) {
            areas.push(e.area);
        }
    }

    let mut laws = 0usize;
    let mut broken = 0usize;
    let mut held_n = 0usize;
    let mut body = Vec::new();

    for area in &areas {
        body.push(format!("## {area}"));
        body.push(String::new());
        for e in entries.iter().filter(|x| x.area == *area) {
            let name = e.name;
            if e.is_decision {
                laws += e.laws.len();
                body.push(format!("Decisions (`{name}`, `prove_decision`):"));
                body.push(String::new());
                for l in &e.laws {
                    body.push(format!("- {}", l.name));
                }
                body.push(String::new());
            } else {
                let how = if e.steps.is_empty() {
                    "prove_rule"
                } else {
                    "prove_steps"
                };
                laws += e.laws.len() + e.steps.len();
                body.push(format!("Laws (`{name}`, `{how}`):"));
                body.push(String::new());
                for l in &e.laws {
                    body.push(format!("- {}", l.name));
                }
                for s in &e.steps {
                    body.push(format!("- {}", s.name));
                }
                body.push(String::new());
            }
            if !e.broken.is_empty() {
                broken += e.broken.len();
                body.push(format!("Bugs refused (on the broken `{name}`):"));
                body.push(String::new());
                for b in &e.broken {
                    body.push(format!("- {}", b.what));
                }
                body.push(String::new());
            }
            if !e.held.is_empty() {
                held_n += e.held.len();
                body.push(format!("Held to the real code (`{name}`):"));
                body.push(String::new());
                for h in &e.held {
                    let suffix = if h.exhaustive { " (every case)" } else { "" };
                    body.push(format!("- {}{suffix}", h.against));
                }
                body.push(String::new());
            }
        }
    }

    let total = laws + broken + held_n;
    let summary = format!(
        "{total} rows over {} areas: {laws} laws, {broken} bugs refused, {held_n} comparisons with the real code.",
        areas.len()
    );
    let body_text = body.join("\n").trim_end().to_string();
    format!("{INTRO}\n{summary}\n\n{body_text}\n")
}
