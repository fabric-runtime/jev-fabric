//! Oracle exposing Rust `jev-core` (and `jev-fabric::store`) for native
//! `gdp-wired` law checks (`laws/*.ts`) via both C FFI (`cdylib`) and stdio.

use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::mpsc;
use std::sync::{Arc, Mutex, OnceLock};
use std::thread;
use std::time::Duration;

use jev_core::codec::{self, field, Json};
use jev_core::decision::{config as decision_config, decision_core, profiles as decision_profiles};
use jev_core::jev_client::{self, Client as JevClient, EvalStep, Settings as JevSettings};
use jev_core::jev_core as jev_policy;
use jev_core::jev_http;
use jev_core::jobs as jobs_core;
use jev_core::monitor as monitor_core;
use jev_core::print::{boolean, quote};
use jev_core::result::ErrInfo;
use jev_core::serve as serve_core;
use jev_core::spool as spool_core;
use jev_core::store as store_core;
use jev_core::time as time_core;
use jev_core::wire;

struct JevSessionHarness {
    session: Arc<jev_fabric::jev::JevSession>,
    holding: Arc<AtomicUsize>,
    started: Arc<AtomicUsize>,
    returned: Arc<AtomicUsize>,
    latest: Arc<AtomicUsize>,
    error: Arc<Mutex<Option<String>>>,
    arrived: usize,
    gates: Vec<mpsc::Sender<()>>,
    handles: Vec<thread::JoinHandle<()>>,
}

impl JevSessionHarness {
    fn new() -> Self {
        let client = JevClient {
            settings: JevSettings {
                endpoint: String::new(),
                model: String::new(),
                command: String::new(),
                timeout: 1000,
            },
            budget: jev_policy::budget(0, 0),
            key: "0".to_string(),
        };
        Self {
            session: Arc::new(jev_fabric::jev::JevSession::new(client)),
            holding: Arc::new(AtomicUsize::new(0)),
            started: Arc::new(AtomicUsize::new(0)),
            returned: Arc::new(AtomicUsize::new(0)),
            latest: Arc::new(AtomicUsize::new(0)),
            error: Arc::new(Mutex::new(None)),
            arrived: 0,
            gates: Vec::new(),
            handles: Vec::new(),
        }
    }

    fn cleanup(&mut self) {
        for tx in self.gates.drain(..) {
            let _ = tx.send(());
        }
        for h in self.handles.drain(..) {
            let _ = h.join();
        }
    }
}

struct OracleState {
    channel: monitor_core::Channel,
    frame: monitor_core::Frame,
    model: monitor_core::Model,
    ring: jobs_core::Ring,
    hub: serve_core::Hub,
    jev_session: Option<JevSessionHarness>,
}

fn oracle_state() -> &'static Mutex<OracleState> {
    static STATE: OnceLock<Mutex<OracleState>> = OnceLock::new();
    STATE.get_or_init(|| {
        Mutex::new(OracleState {
            channel: monitor_core::Channel::default(),
            frame: monitor_core::Frame::default(),
            model: monitor_core::Model::default(),
            ring: jobs_core::Ring::empty(),
            hub: serve_core::Hub::new(),
            jev_session: None,
        })
    })
}

fn with_home<T>(home: &str, f: impl FnOnce() -> T) -> T {
    let saved = std::env::var_os("JEV_FABRIC_HOME");
    std::env::set_var("JEV_FABRIC_HOME", home);
    let out = f();
    match saved {
        Some(v) => std::env::set_var("JEV_FABRIC_HOME", v),
        None => std::env::remove_var("JEV_FABRIC_HOME"),
    }
    out
}

fn byte_array_field(obj: &Json, key: &str) -> Vec<u8> {
    match field(obj, key) {
        Some(Json::Arr(items)) => items
            .iter()
            .filter_map(|v| match v {
                Json::Num(lex) => lex.parse::<u8>().ok(),
                _ => None,
            })
            .collect(),
        _ => Vec::new(),
    }
}

fn str_array_field(obj: &Json, key: &str) -> Vec<String> {
    match field(obj, key) {
        Some(Json::Arr(items)) => items
            .iter()
            .filter_map(|v| match v {
                Json::Str(s) => Some(s.clone()),
                _ => None,
            })
            .collect(),
        _ => Vec::new(),
    }
}

fn str_field<'a>(obj: &'a Json, key: &str) -> &'a str {
    match field(obj, key) {
        Some(Json::Str(s)) => s.as_str(),
        _ => "",
    }
}

fn u64_field(obj: &Json, key: &str) -> Option<u64> {
    match field(obj, key) {
        Some(Json::Num(lex)) => lex.parse::<u64>().ok(),
        _ => None,
    }
}

fn bool_field(obj: &Json, key: &str) -> bool {
    matches!(field(obj, key), Some(Json::Bool(true)))
}

