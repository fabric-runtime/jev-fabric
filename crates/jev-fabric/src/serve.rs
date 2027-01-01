//! `serve`: concurrent Protocol 2 JSONL session over stdin and stdout
//! (`src/serve/serve.ts`).

use std::collections::HashMap;
use std::fs::File;
use std::io::{self, Read, Write};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use jev_core::cli as cli_core;
use jev_core::codec::Json;
use jev_core::jobs as jobs_core;
use jev_core::result::{fail, CoreResult, ErrInfo};
use jev_core::serve::{self as core, Defaults, Feeder, FeederEffect, FeederItem, Hub, Op};
use jev_core::time as time_core;

use crate::jev::{self, JevSession};
use crate::jobs;
use crate::monitor;
use crate::proc;
use crate::session::{self, SessionChild};
use crate::spool;
use crate::store;
use crate::time;
use crate::watchdog::Watchdog;

struct Ticket {
    session: Arc<Session>,
    id: Json,
    answered: AtomicBool,
}

impl Ticket {
    fn send(&self, result: CoreResult<String>) {
        if self.answered.swap(true, Ordering::SeqCst) {
            return;
        }
        self.session.println(&core::respond(&self.id, &result));
        let mut g = self.session.state.lock().unwrap_or_else(|e| e.into_inner());
        let _ = g.hub.answer();
        let finish = self.session.try_conclude_locked(&mut g);
        drop(g);
        if let Some(dirs) = finish {
            self.session.finalize(dirs);
        }
    }
}

struct ChildIO {
    id: String,
    input: Option<File>,
    feeder: Feeder<Arc<Ticket>>,
    child: Arc<SessionChild>,
}

struct SessionState {
    hub: Hub,
    children: HashMap<String, ChildIO>,
    watches: Vec<Arc<AtomicBool>>,
    decisions: HashMap<String, (Arc<AtomicBool>, Arc<Ticket>)>,
    concluded_code: Option<i32>,
    ending_message: String,
}

struct Settings {
    timeout: u64,
    self_argv: Vec<String>,
    defaults: Defaults,
    platform: String,
}

struct Session {
    settings: Settings,
    started: Instant,
    jev: JevSession,
    state: Mutex<SessionState>,
    done_cv: Condvar,
    stdout_lock: Mutex<bool>, // true once stdout broke
    watchdog: Watchdog,
}

impl Session {
    fn new(
        settings: Settings,
        client: jev_core::jev_client::Client,
        decision_concurrency: u32,
    ) -> Arc<Self> {
        let mut reaper = settings.self_argv.clone();
        reaper.push("--RTS".to_string());
        reaper.push("__session-reaper".to_string());
        Arc::new(Self {
            settings,
            started: Instant::now(),
            jev: JevSession::with_concurrency(client, decision_concurrency),
            state: Mutex::new(SessionState {
                hub: Hub::new(),
                children: HashMap::new(),
                watches: Vec::new(),
                decisions: HashMap::new(),
                concluded_code: None,
                ending_message: String::new(),
            }),
            done_cv: Condvar::new(),
            stdout_lock: Mutex::new(false),
            watchdog: Watchdog::new(reaper),
        })
    }

    fn println(&self, text: &str) {
        let mut gone = self.stdout_lock.lock().unwrap_or_else(|e| e.into_inner());
        if *gone {
            return;
        }
        let mut buf = Vec::with_capacity(text.len() + 1);
        buf.extend_from_slice(text.as_bytes());
        buf.push(b'\n');
        let mut out = io::stdout().lock();
        if out.write_all(&buf).is_err() || out.flush().is_err() {
            *gone = true;
        }
    }

    fn elapsed_ms(&self) -> u64 {
        self.started.elapsed().as_millis() as u64
    }

    fn scope_remaining(&self) -> u64 {
        let budget = time_core::Budget {
            started: 0,
            duration: self.settings.timeout,
        };
        time_core::remaining(budget, self.elapsed_ms())
    }

    fn remaining(&self) -> u64 {
        self.scope_remaining().min(core::MAX_TIMEOUT)
    }

    fn child_left(&self) -> u64 {
        core::left(time_core::cap(self.scope_remaining(), time_core::JOB_MAX) as u64)
    }

    fn ticket(self: &Arc<Self>, id: Json) -> Arc<Ticket> {
        {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            let _ = g.hub.accept();
        }
        Arc::new(Ticket {
            session: Arc::clone(self),
            id,
            answered: AtomicBool::new(false),
        })
    }

    fn reply(self: &Arc<Self>, id: Json, result: CoreResult<String>) {
        self.ticket(id).send(result);
    }

    fn refuse(self: &Arc<Self>, id: Json, code: i32, msg: impl Into<String>) {
        self.reply(id, fail(code, msg));
    }

    fn spawn_task<F>(self: &Arc<Self>, id: Json, f: F)
    where
        F: FnOnce() -> CoreResult<String> + Send + 'static,
    {
        let ticket = self.ticket(id);
        std::thread::spawn(move || {
            let res = f();
            ticket.send(res);
        });
    }

    fn subprocess(&self, plan: CoreResult<core::Call>) -> CoreResult<String> {
        let call = plan?;
        let raw = proc::capture(
            &call.argv,
            call.input.as_bytes(),
            call.timeout,
            core::CAPTURE_MAX,
            None,
            None,
        )
        .map(|r| (r.code, r.flags, r.stdout, r.stderr));
        core::outcome(raw, call.many)
    }

    fn run_watch(self: &Arc<Self>, job: String, literal: String, timeout: Option<u64>, remaining: u64) -> CoreResult<String> {
        let ms = core::inner(timeout, self.settings.defaults.watch, remaining);
        if ms == 0 {
            return core::expired();
        }
        let cancel = Arc::new(AtomicBool::new(false));
        {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            g.watches.push(Arc::clone(&cancel));
        }
        let cancel_timer = Arc::clone(&cancel);
        let done_flag = Arc::new(AtomicBool::new(false));
        let done_timer = Arc::clone(&done_flag);
        let limit_ms = ms + core::GRACE;
        std::thread::spawn(move || {
            let start = Instant::now();
            while !done_timer.load(Ordering::SeqCst) {
                if start.elapsed().as_millis() as u64 >= limit_ms {
                    cancel_timer.store(true, Ordering::SeqCst);
                    break;
                }
                std::thread::sleep(Duration::from_millis(25));
            }
        });

        let mut lines = Vec::new();
        let res = monitor::watch(&job, &ms.to_string(), &literal, &mut |l| lines.push(l.to_string()), Some(&cancel));
        done_flag.store(true, Ordering::SeqCst);
        {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            g.watches.retain(|w| !Arc::ptr_eq(w, &cancel));
        }
        match res {
            Ok(()) => core::relayed(0, &lines, None, true),
            Err(e) => core::relayed(e.code, &lines, Some(&e.message), true),
        }
    }

    fn run_step(self: &Arc<Self>, op: Op, remaining: u64) -> CoreResult<String> {
        if let Op::Watch {
            job,
            literal,
            timeout,
        } = op
        {
            return self.run_watch(job, literal, timeout, remaining);
        }
        let plan = core::plan(&self.settings.self_argv, &op, self.settings.defaults, remaining);
        self.subprocess(plan)
    }