fn handle(req: &Json) -> String {
    let op = str_field(req, "op");
    match op {
        "time.parsed" => {
            let given = bool_field(req, "given");
            let ms = u64_field(req, "ms").unwrap_or(0);
            let max = u64_field(req, "max").unwrap_or(0);
            match time_core::parsed(if given { Some(ms) } else { None }, max) {
                Ok(v) => format!("{{\"ok\":true,\"value\":{}}}", v),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "time.parse" => {
            let raw = str_field(req, "raw");
            let max = u64_field(req, "max").unwrap_or(0);
            match time_core::parse(raw, max) {
                Ok(v) => format!("{{\"ok\":true,\"value\":{}}}", v),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "time.config" => {
            let raw = str_field(req, "raw");
            let fallback = u64_field(req, "fallback").unwrap_or(0);
            let max = u64_field(req, "max").unwrap_or(0);
            match time_core::config(raw, fallback, max) {
                Ok(v) => format!("{{\"ok\":true,\"value\":{}}}", v),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "time.remaining" => {
            let started = u64_field(req, "started").unwrap_or(0);
            let duration = u64_field(req, "duration").unwrap_or(0);
            let now = u64_field(req, "now").unwrap_or(0);
            let left = time_core::remaining(time_core::Budget { started, duration }, now);
            format!("{{\"left\":{}}}", left)
        }
        "time.cap" => {
            let left = u64_field(req, "left").unwrap_or(0);
            let local = u64_field(req, "local").unwrap_or(0);
            format!("{{\"ms\":{}}}", time_core::cap(left, local))
        }
        "store.decide" => {
            let answer = str_field(req, "answer");
            let mutating = bool_field(req, "mutating");
            match store_core::decide(answer, mutating) {
                store_core::Decision::Accept => "{\"d\":\"accept\"}".to_string(),
                store_core::Decision::Adopt => "{\"d\":\"adopt\"}".to_string(),
                store_core::Decision::Refuse(msg) => {
                    format!("{{\"d\":\"refuse\",\"message\":{}}}", quote(&msg))
                }
            }
        }
        "store.versioned" => {
            let n = u64_field(req, "n").unwrap_or(0);
            let shown = str_field(req, "shown");
            match store_core::versioned(n, shown) {
                store_core::Decision::Accept => "{\"d\":\"accept\"}".to_string(),
                store_core::Decision::Adopt => "{\"d\":\"adopt\"}".to_string(),
                store_core::Decision::Refuse(msg) => {
                    format!("{{\"d\":\"refuse\",\"message\":{}}}", quote(&msg))
                }
            }
        }
        "store.hostAttempt" => {
            let home = str_field(req, "home");
            let mutating = bool_field(req, "mutating");
            match jev_fabric::store::store_attempt_at(Some(home), mutating) {
                Ok(()) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.decodeUtf8" => {
            let bytes: Vec<u8> = match field(req, "bytes") {
                Some(Json::Arr(items)) => items
                    .iter()
                    .filter_map(|v| match v {
                        Json::Num(lex) => lex.parse::<u8>().ok(),
                        _ => None,
                    })
                    .collect(),
                _ => Vec::new(),
            };
            match codec::decode_utf8(&bytes) {
                Ok(s) => {
                    let cps: Vec<String> = s.chars().map(|c| (c as u32).to_string()).collect();
                    format!("{{\"ok\":true,\"cps\":[{}]}}", cps.join(","))
                }
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.scanStep" => {
            let mut s = codec::Scan {
                quoted: bool_field(req, "quoted"),
                escaped: bool_field(req, "escaped"),
                depth: u64_field(req, "depth").unwrap_or(0) as u32,
                work: u64_field(req, "work").unwrap_or(0) as u32,
            };
            let c = u64_field(req, "c").unwrap_or(0) as u32;
            let wide = bool_field(req, "wide");
            codec::scan_step(&mut s, c, wide);
            format!(
                "{{\"quoted\":{},\"escaped\":{},\"depth\":{},\"work\":{}}}",
                boolean(s.quoted),
                boolean(s.escaped),
                s.depth,
                s.work
            )
        }
        "codec.scanText" => {
            let text = str_field(req, "text");
            let bytes = u64_field(req, "bytes").unwrap_or(0) as usize;
            let work = u64_field(req, "work").unwrap_or(0) as u32;
            let error = str_field(req, "error");
            match codec::scan_text(text, bytes, work, error) {
                Ok(()) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.parse" => {
            let text = str_field(req, "text");
            match codec::parse(text) {
                Ok(v) => {
                    let first_num = match &v {
                        Json::Arr(items) => match items.first() {
                            Some(Json::Num(lex)) => format!(",\"firstNum\":{}", quote(lex)),
                            _ => String::new(),
                        },
                        _ => String::new(),
                    };
                    format!("{{\"ok\":true{}}}", first_num)
                }
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "codec.writeWithFuel" => {
            let fuel = u64_field(req, "fuel").unwrap_or(0) as u32;
            let Some(val) = field(req, "value") else {
                return "{\"ok\":false,\"code\":22,\"message\":\"missing value\"}".to_string();
            };
            match codec::write_with_fuel(fuel, val) {
                Ok(text) => format!("{{\"ok\":true,\"value\":{}}}", quote(&text)),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "wire.response" => {
            let request_text = str_field(req, "request");
            let response_text = str_field(req, "response");
            let parsed_req = match wire::request(request_text) {
                Ok(r) => r,
                Err(e) => {
                    return format!(
                        "{{\"ok\":false,\"stage\":\"request\",\"code\":{},\"message\":{}}}",
                        e.code,
                        quote(&e.message)
                    );
                }
            };
            match wire::response(response_text, &parsed_req) {
                Ok(_) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"stage\":\"response\",\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "spool.span" => {
            let retained = u64_field(req, "retained").unwrap_or(0);
            let count = u64_field(req, "count").unwrap_or(0);
            let offset = u64_field(req, "offset").unwrap_or(0);
            let max = u64_field(req, "max").unwrap_or(0);
            let s = spool_core::span(retained, count, offset, max);
            format!(
                "{{\"start\":{},\"length\":{},\"omitted\":{}}}",
                s.start, s.length, s.omitted
            )
        }
        "spool.slices" => {
            let start = u64_field(req, "start").unwrap_or(0);
            let length = u64_field(req, "length").unwrap_or(0);
            let sl = spool_core::slices(start, length);
            let items: Vec<String> = sl
                .iter()
                .map(|s| format!("{{\"at\":{},\"length\":{}}}", s.at, s.length))
                .collect();
            format!("{{\"slices\":[{}]}}", items.join(","))
        }
        "spool.overwritten" => {
            let start = u64_field(req, "start").unwrap_or(0);
            let length = u64_field(req, "length").unwrap_or(0);
            let after = u64_field(req, "after").unwrap_or(0);
            format!(
                "{{\"lost\":{}}}",
                spool_core::overwritten(start, length, after)
            )
        }
        "spool.held" => {
            let bytes = byte_array_field(req, "bytes");
            format!("{{\"held\":{}}}", spool_core::held(&bytes))
        }
        "spool.kept" => {
            let bytes = byte_array_field(req, "bytes");
            let ended = bool_field(req, "ended");
            format!("{{\"len\":{}}}", spool_core::kept(&bytes, ended).len())
        }
        "spool.answerNow" => {
            let expired = bool_field(req, "expired");
            let returned = bool_field(req, "returned");
            let eof = bool_field(req, "eof");
            format!(
                "{{\"answer\":{}}}",
                boolean(spool_core::answer_now(expired, returned, eof))
            )
        }
        "monitor.decide" => {
            let s = monitor_core::Summary {
                finished: bool_field(req, "finished"),
                lines: u64_field(req, "lines").unwrap_or(0) as usize,
                batches: 0,
            };
            let receipt = str_field(req, "receipt");
            let elapsed = u64_field(req, "elapsed").unwrap_or(0);
            let duration = u64_field(req, "duration").unwrap_or(0);
            match monitor_core::decide(&s, receipt, elapsed, duration) {
                monitor_core::Decision::Poll => {
                    "{\"d\":\"poll\",\"reason\":\"\",\"terminal\":false}".to_string()
                }
                monitor_core::Decision::Stop { reason, terminal } => format!(
                    "{{\"d\":\"stop\",\"reason\":{},\"terminal\":{}}}",
                    quote(reason.as_str()),
                    boolean(terminal)
                ),
            }
        }
        "monitor.channelReset" => {
            let mut st = oracle_state().lock().unwrap();
            st.channel = monitor_core::Channel::default();
            "{\"ok\":true}".to_string()
        }
        "monitor.channelStep" => {
            let op_kind = str_field(req, "opKind");
            let text = str_field(req, "text");
            let clipped = bool_field(req, "clipped");
            let seq = u64_field(req, "seq").unwrap_or(0) as u32;
            let literal = str_field(req, "literal");
            let batch_max = u64_field(req, "batchMax").unwrap_or(monitor_core::BATCH_MAX as u64) as usize;
            let mut st = oracle_state().lock().unwrap();
            let hit = jev_policy::monitor(text, literal, &st.channel.previous).is_some();
            let c = std::mem::take(&mut st.channel);
            let p = if op_kind == "flush" {
                monitor_core::flush("stdout", c)
            } else {
                monitor_core::push(
                    "stdout",
                    c,
                    monitor_core::Line {
                        text: text.to_string(),
                        clipped,
                    },
                    seq,
                    literal,
                    batch_max,
                )
            };
            st.channel = p.channel;
            let outs: Vec<String> = p.outs.iter().map(|o| quote(o)).collect();
            format!(
                "{{\"hit\":{},\"outs\":[{}],\"emitted\":{},\"pending\":{},\"clips\":{},\"batches\":{}}}",
                boolean(hit),
                outs.join(","),
                st.channel.emitted,
                st.channel.pending.lines.len(),
                st.channel.pending.clipped,
                st.channel.batches
            )
        }
        "monitor.limitedMatch" => {
            let text = str_field(req, "text");
            let literal = str_field(req, "literal");
            let previous = str_field(req, "previous");
            let allowed = bool_field(req, "allowed");
            match monitor_core::limited_match(text, literal, previous, allowed) {
                Some(v) => format!("{{\"matched\":true,\"value\":{}}}", quote(&v)),
                None => "{\"matched\":false}".to_string(),
            }
        }
        "monitor.frameReset" => {
            let mut st = oracle_state().lock().unwrap();
            st.frame = monitor_core::Frame::default();
            "{\"ok\":true}".to_string()
        }
        "monitor.frameStep" => {
            let chunk = str_field(req, "chunk");
            let loss = bool_field(req, "loss");
            let limit = u64_field(req, "limit").unwrap_or(monitor_core::LINE_MAX as u64) as usize;
            let mut st = oracle_state().lock().unwrap();
            let framed = monitor_core::frame_chunk(&st.frame, chunk, loss, limit);
            let lines_count = framed.lines.len();
            let last_len = framed
                .lines
                .first()
                .map(|l| jev_core::text::cp_length(&l.text))
                .unwrap_or(0);
            let has_last = !framed.lines.is_empty();
            st.frame = framed.frame;
            format!(
                "{{\"linesCount\":{},\"hasLast\":{},\"lastLen\":{},\"partialLen\":{},\"clipped\":{}}}",
                lines_count,
                boolean(has_last),
                last_len,
                jev_core::text::cp_length(&st.frame.partial),
                boolean(st.frame.clipped)
            )
        }
        "monitor.cursorReset" => {
            let mut st = oracle_state().lock().unwrap();
            st.model = monitor_core::Model::default();
            "{\"ok\":true}".to_string()
        }
        "monitor.cursorStep" => {
            let line = str_field(req, "line");
            let literal = str_field(req, "literal");
            let batch_max = u64_field(req, "batchMax").unwrap_or(monitor_core::BATCH_MAX as u64) as usize;
            let mut st = oracle_state().lock().unwrap();
            let m = std::mem::take(&mut st.model);
            let step = monitor_core::consume_line(line, m, literal, batch_max);
            st.model = step.model;
            let loss_outs = step
                .outs
                .iter()
                .filter(|o| o.starts_with("{\"type\":\"monitor.loss\""))
                .count();
            format!(
                "{{\"lossOuts\":{},\"last\":{},\"losses\":{},\"finished\":{}}}",
                loss_outs,
                st.model.last,
                st.model.losses,
                boolean(st.model.finished)
            )
        }
        "jobs.ringReset" => {
            let mut st = oracle_state().lock().unwrap();
            st.ring = jobs_core::Ring::empty();
            "{\"ok\":true}".to_string()
        }
        "jobs.ringEvent" => {
            let kind = str_field(req, "kind");
            let data = str_field(req, "data");
            let mut st = oracle_state().lock().unwrap();
            let ring = std::mem::replace(&mut st.ring, jobs_core::Ring::empty());
            st.ring = jobs_core::event(ring, kind, data);
            let seqs: Vec<String> = st
                .ring
                .newest
                .iter()
                .rev()
                .map(|l| jobs_core::sequence(l).unwrap_or(0).to_string())
                .collect();
            format!(
                "{{\"next\":{},\"kept\":{},\"seqs\":[{}]}}",
                st.ring.next,
                st.ring.newest.len(),
                seqs.join(",")
            )
        }
        "jobs.cadenceStep" => {
            let p = jobs_core::Pending {
                unsaved: bool_field(req, "unsaved"),
                age: u64_field(req, "age").unwrap_or(jobs_core::SAVE_INTERVAL as u64) as u32,
                quiet: u64_field(req, "quiet").unwrap_or(0) as u32,
            };
            let changed = bool_field(req, "changed");
            let finished = bool_field(req, "finished");
            let announced = bool_field(req, "announced");
            let due = jobs_core::save_due(p, changed, finished);
            let next = jobs_core::after_tick(p, changed, due);
            let rest = jobs_core::rest_for(next, announced).unwrap_or(0);
            format!(
                "{{\"due\":{},\"unsaved\":{},\"age\":{},\"quiet\":{},\"rest\":{}}}",
                boolean(due),
                boolean(next.unsaved),
                next.age,
                next.quiet,
                rest
            )
        }
        "jobs.followLine" => {
            let line = str_field(req, "line");
            let cursor = u64_field(req, "cursor").unwrap_or(0) as u32;
            let f = jobs_core::follow_line(line, cursor);
            let losses = f
                .outs
                .iter()
                .filter(|o| o.starts_with("{\"type\":\"follow.loss\""))
                .count();
            format!(
                "{{\"cursor\":{},\"outsCount\":{},\"losses\":{}}}",
                f.cursor,
                f.outs.len(),
                losses
            )
        }
        "jobs.followDecision" => {
            let finished = bool_field(req, "finished");
            let expired = bool_field(req, "expired");
            let d = match jobs_core::follow_decision(finished, expired) {
                jobs_core::FollowDecision::Finished => "finished",
                jobs_core::FollowDecision::Expired => "expired",
                jobs_core::FollowDecision::Continue => "continue",
            };
            format!("{{\"d\":{}}}", quote(d))
        }
        "jobs.admit" => {
            let closed = bool_field(req, "closed");
            let total = u64_field(req, "total").unwrap_or(0) as usize;
            let max = u64_field(req, "max").unwrap_or(0) as usize;
            format!("{{\"ok\":{}}}", boolean(jobs_core::admit(closed, total, max)))
        }
        "jobs.classify" => {
            let id = str_field(req, "id");
            let meta_kind = str_field(req, "meta");
            let receipt_kind = str_field(req, "receipt");
            let ready_kind = str_field(req, "ready");
            let session = bool_field(req, "session");
            let sessions = bool_field(req, "sessions");
            let m = jobs_core::meta("", "1", if session { "session" } else { "durable" }, false);
            let make_res = |kind: &str, present: &str| match kind {
                "unreadable" => Err(ErrInfo::new(1, "x")),
                "empty" => Ok(String::new()),
                _ => Ok(present.to_string()),
            };
            let p = jobs_core::classify(
                id,
                &make_res(meta_kind, &m),
                &make_res(receipt_kind, "{\"state\":\"exited\",\"exitCode\":0}"),
                &make_res(ready_kind, "ready"),
                sessions,
            );
            let kind = match p {
                jobs_core::Probe::Skip => "skip",
                jobs_core::Probe::Lease(_) => "lease",
                jobs_core::Probe::Known(_) => "known",
            };
            format!("{{\"p\":{}}}", quote(kind))
        }
        "jobs.labelChecked" => {
            let text = str_field(req, "text");
            format!("{{\"ok\":{}}}", boolean(jobs_core::label_checked(text).is_ok()))
        }
        "jobs.reachesWorker" => {
            let argv = str_array_field(req, "argv");
            let refs: Vec<&str> = argv.iter().map(String::as_str).collect();
            format!("{{\"starts\":{}}}", boolean(jobs_core::reaches_worker(&refs)))
        }
        "jobs.hostMake" => {
            let home = str_field(req, "home");
            let max_jobs = u64_field(req, "maxJobs").unwrap_or(1024) as usize;
            match with_home(home, || jev_fabric::store::make(max_jobs)) {
                Ok(id) => format!("{{\"ok\":true,\"value\":{}}}", quote(&id)),
                Err(e) => format!("{{\"ok\":false,\"code\":{}}}", e.code),
            }
        }
        "jobs.hostEnqueue" => {
            let home = str_field(req, "home");
            let id = str_field(req, "id");
            let text = str_field(req, "text");
            let close = bool_field(req, "close");
            let max = u64_field(req, "max").unwrap_or(jobs_core::QUEUE_MAX as u64) as usize;
            match with_home(home, || jev_fabric::store::enqueue(id, text, close, max)) {
                Ok(n) => format!("{{\"ok\":true,\"value\":{}}}", n),
                Err(e) => format!("{{\"ok\":false,\"code\":{}}}", e.code),
            }
        }
        "jobs.hostDequeue" => {
            let home = str_field(req, "home");
            let id = str_field(req, "id");
            let max = u64_field(req, "max").unwrap_or(jobs_core::QUEUE_MAX as u64) as usize;
            match with_home(home, || jev_fabric::store::dequeue(id, max)) {
                Ok(raw) => {
                    let q = jobs_core::taken_bytes(&raw);
                    format!(
                        "{{\"ok\":true,\"closed\":{},\"len\":{}}}",
                        boolean(q.closed),
                        q.bytes.len()
                    )
                }
                Err(e) => format!("{{\"ok\":false,\"code\":{}}}", e.code),
            }
        }
        "serve.hubReset" => {
            let mut st = oracle_state().lock().unwrap();
            st.hub = serve_core::Hub::new();
            "{\"ok\":true}".to_string()
        }
        "serve.hubStep" => {
            let kind = str_field(req, "kind");
            let dir = str_field(req, "dir");
            let mut st = oracle_state().lock().unwrap();
            let h = &mut st.hub;
            let mut rejected = false;
            match kind {
                "line" => {
                    if h.serving() {
                        let _ = h.accept();
                    } else {
                        rejected = h.accept().is_err();
                    }
                }
                "answer" => {
                    if h.open > 0 {
                        let _ = h.answer();
                    } else {
                        rejected = h.answer().is_err();
                    }
                }
                "spawn" => {
                    if h.room() && h.serving() {
                        let _ = h.starting(dir);
                    } else {
                        rejected = h.starting(dir).is_err();
                    }
                }
                "launch" => {
                    let can = h
                        .get(dir)
                        .is_some_and(|c| c.live && c.group == serve_core::Group::None);
                    if can {
                        let _ = h.spawned(dir);
                    } else {
                        rejected = h.spawned(dir).is_err();
                    }
                }
                "reap" => {
                    let can = h
                        .get(dir)
                        .is_some_and(|c| c.group == serve_core::Group::Listed);
                    if can {
                        let _ = h.reaped(dir);
                    } else {
                        rejected = h.reaped(dir).is_err();
                    }
                }
                "finish" => h.finished(dir),
                "exit" => {
                    let can = h
                        .get(dir)
                        .is_some_and(|c| c.group != serve_core::Group::Listed);
                    if can {
                        let _ = h.exited(dir);
                    } else {
                        rejected = h.exited(dir).is_err();
                    }
                }
                "queue" => {
                    let _ = h.queue(dir);
                }
                "fed" => h.fed(dir),
                "end" => {
                    let _ = h.end(0, "");
                }
                "settle" => {
                    let _ = h.conclude();
                }
                _ => {}
            }
            let children_json: Vec<String> = h
                .children
                .iter()
                .map(|(d, c)| {
                    format!(
                        "{{\"dir\":{},\"live\":{},\"finished\":{},\"pending\":{},\"listed\":{},\"reaped\":{}}}",
                        quote(d),
                        boolean(c.live),
                        boolean(c.finished),
                        c.pending,
                        boolean(c.group == serve_core::Group::Listed),
                        boolean(c.group == serve_core::Group::Reaped)
                    )
                })
                .collect();
            format!(
                "{{\"rejected\":{},\"open\":{},\"accepted\":{},\"answered\":{},\"running\":{},\"ending\":{},\"concluded\":{},\"listedLen\":{},\"children\":[{}]}}",
                boolean(rejected),
                h.open,
                h.accepted,
                h.answered,
                h.running(),
                boolean(h.ending.is_some()),
                boolean(h.concluded),
                h.listed().len(),
                children_json.join(",")
            )
        }
        "serve.idAndRequest" => {
            let Some(val) = field(req, "value") else {
                return "{\"echo\":\"null\",\"reqOk\":false}".to_string();
            };
            let echo = serve_core::id(val);
            let echo_str = codec::encode(&echo).unwrap_or_else(|_| "null".to_string());
            let req_ok = serve_core::request(val).is_ok();
            format!("{{\"echo\":{},\"reqOk\":{}}}", echo_str, boolean(req_ok))
        }
        "serve.innerTimed" => {
            let requested = u64_field(req, "requested");
            let fallback = u64_field(req, "fallback").unwrap_or(30_000);
            let remaining = u64_field(req, "remaining").unwrap_or(0);
            let ms = serve_core::inner(requested, fallback, remaining);
            let call = serve_core::timed(vec!["x".to_string()], String::new(), ms, false);
            let (expired, timeout) = match call {
                Ok(c) => (false, c.timeout),
                Err(_) => (true, ms + serve_core::GRACE),
            };
            format!(
                "{{\"ms\":{},\"expired\":{},\"timeout\":{}}}",
                ms,
                boolean(expired),
                timeout
            )
        }
        "serve.control" => {
            let remaining = u64_field(req, "remaining").unwrap_or(0);
            match serve_core::control(vec!["x".to_string()], remaining, false) {
                Ok(c) => format!("{{\"ok\":true,\"timeout\":{}}}", c.timeout),
                Err(_) => "{\"ok\":false,\"timeout\":0}".to_string(),
            }
        }
        "serve.childLifetime" => {
            let given = bool_field(req, "given");
            let requested = if given { u64_field(req, "requested") } else { None };
            let left = u64_field(req, "left").unwrap_or(0);
            format!("{{\"lifetime\":{}}}", serve_core::child_lifetime(requested, left))
        }
        "jev.walk" => {
            let remaining = u64_field(req, "remaining").unwrap_or(0);
            let evaluations = u64_field(req, "evaluations").unwrap_or(0);
            let tokens = u64_field(req, "tokens").unwrap_or(0);
            let limit = u64_field(req, "limit").unwrap_or(0);
            let cached_key = str_field(req, "key").to_string();
            let req_op = str_field(req, "reqOp");
            let cred = bool_field(req, "cred");
            let late = bool_field(req, "late");
            let reply = str_field(req, "reply");
            let input = u64_field(req, "input").unwrap_or(0);
            let output = u64_field(req, "output").unwrap_or(0);

            let client = JevClient {
                settings: JevSettings {
                    endpoint: "https://example.invalid/".to_string(),
                    model: "jev-latest".to_string(),
                    command: "[\"cred\"]".to_string(),
                    timeout: 1000,
                },
                budget: jev_policy::Budget {
                    remaining,
                    evaluations,
                    tokens,
                    limit,
                },
                key: cached_key,
            };
            let request_json = if req_op == "invalid" {
                "{\"state\":{}}"
            } else {
                "{\"state\":{},\"questions\":{\"q\":{\"type\":\"noul\",\"instructions\":\"x\"}}}"
            };

            let mut clock = 0u64;
            let mut runs = 0u64;
            let mut sent = 0u64;
            let mut step = jev_client::start_evaluation(client, request_json);
            let (next_client, result) = loop {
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
                        let text = if reply == "ok" {
                            format!(
                                "{{\"model\":\"jev\",\"answers\":{{\"q\":{{\"type\":\"noul\",\"noul\":0.5}}}},\"usage\":{{\"input_tokens\":{},\"output_tokens\":{}}}}}",
                                input, output
                            )
                        } else {
                            "{\"model\":\"jev\"}".to_string()
                        };
                        let raw = if reply == "http" {
                            jev_http::pooled_status(500, Vec::new())
                        } else {
                            jev_http::pooled_status(200, text.into_bytes())
                        };
                        walk.resume(raw)
                    }
                    EvalStep::Done(c, r) => break (c, r),
                };
            };
            format!(
                "{{\"remaining\":{},\"evaluations\":{},\"tokens\":{},\"limit\":{},\"key\":{},\"runs\":{},\"sent\":{},\"accepted\":{}}}",
                next_client.budget.remaining,
                next_client.budget.evaluations,
                next_client.budget.tokens,
                next_client.budget.limit,
                quote(&next_client.key),
                runs,
                sent,
                if result.is_ok() { 1 } else { 0 }
            )
        }
        "jev.validationFirst" => {
            let text = str_field(req, "text");
            let client = JevClient {
                settings: JevSettings {
                    endpoint: "https://example.invalid/".to_string(),
                    model: "jev-latest".to_string(),
                    command: "[\"cred\"]".to_string(),
                    timeout: 1000,
                },
                budget: jev_policy::budget(1, 10),
                key: String::new(),
            };
            match jev_client::start_evaluation(client, text) {
                EvalStep::Done(_, res) => {
                    format!("{{\"done\":true,\"ok\":{}}}", boolean(res.is_ok()))
                }
                _ => "{\"done\":false,\"ok\":false}".to_string(),
            }
        }
        "jev.reserve" => {
            let b = jev_policy::Budget {
                remaining: u64_field(req, "remaining").unwrap_or(0),
                evaluations: u64_field(req, "evaluations").unwrap_or(0),
                tokens: u64_field(req, "tokens").unwrap_or(0),
                limit: u64_field(req, "limit").unwrap_or(0),
            };
            match jev_policy::reserve(b) {
                Some(n) => format!(
                    "{{\"ok\":true,\"remaining\":{},\"evaluations\":{},\"tokens\":{},\"limit\":{}}}",
                    n.remaining, n.evaluations, n.tokens, n.limit
                ),
                None => "{\"ok\":false}".to_string(),
            }
        }
        "jev.account" => {
            let b = jev_policy::Budget {
                remaining: u64_field(req, "remaining").unwrap_or(0),
                evaluations: u64_field(req, "evaluations").unwrap_or(0),
                tokens: u64_field(req, "tokens").unwrap_or(0),
                limit: u64_field(req, "limit").unwrap_or(0),
            };
            let reported = u64_field(req, "reported").unwrap_or(0);
            let n = jev_policy::account(b, reported);
            format!(
                "{{\"remaining\":{},\"evaluations\":{},\"tokens\":{},\"limit\":{}}}",
                n.remaining, n.evaluations, n.tokens, n.limit
            )
        }
        "jev.settle" => {
            let parse_state = |s: &str| match s {
                "running" => jev_policy::State::Running,
                "completed" => jev_policy::State::Completed,
                "attention" => jev_policy::State::Attention,
                "failed" => jev_policy::State::Failed,
                "cancelled" => jev_policy::State::Cancelled,
                _ => jev_policy::State::TimedOut,
            };
            let show_state = |s: jev_policy::State| match s {
                jev_policy::State::Running => "running",
                jev_policy::State::Completed => "completed",
                jev_policy::State::Attention => "attention",
                jev_policy::State::Failed => "failed",
                jev_policy::State::Cancelled => "cancelled",
                jev_policy::State::TimedOut => "timedOut",
            };
            let s = parse_state(str_field(req, "state"));
            let r = parse_state(str_field(req, "result"));
            format!("{{\"next\":{}}}", quote(show_state(jev_policy::settle(s, r))))
        }
        "jev.after" => {
            let r = match str_field(req, "receipt") {
                "executed" => jev_policy::Receipt::Executed,
                "stale" => jev_policy::Receipt::Stale,
                "blocked" => jev_policy::Receipt::Blocked,
                _ => jev_policy::Receipt::Unknown,
            };
            let next = match jev_policy::after(r) {
                jev_policy::Next::Verify => "verify",
                jev_policy::Next::Inspect => "inspect",
                jev_policy::Next::Reobserve => "reobserve",
                jev_policy::Next::Escalate => "escalate",
            };
            format!("{{\"next\":{}}}", quote(next))
        }
        "jev.httpRequest" => {
            let url = str_field(req, "url");
            let key = str_field(req, "key");
            let body = str_field(req, "body");
            let timeout = u64_field(req, "timeout").unwrap_or(0);
            match jev_http::request(url, key, body, timeout) {
                Ok(_) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "jev.credCheck" => {
            let raw = str_field(req, "raw");
            match jev_http::check_credential(raw) {
                Ok(_) => "{\"ok\":true}".to_string(),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "jev.httpCaptured" => {
            let code = u64_field(req, "code").unwrap_or(0) as i32;
            let flags = u64_field(req, "flags").unwrap_or(0) as u32;
            let stdout = str_field(req, "stdout").as_bytes().to_vec();
            let ok = jev_http::captured(Ok((code, flags, stdout))).is_ok();
            format!("{{\"ok\":{}}}", boolean(ok))
        }
        "serve.jevReset" => {
            let mut st = oracle_state().lock().unwrap();
            if let Some(mut old) = st.jev_session.take() {
                old.cleanup();
            }
            st.jev_session = Some(JevSessionHarness::new());
            "{\"ok\":true}".to_string()
        }
        "serve.jevCleanup" => {
            let mut st = oracle_state().lock().unwrap();
            if let Some(mut old) = st.jev_session.take() {
                old.cleanup();
            }
            "{\"ok\":true}".to_string()
        }
        "serve.jevStep" => {
            let kind = str_field(req, "kind");
            let mut st = oracle_state().lock().unwrap();
            let h = st.jev_session.get_or_insert_with(JevSessionHarness::new);
            if kind == "arrive" {
                let was_idle = h.holding.load(Ordering::SeqCst) == 0 && h.arrived == h.started.load(Ordering::SeqCst);
                let prev_started = h.started.load(Ordering::SeqCst);
                h.arrived += 1;
                let (tx, rx) = mpsc::channel::<()>();
                h.gates.push(tx);
                let sess = Arc::clone(&h.session);
                let holding = Arc::clone(&h.holding);
                let started = Arc::clone(&h.started);
                let returned = Arc::clone(&h.returned);
                let latest = Arc::clone(&h.latest);
                let error = Arc::clone(&h.error);
                let handle = thread::spawn(move || {
                    sess.use_client(move |mut c| {
                        let expected = latest.load(Ordering::SeqCst).to_string();
                        if c.key != expected {
                            *error.lock().unwrap() = Some(format!(
                                "an evaluation got client {}, not the latest {}",
                                c.key, expected
                            ));
                        }
                        let cur = holding.fetch_add(1, Ordering::SeqCst) + 1;
                        started.fetch_add(1, Ordering::SeqCst);
                        if cur > 1 {
                            *error.lock().unwrap() =
                                Some("two evaluations held the client at once".to_string());
                        }
                        let _ = rx.recv();
                        holding.fetch_sub(1, Ordering::SeqCst);
                        let next_ver = latest.fetch_add(1, Ordering::SeqCst) + 1;
                        c.key = next_ver.to_string();
                        returned.fetch_add(1, Ordering::SeqCst);
                        (c, ())
                    });
                });
                h.handles.push(handle);
                if was_idle {
                    while h.started.load(Ordering::SeqCst) == prev_started {
                        thread::sleep(Duration::from_micros(50));
                    }
                } else {
                    // Let queued thread reach the mutex.
                    thread::sleep(Duration::from_micros(100));
                }
            } else if !h.gates.is_empty() {
                let prev_returned = h.returned.load(Ordering::SeqCst);
                let expect_next_start = h.arrived > h.started.load(Ordering::SeqCst);
                let prev_started = h.started.load(Ordering::SeqCst);
                let tx = h.gates.remove(0);
                let _ = tx.send(());
                while h.returned.load(Ordering::SeqCst) == prev_returned {
                    thread::sleep(Duration::from_micros(50));
                }
                if expect_next_start {
                    while h.started.load(Ordering::SeqCst) == prev_started {
                        thread::sleep(Duration::from_micros(50));
                    }
                }
            }
            let holding = h.holding.load(Ordering::SeqCst);
            let started = h.started.load(Ordering::SeqCst);
            let returned = h.returned.load(Ordering::SeqCst);
            let err = h.error.lock().unwrap().clone().unwrap_or_default();
            format!(
                "{{\"holding\":{},\"waiting\":{},\"arrived\":{},\"returned\":{},\"error\":{}}}",
                holding,
                h.arrived.saturating_sub(started),
                h.arrived,
                returned,
                quote(&err)
            )
        }
        "decision.chooseProfile" => {
            let explicit = str_field(req, "explicit");
            let has_provider = bool_field(req, "provider");
            let ambient = str_field(req, "ambient");
            let dflt = str_field(req, "dflt");
            let prov = if has_provider {
                Some(Json::Str("openai".to_string()))
            } else {
                None
            };
            let got = decision_profiles::choose_profile(explicit, prov.as_ref(), ambient, dflt);
            format!("{{\"profile\":{}}}", quote(got))
        }
        "decision.applyDocument" => {
            let Some(request_val) = field(req, "request") else {
                return "{\"ok\":false}".to_string();
            };
            let entries = match field(req, "profiles") {
                Some(Json::Obj(fields)) => fields.clone(),
                _ => Vec::new(),
            };
            let doc = decision_profiles::Document {
                profiles: entries,
                default: str_field(req, "default").to_string(),
            };
            let ambient = str_field(req, "ambient");
            match decision_profiles::apply_document(request_val, &doc, ambient) {
                Ok(sel) => {
                    let req_json = codec::encode(&sel.request).unwrap_or_else(|_| "null".to_string());
                    format!(
                        "{{\"ok\":true,\"profile\":{},\"request\":{}}}",
                        quote(&sel.profile),
                        req_json
                    )
                }
                Err(e) => format!("{{\"ok\":false,\"message\":{}}}", quote(&e.message)),
            }
        }
        "decision.merge" => {
            let (Some(base), Some(over)) = (field(req, "base"), field(req, "over")) else {
                return "{\"ok\":false}".to_string();
            };
            match decision_profiles::merge(base, over) {
                Ok(val) => {
                    let encoded = codec::encode(&val).unwrap_or_else(|_| "null".to_string());
                    let keys: Vec<String> = match &val {
                        Json::Obj(fs) => fs.iter().map(|(k, _)| quote(k)).collect(),
                        _ => Vec::new(),
                    };
                    format!("{{\"ok\":true,\"value\":{},\"keys\":[{}]}}", encoded, keys.join(","))
                }
                Err(e) => format!("{{\"ok\":false,\"message\":{}}}", quote(&e.message)),
            }
        }
        "decision.configureExplicit" => {
            let Some(request_val) = field(req, "request") else {
                return "{\"ok\":false}".to_string();
            };
            let provider = str_field(req, "provider");
            let settings = match decision_config::preset(provider) {
                Ok(s) => s,
                Err(e) => {
                    return format!(
                        "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                        e.code,
                        quote(&e.message)
                    )
                }
            };
            let model_env = str_field(req, "modelEnv");
            let endpoint_env = str_field(req, "endpointEnv");
            let account = str_field(req, "account");
            let explicit = if bool_field(req, "explicit") {
                field(request_val, "provider")
            } else {
                None
            };
            match decision_config::configure_explicit(
                request_val,
                &settings,
                model_env,
                endpoint_env,
                account,
                explicit,
            ) {
                Ok(s) => format!(
                    "{{\"ok\":true,\"provider\":{},\"api\":{},\"endpoint\":{},\"model\":{},\"keyEnv\":{},\"auth\":{},\"allowLocal\":{}}}",
                    quote(&s.provider),
                    quote(&s.api),
                    quote(&s.endpoint),
                    quote(&s.model),
                    quote(&s.key_env),
                    quote(&s.auth),
                    boolean(s.allow_local)
                ),
                Err(e) => format!(
                    "{{\"ok\":false,\"code\":{},\"message\":{}}}",
                    e.code,
                    quote(&e.message)
                ),
            }
        }
        "decision.canonical" => {
            let p = str_field(req, "p");
            format!("{{\"c\":{}}}", quote(decision_config::canonical(p)))
        }
        "decision.account" => {
            let b = jev_policy::Budget {
                remaining: u64_field(req, "remaining").unwrap_or(0),
                evaluations: u64_field(req, "evaluations").unwrap_or(0),
                tokens: u64_field(req, "tokens").unwrap_or(0),
                limit: u64_field(req, "limit").unwrap_or(0),
            };
            let u = match str_field(req, "usage") {
                "known" => decision_core::Usage::Known {
                    input: u64_field(req, "input").unwrap_or(0),
                    output: u64_field(req, "output").unwrap_or(0),
                },
                "unknown" => decision_core::Usage::Unknown,
                _ => decision_core::Usage::Invalid,
            };
            let (next, reason) = decision_core::account(b, u);
            format!(
                "{{\"remaining\":{},\"evaluations\":{},\"tokens\":{},\"limit\":{},\"reason\":{}}}",
                next.remaining,
                next.evaluations,
                next.tokens,
                next.limit,
                quote(reason)
            )
        }
        _ => format!("{{\"ok\":false,\"message\":{}}}", quote("unknown op")),
    }
}

pub fn dispatch(line: &str) -> String {
    match codec::read_bytes_with_limit(line.as_bytes(), 16_777_216) {
        Ok(req) => handle(&req),
        Err(e) => format!(
            "{{\"ok\":false,\"code\":{},\"message\":{}}}",
            e.code,
            quote(&e.message)
        ),
    }
}

#[no_mangle]
pub unsafe extern "C" fn jev_oracle_call(
    ptr: *const u8,
    len: usize,
    out_len: *mut usize,
) -> *mut u8 {
    let slice = std::slice::from_raw_parts(ptr, len);
    let input = std::str::from_utf8(slice).unwrap_or("");
    let reply = dispatch(input);
    let bytes = reply.into_bytes().into_boxed_slice();
    let reply_len = bytes.len();
    let raw = Box::into_raw(bytes) as *mut u8;
    *out_len = reply_len;
    raw
}

#[no_mangle]
pub unsafe extern "C" fn jev_oracle_free(ptr: *mut u8, len: usize) {
    if !ptr.is_null() {
        let slice = std::ptr::slice_from_raw_parts_mut(ptr, len);
        drop(Box::from_raw(slice));
    }
}