    fn apply_effects(self: &Arc<Self>, dir: &str, effects: Vec<FeederEffect<Arc<Ticket>>>) {
        let mut to_write: Vec<(Arc<Ticket>, String, Option<File>)> = Vec::new();
        let mut to_respond: Vec<(Arc<Ticket>, CoreResult<String>)> = Vec::new();
        let mut to_close: Vec<File> = Vec::new();

        {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            for fx in effects {
                match fx {
                    FeederEffect::Close => {
                        if let Some(ch) = g.children.get_mut(dir) {
                            if let Some(f) = ch.input.take() {
                                to_close.push(f);
                            }
                        }
                    }
                    FeederEffect::Respond {
                        id,
                        error,
                        closed,
                        bytes,
                    } => {
                        g.hub.fed(dir);
                        let cid = g
                            .children
                            .get(dir)
                            .map(|c| c.id.clone())
                            .unwrap_or_else(|| format!("s-{}", dir));
                        let res = match error {
                            Some(e) => Err(e),
                            None => Ok(jobs_core::write_json(&cid, bytes, closed)),
                        };
                        to_respond.push((id, res));
                    }
                    FeederEffect::Write { id, text } => {
                        let f = g.children.get_mut(dir).and_then(|c| c.input.take());
                        to_write.push((id, text, f));
                    }
                }
            }
        }

        // Drop closed pipes outside the lock.
        drop(to_close);

        // Send responses outside the lock.
        for (ticket, res) in to_respond {
            ticket.send(res);
        }

        // Run pipe writes in a background thread so a slow child never blocks `stop`.
        for (ticket, text, file_opt) in to_write {
            let sess = Arc::clone(self);
            let dir_s = dir.to_string();
            std::thread::spawn(move || {
                let byte_len = text.len();
                let (ok, returned_file) = match file_opt {
                    Some(mut f) => {
                        let res = f.write_all(text.as_bytes()).is_ok();
                        (res, Some(f))
                    }
                    None => (false, None),
                };
                let next_effects = {
                    let mut g = sess.state.lock().unwrap_or_else(|e| e.into_inner());
                    if let Some(ch) = g.children.get_mut(&dir_s) {
                        if ch.input.is_none() {
                            ch.input = returned_file;
                        }
                        ch.feeder.wrote(ticket, ok, byte_len)
                    } else {
                        Vec::new()
                    }
                };
                sess.apply_effects(&dir_s, next_effects);
            });
        }
    }

    fn refresh_finished(&self) {
        let candidates: Vec<String> = {
            let g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            g.hub
                .children
                .iter()
                .filter(|(_, c)| c.live && !c.finished)
                .map(|(d, _)| d.clone())
                .collect()
        };
        let mut done_dirs = Vec::new();
        for dir in candidates {
            if let Ok(r) = store::read_job_file(&dir, "receipt.json", jobs::SPOOL_LIMIT) {
                if !r.is_empty() {
                    done_dirs.push(dir);
                }
            }
        }
        if !done_dirs.is_empty() {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            for dir in done_dirs {
                g.hub.finished(&dir);
            }
        }
    }

    fn handle_spawn(
        self: &Arc<Self>,
        id: Json,
        argv: Vec<String>,
        pipe: bool,
        timeout: Option<u64>,
        label: String,
        cwd: String,
        spool_bytes: u64,
    ) {
        {
            let has_room = self.state.lock().unwrap_or_else(|e| e.into_inner()).hub.room();
            if !has_room {
                self.refresh_finished();
            }
            let has_room2 = self.state.lock().unwrap_or_else(|e| e.into_inner()).hub.room();
            if !has_room2 {
                self.refuse(id, 22, core::TOO_MANY_CHILDREN_MSG);
                return;
            }
        }

        let lifetime = core::child_lifetime(timeout, self.child_left());
        let ticket = self.ticket(id);

        if !cwd.is_empty() && store::directory(&cwd).is_err() {
            ticket.send(fail(2, "cwd must be an existing directory"));
            return;
        }
        let dir = match store::make(jobs::MAX_JOBS) {
            Ok(d) => d,
            Err(e) => {
                ticket.send(Err(e));
                return;
            }
        };

        {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if g.hub.starting(&dir).is_err() {
                drop(g);
                ticket.send(fail(22, core::TOO_MANY_CHILDREN_MSG));
                return;
            }
        }

        let fail_child = |sess: &Arc<Session>, dir: &str, err: ErrInfo, ticket: Arc<Ticket>| {
            let finish = {
                let mut g = sess.state.lock().unwrap_or_else(|e| e.into_inner());
                let _ = g.hub.exited(dir);
                sess.try_conclude_locked(&mut g)
            };
            if let Some(dirs) = finish {
                sess.finalize(dirs);
            }
            ticket.send(Err(err));
        };

        let meta = jobs_core::meta_with_spool(&label, &store::clock_ms(), "session", pipe, spool_bytes);
        if let Err(e) = store::put(&dir, "meta.json", &meta) {
            fail_child(self, &dir, e, ticket);
            return;
        }

        let sess_spawned = Arc::clone(self);
        let dir_spawned = dir.clone();
        let sess_reaped = Arc::clone(self);
        let dir_reaped = dir.clone();
        let sess_ended = Arc::clone(self);
        let dir_ended = dir.clone();

        let hooks = session::Hooks {
            spawned: Box::new(move |pid| {
                {
                    let mut g = sess_spawned.state.lock().unwrap_or_else(|e| e.into_inner());
                    let _ = g.hub.spawned(&dir_spawned);
                }
                sess_spawned.watchdog.add(pid, &dir_spawned);
            }),
            reaped: Box::new(move |pid| {
                {
                    let mut g = sess_reaped.state.lock().unwrap_or_else(|e| e.into_inner());
                    let _ = g.hub.reaped(&dir_reaped);
                }
                sess_reaped.watchdog.remove(pid, &dir_reaped);
            }),
            ended: Box::new(move |_published| {
                let finish = {
                    let mut g = sess_ended.state.lock().unwrap_or_else(|e| e.into_inner());
                    let _ = g.hub.exited(&dir_ended);
                    sess_ended.try_conclude_locked(&mut g)
                };
                if let Some(dirs) = finish {
                    sess_ended.finalize(dirs);
                }
            }),
        };

        let started = session::start(&dir, &meta, &argv, lifetime, &cwd, pipe, hooks);
        match started {
            Err(e) => {
                fail_child(self, &dir, e, ticket);
            }
            Ok(None) => {
                let _ = store::put(&dir, "stop", "stop");
                fail_child(self, &dir, ErrInfo::new(1, core::NOT_STARTED_MSG), ticket);
            }
            Ok(Some(mut supervised)) => {
                let input = supervised.input.take();
                let child = Arc::new(supervised);
                let public_id = format!("s-{}", dir);
                {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    g.children.insert(
                        dir.clone(),
                        ChildIO {
                            id: public_id,
                            input,
                            feeder: Feeder::new(pipe),
                            child,
                        },
                    );
                    g.hub.ready(&dir);
                }
                ticket.send(Ok(jobs_core::running(&dir, &meta)));
            }
        }
    }

    fn handle_session_request(self: &Arc<Self>, id: Json, op: Op, dir: String, remaining: u64) {
        let is_addressed = {
            let g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            g.children.contains_key(&dir) && g.hub.addressed(&dir).is_some()
        };
        if !is_addressed {
            self.refuse(id, 22, core::UNKNOWN_CHILD_MSG);
            return;
        }

        match op {
            Op::Write { text, .. } => {
                let queued = self.state.lock().unwrap_or_else(|e| e.into_inner()).hub.queue(&dir);
                if !queued {
                    self.refuse(id, 1, core::TOO_MANY_PENDING_MSG);
                    return;
                }
                let ticket = self.ticket(id);
                let effects = {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    if let Some(ch) = g.children.get_mut(&dir) {
                        ch.feeder.arrive(FeederItem::Write { id: ticket, text })
                    } else {
                        Vec::new()
                    }
                };
                self.apply_effects(&dir, effects);
            }
            Op::CloseInput { .. } => {
                let queued = self.state.lock().unwrap_or_else(|e| e.into_inner()).hub.queue(&dir);
                if !queued {
                    self.refuse(id, 1, core::TOO_MANY_PENDING_MSG);
                    return;
                }
                let ticket = self.ticket(id);
                let effects = {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    if let Some(ch) = g.children.get_mut(&dir) {
                        ch.feeder.arrive(FeederItem::Close { id: ticket })
                    } else {
                        Vec::new()
                    }
                };
                self.apply_effects(&dir, effects);
            }
            Op::Stop { .. } => {
                let child = {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    if !g.hub.queue(&dir) {
                        drop(g);
                        self.refuse(id, 1, core::TOO_MANY_PENDING_MSG);
                        return;
                    }
                    let c = g.children.get(&dir).map(|c| Arc::clone(&c.child));
                    g.hub.fed(&dir);
                    c
                };
                let Some(child) = child else {
                    self.refuse(id, 22, core::UNKNOWN_CHILD_MSG);
                    return;
                };
                let sess = Arc::clone(self);
                let dir_c = dir.clone();
                self.spawn_task(id, move || {
                    store::put(&dir_c, "stop", "stop")?;
                    child.stop();
                    let plan = core::plan(
                        &sess.settings.self_argv,
                        &Op::Wait {
                            job: dir_c,
                            timeout: Some(3000),
                        },
                        sess.settings.defaults,
                        sess.remaining(),
                    );
                    sess.subprocess(plan)
                });
            }
            Op::Read {
                stream,
                offset,
                max,
                wait,
                base64,
                ..
            } => {
                let wait_ms = core::inner(wait, 0, remaining);
                self.spawn_task(id, move || {
                    spool::read(&dir, &stream, offset, max, wait_ms, base64)
                });
            }
            other => {
                let sess = Arc::clone(self);
                let retargeted = core::retarget(other, dir);
                self.spawn_task(id, move || sess.run_step(retargeted, remaining));
            }
        }
    }

    fn handle_unaddressed(self: &Arc<Self>, id: Json, op: Op, remaining: u64) {
        match op {
            Op::Validate { request } => {
                self.reply(id, core::validated(&request));
            }
            Op::Capabilities => {
                self.reply(
                    id,
                    Ok(cli_core::capabilities(
                        cli_core::VERSION,
                        &self.settings.platform,
                    )),
                );
            }
            Op::Spawn {
                argv,
                pipe,
                timeout,
                label,
                cwd,
                spool_bytes,
            } => {
                self.handle_spawn(id, argv, pipe, timeout, label, cwd, spool_bytes);
            }
            Op::List { sessions: true } => {
                let started = self
                    .state
                    .lock()
                    .unwrap_or_else(|e| e.into_inner())
                    .hub
                    .started();
                let entries = jobs::inspect_all(&started, true);
                self.reply(id, Ok(jobs_core::list_json(&entries, false)));
            }
            Op::Write { job, text } => {
                self.reply(id, spool::queue_write(&job, &text, false));
            }
            Op::CloseInput { job } => {
                self.reply(id, spool::queue_write(&job, "", true));
            }
            Op::Read {
                job,
                stream,
                offset,
                max,
                wait,
                base64,
            } => {
                let wait_ms = core::inner(wait, 0, remaining);
                self.spawn_task(id, move || {
                    spool::read(&job, &stream, offset, max, wait_ms, base64)
                });
            }
            Op::Jev {
                request,
                timeout,
                provider,
                credential,
            } => {
                let sess = Arc::clone(self);
                let key = core::encoded_id(&id);
                let cancel_flag = Arc::new(AtomicBool::new(false));
                let ticket = self.ticket(id);
                {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    g.decisions
                        .insert(key.clone(), (Arc::clone(&cancel_flag), Arc::clone(&ticket)));
                }
                std::thread::spawn(move || {
                    let res = if cancel_flag.load(Ordering::SeqCst) {
                        fail(130, "decision cancelled")
                    } else if sess.remaining() <= core::GRACE {
                        core::expired()
                    } else {
                        match core::validated(&request) {
                            Ok(checked) => {
                                let cap = timeout.unwrap_or(core::MAX_TIMEOUT);
                                sess.jev.evaluate_encoded(
                                    sess.scope_remaining(),
                                    &checked,
                                    cap,
                                    &provider,
                                    &credential,
                                )
                            }
                            Err(e) => Err(e),
                        }
                    };
                    {
                        let mut g = sess.state.lock().unwrap_or_else(|e| e.into_inner());
                        if let Some((stored, _)) = g.decisions.get(&key) {
                            if Arc::ptr_eq(stored, &cancel_flag) {
                                g.decisions.remove(&key);
                            }
                        }
                    }
                    ticket.send(res);
                });
            }
            Op::Decide {
                request,
                timeout,
                credential,
                speculative,
            } => {
                let sess = Arc::clone(self);
                let key = core::encoded_id(&id);
                let cancel_flag = Arc::new(AtomicBool::new(false));
                let ticket = self.ticket(id);
                {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    g.decisions
                        .insert(key.clone(), (Arc::clone(&cancel_flag), Arc::clone(&ticket)));
                }
                std::thread::spawn(move || {
                    let res = if cancel_flag.load(Ordering::SeqCst) {
                        fail(130, "decision cancelled")
                    } else if sess.remaining() <= core::GRACE {
                        core::expired()
                    } else {
                        match jev_core::codec::encode_with_limit(&request, core::LINE_MAX) {
                            Ok(text) => {
                                let cap = timeout.unwrap_or(core::MAX_TIMEOUT);
                                sess.jev.evaluate_decision_encoded_opts(
                                    sess.scope_remaining(),
                                    &text,
                                    &credential,
                                    cap,
                                    speculative,
                                    Some(&cancel_flag),
                                )
                            }
                            Err(e) => Err(e),
                        }
                    };
                    {
                        let mut g = sess.state.lock().unwrap_or_else(|e| e.into_inner());
                        if let Some((stored, _)) = g.decisions.get(&key) {
                            if Arc::ptr_eq(stored, &cancel_flag) {
                                g.decisions.remove(&key);
                            }
                        }
                    }
                    ticket.send(res);
                });
            }
            Op::Cancel { target_id } => {
                let key = core::encoded_id(&target_id);
                let found = {
                    let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
                    g.decisions.remove(&key)
                };
                let cancelled = if let Some((flag, target_ticket)) = found {
                    flag.store(true, Ordering::SeqCst);
                    target_ticket.send(fail(130, "decision cancelled"));
                    true
                } else {
                    false
                };
                let result = format!(
                    "{{\"cancelled\":{},\"targetId\":{}}}",
                    if cancelled { "true" } else { "false" },
                    key
                );
                self.reply(id, Ok(result));
            }
            Op::ValidateDecision { request } => {
                self.reply(id, core::validated_decision(&request));
            }
            Op::DecisionProviders => {
                self.reply(id, jev_core::codec::encode(&jev_core::decision::config::providers()));
            }
            Op::ResolveDecision { request } => {
                let res = match jev_core::codec::encode_with_limit(&request, core::LINE_MAX) {
                    Ok(text) => crate::decision::targets::offline(&text),
                    Err(e) => Err(e),
                };
                self.reply(id, res);
            }
            other => {
                let sess = Arc::clone(self);
                self.spawn_task(id, move || sess.run_step(other, remaining));
            }
        }
    }

    fn handle_line(self: &Arc<Self>, bytes: &[u8]) {
        if bytes.is_empty() {
            return;
        }
        if !self.state.lock().unwrap_or_else(|e| e.into_inner()).hub.serving() {
            return;
        }
        let value = match core::read_line(bytes) {
            Ok(v) => v,
            Err(e) => {
                self.refuse(Json::Null, e.code, e.message);
                return;
            }
        };
        let id = core::id(&value);
        let op = match core::request(&value) {
            Ok(o) => o,
            Err(e) => {
                self.refuse(id, e.code, e.message);
                return;
            }
        };
        let remaining = self.remaining();
        if remaining <= core::GRACE {
            self.refuse(id, core::EXPIRED_CODE, core::EXPIRED_MSG);
            self.begin_end(core::EXPIRED_CODE, core::EXPIRED_MSG);
            return;
        }
        if let Some(target) = core::session_target(&op) {
            let dir = target[2..].to_string();
            self.handle_session_request(id, op, dir, remaining);
        } else {
            self.handle_unaddressed(id, op, remaining);
        }
    }

    fn begin_end(self: &Arc<Self>, code: i32, message: &str) {
        let (started_ending, child_effects, child_handles, finish_dirs) = {
            let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
            if !g.hub.end(code, message) {
                return;
            }
            g.ending_message = message.to_string();
            let mut fx_list = Vec::new();
            let mut handles = Vec::new();
            for (dir, ch) in g.children.iter_mut() {
                fx_list.push((dir.clone(), ch.feeder.end()));
                handles.push((dir.clone(), Arc::clone(&ch.child)));
            }
            let finish = self.try_conclude_locked(&mut g);
            (true, fx_list, handles, finish)
        };

        if !started_ending {
            return;
        }

        for (dir, effects) in child_effects {
            self.apply_effects(&dir, effects);
        }
        for (dir, child) in child_handles {
            let _ = store::put(&dir, "stop", "stop");
            child.stop();
        }

        if let Some(dirs) = finish_dirs {
            self.finalize(dirs);
            return;
        }

        // Force stragglers after 3 seconds.
        let sess = Arc::clone(self);
        std::thread::spawn(move || {
            let deadline = Instant::now() + Duration::from_millis(3000);
            loop {
                {
                    let g = sess.state.lock().unwrap_or_else(|e| e.into_inner());
                    if g.concluded_code.is_some() {
                        return;
                    }
                }
                if Instant::now() >= deadline {
                    proc::cancel_scope();
                    let g = sess.state.lock().unwrap_or_else(|e| e.into_inner());
                    for w in &g.watches {
                        w.store(true, Ordering::SeqCst);
                    }
                    return;
                }
                std::thread::sleep(Duration::from_millis(50));
            }
        });
    }

    fn try_conclude_locked(&self, g: &mut SessionState) -> Option<Vec<String>> {
        if g.hub.concluded || !g.hub.conclude() {
            return None;
        }
        Some(g.hub.started())
    }

    fn finalize(&self, started_dirs: Vec<String>) {
        self.watchdog.close();
        for dir in started_dirs {
            let _ = store::remove_job(&dir);
        }
        let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
        let code = g.hub.ending.as_ref().map(|e| e.code).unwrap_or(0);
        g.concluded_code = Some(code);
        self.done_cv.notify_all();
    }

    fn wait_finished(&self) -> (i32, String) {
        let mut g = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while g.concluded_code.is_none() {
            g = self.done_cv.wait(g).unwrap_or_else(|e| e.into_inner());
        }
        (g.concluded_code.unwrap_or(0), g.ending_message.clone())
    }
}

fn read_stdin(session: Arc<Session>) {
    let mut f = core::Framer::new();
    let mut reads = 0usize;
    let mut buf = vec![0u8; core::READ_CHUNK];
    let mut stdin = io::stdin();

    loop {
        if session
            .state
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .concluded_code
            .is_some()
        {
            return;
        }
        match stdin.read(&mut buf) {
            Ok(0) => {
                for l in core::last(&f) {
                    session.handle_line(&l);
                }
                session.begin_end(0, "");
                return;
            }
            Ok(n) => {
                reads += 1;
                if reads > core::READS_MAX {
                    session.begin_end(1, "serve read limit reached; start a new session");
                    return;
                }
                let (lines, next_f) = core::frame(f, &buf[..n]);
                f = next_f;
                for l in lines {
                    session.handle_line(&l);
                }
                if core::overflowed(&f) {
                    let msg = "request line exceeds 16 MiB";
                    session.println(&core::respond(&Json::Null, &fail(2, msg)));
                    session.begin_end(2, msg);
                    return;
                }
            }
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(_) => {
                session.begin_end(1, "serve could not read its input");
                return;
            }
        }
    }
}

fn fatal(e: &ErrInfo) -> i32 {
    let _ = io::stderr().write_all(format!("{}\n", e.message).as_bytes());
    e.code
}

pub fn serve(timeout: u64, args: &[String]) -> i32 {
    let (decision_concurrency, calls, tokens) = match core::serve_options(args) {
        Ok(b) => b,
        Err(e) => return fatal(&e),
    };
    let client = match jev::connect(calls as u64, tokens as u64) {
        Ok(c) => c,
        Err(e) => return fatal(&e),
    };
    let work = match time::work() {
        Ok(v) => v,
        Err(e) => return fatal(&e),
    };
    let wait = match time::wait() {
        Ok(v) => v,
        Err(e) => return fatal(&e),
    };
    let watch = match time::watch() {
        Ok(v) => v,
        Err(e) => return fatal(&e),
    };
    if !proc::stdin_available() {
        return fatal(&ErrInfo::new(1, "serve requires readable stdin"));
    }
    let self_path = match store::self_path() {
        Ok(p) => p,
        Err(e) => return fatal(&e),
    };

    proc::install_signal_scope();
    let platform = crate::cli::platform();
    let session = Session::new(
        Settings {
            timeout,
            self_argv: vec![self_path],
            defaults: Defaults { work, wait, watch },
            platform: platform.clone(),
        },
        client,
        decision_concurrency,
    );
    session.println(&core::banner_with_concurrency(
        cli_core::VERSION,
        &platform,
        timeout,
        calls,
        tokens,
        decision_concurrency,
    ));

    let reader_session = Arc::clone(&session);
    std::thread::spawn(move || read_stdin(reader_session));

    let (code, message) = session.wait_finished();
    if code != 0 && !message.is_empty() {
        let _ = io::stderr().write_all(format!("{}\n", message).as_bytes());
    }
    code
}

pub fn serve_main(args: &[String]) -> i32 {
    let ms = match core::deadline(args.first().map(String::as_str)) {
        Ok(v) => v,
        Err(e) => return fatal(&e),
    };
    serve(ms, &args[1..])
}
