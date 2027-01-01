//! Legacy Jev client, credentials, bounded input reading, HTTPS transport
//! dispatch (`auto`/`pooled`/`exec`), and serialized `serve` session
//! (`src/jev/{credentials,http,jev,session,input,cli}.ts`).

use std::sync::atomic::AtomicBool;
use std::sync::{Condvar, Mutex};
use std::time::{Duration, Instant};

use jev_core::codec::{self, Json};
use jev_core::decision::decision_core::Usage;
use jev_core::jev_client::{self as policy, Client, EvalStep, Settings};
use jev_core::jev_core::{Budget, ConcurrentBudget};
use jev_core::jev_http::{self as http_policy, Transport};
use jev_core::result::{fail, CoreResult, ErrInfo};
use jev_core::text::{cp_length, trim};
use jev_core::time as time_core;
use jev_core::wire;

#[cfg(feature = "http")]
use crate::http::HttpClient;
use crate::proc;

pub const MAX_TIMEOUT: u64 = 3_600_000;
pub const JEV_TIMEOUT_DEFAULT: u64 = 30_000;
pub const COMMAND_TIMEOUT_MS: u64 = 5_000;
pub const CRED_OUTPUT_LIMIT: usize = 16_384;
pub const READ_LIMIT: usize = 1_048_577;

fn env_var(name: &str) -> String {
    std::env::var(name).unwrap_or_default()
}

// ---- Bounded UTF-8 input files (`src/jev/input.ts`) -------------------------

#[cfg(unix)]
pub fn read_input_limit(path: &str, limit: usize) -> CoreResult<String> {
    let argv = vec!["/bin/cat".to_string(), "--".to_string(), path.to_string()];
    let raw = match proc::capture(&argv, b"", 5_000, limit, None, None) {
        Ok(r) => r,
        Err(_) => return fail(1, "Unable to read input file"),
    };
    if raw.code != 0 || raw.flags != 0 {
        return fail(1, "Unable to read bounded UTF-8 input file");
    }
    codec::decode_utf8_with_limit(&raw.stdout, limit)
}

#[cfg(windows)]
pub fn read_input_limit(path: &str, limit: usize) -> CoreResult<String> {
    use std::fs::File;
    use std::io::Read;
    let f = File::open(path).map_err(|_| jev_core::result::ErrInfo::new(1, "Unable to read bounded UTF-8 input file"))?;
    let mut buf = Vec::new();
    let mut reader = f.take((limit + 1) as u64);
    if reader.read_to_end(&mut buf).is_err() || buf.len() > limit {
        return fail(1, "Unable to read bounded UTF-8 input file");
    }
    codec::decode_utf8_with_limit(&buf, limit)
}

pub fn read_input(path: &str) -> CoreResult<String> {
    read_input_limit(path, READ_LIMIT)
}

// ---- Credentials (`src/jev/credentials.ts`) ---------------------------------

pub fn resolve_credential(key: &str, command: &str, timeout: u64) -> CoreResult<String> {
    if !trim(key).is_empty() {
        return http_policy::check_credential(key);
    }
    if command.is_empty() {
        return fail(1, "Missing provider key or JEV_CREDENTIAL_COMMAND");
    }
    let argv = http_policy::cred_command(command)?;
    let raw = proc::capture(
        &argv,
        b"",
        timeout.min(COMMAND_TIMEOUT_MS),
        CRED_OUTPUT_LIMIT,
        None,
        None,
    );
    match raw {
        Ok(r) => http_policy::cred_captured(Ok((r.code, r.flags, &r.stdout))),
        Err(e) => http_policy::cred_captured(Err(e)),
    }
}

// ---- HTTPS POST (`src/jev/http.ts`) -----------------------------------------

fn post_exec(url: &str, key: &str, body: &str, timeout_ms: u64) -> CoreResult<Vec<u8>> {
    let plan = http_policy::request(url, key, body, timeout_ms)?;
    let argv: Vec<String> = http_policy::ARGV.iter().map(|s| s.to_string()).collect();
    let raw = proc::capture(
        &argv,
        plan.config.as_bytes(),
        plan.timeout,
        http_policy::CAPTURE_LIMIT,
        None,
        None,
    )
    .map(|r| (r.code, r.flags, r.stdout));
    http_policy::captured(raw)
}

#[cfg(feature = "http")]
fn post_pooled(
    url: &str,
    key: &str,
    body: &str,
    timeout_ms: u64,
    cached_client: Option<&HttpClient>,
) -> Result<(u16, Vec<u8>), bool> {
    let ca = std::env::var("CURL_CA_BUNDLE").ok();
    let owned;
    let client = match cached_client {
        Some(c) if c.matches_ca_bundle(ca.as_deref()) => c,
        _ => {
            owned = HttpClient::new(ca.as_deref()).map_err(|_| false)?;
            &owned
        }
    };
    let auth = format!("Bearer {}", key);
    let headers = [
        ("Content-Type", "application/json"),
        ("Accept-Encoding", "identity"),
        ("Authorization", auth.as_str()),
    ];
    client
        .post_bounded(url, &headers, body, timeout_ms, http_policy::BODY_LIMIT)
        .map_err(|_| false)
}

#[cfg(not(feature = "http"))]
fn post_pooled(
    _url: &str,
    _key: &str,
    _body: &str,
    _timeout_ms: u64,
    _cached_client: Option<&()>,
) -> Result<(u16, Vec<u8>), bool> {
    Err(true)
}

pub fn post_https(
    url: &str,
    key: &str,
    body: &str,
    timeout_ms: u64,
    #[cfg(feature = "http")] cached_client: Option<&HttpClient>,
) -> CoreResult<Vec<u8>> {
    let mode = http_policy::transport(&env_var("JEV_FABRIC_HTTP"))?;
    if mode == Transport::Exec || !http_policy::valid(url, key, body, timeout_ms) {
        return post_exec(url, key, body, timeout_ms);
    }
    #[cfg(feature = "http")]
    let res = post_pooled(url, key, body, timeout_ms, cached_client);
    #[cfg(not(feature = "http"))]
    let res = post_pooled(url, key, body, timeout_ms, None);
    match res {
        Ok((code, bytes)) => http_policy::pooled_status(code, bytes),
        Err(false) => http_policy::transport_failed(),
        Err(true) => {
            if mode == Transport::Auto {
                post_exec(url, key, body, timeout_ms)
            } else {
                http_policy::unavailable()
            }
        }
    }
}

// ---- Client creation & evaluation (`src/jev/jev.ts`) ------------------------

pub fn jev_timeout() -> CoreResult<u64> {
    let raw = env_var("JEV_FABRIC_JEV_TIMEOUT_MS");
    time_core::config(&raw, JEV_TIMEOUT_DEFAULT, MAX_TIMEOUT)
}

fn settings_valid(timeout: u64, model: &str) -> bool {
    (1..=MAX_TIMEOUT).contains(&timeout) && cp_length(model) <= 128
}

pub fn from_env(timeout_ms: u64, max_evaluations: u64, max_tokens: u64) -> CoreResult<Client> {
    let r = policy::route(&env_var("JEV_PROVIDER"))?;
    let override_model = env_var("JEV_MODEL");
    let command = env_var("JEV_CREDENTIAL_COMMAND");
    let key = env_var(r.key_env);
    let model = policy::pick_model(&override_model, r.model).to_string();
    let valid = settings_valid(timeout_ms, &model);
    policy::make(
        Settings {
            endpoint: r.endpoint.to_string(),
            model,
            command,
            timeout: timeout_ms,
        },
        key,
        max_evaluations,
        max_tokens,
        valid,
    )
}

pub fn connect(max_evaluations: u64, max_tokens: u64) -> CoreResult<Client> {
    let ms = jev_timeout()?;
    from_env(ms, max_evaluations, max_tokens)
}

pub fn evaluate(
    c: Client,
    request_json: &str,
    #[cfg(feature = "http")] cached_client: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    let origin = Instant::now();
    let mut step = policy::start_evaluation(c, request_json);
    loop {
        step = match step {
            EvalStep::NeedStartNow(w) => w.resume(origin.elapsed().as_millis() as u64),
            EvalStep::NeedCredential {
                walk,
                key,
                command,
                timeout,
            } => walk.resume(resolve_credential(&key, &command, timeout)),
            EvalStep::NeedPostNow(w) => w.resume(origin.elapsed().as_millis() as u64),
            EvalStep::NeedPost {
                walk,
                url,
                key,
                body,
                timeout_ms,
            } => {
                #[cfg(feature = "http")]
                let res = post_https(&url, &key, &body, timeout_ms, cached_client);
                #[cfg(not(feature = "http"))]
                let res = post_https(&url, &key, &body, timeout_ms);
                walk.resume(res)
            }
            EvalStep::Done(next, res) => return (next, res),
        };
    }
}

pub fn evaluate_within(
    c: Client,
    request_json: &str,
    ms: u64,
    #[cfg(feature = "http")] cached_client: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    if ms == 0 {
        return (c, fail(124, "scope deadline expired before Jev evaluation"));
    }
    let orig_settings = c.settings.clone();
    let mut lowered = c.settings;
    lowered.timeout = ms;
    let lowered_client = Client {
        settings: lowered,
        budget: c.budget,
        key: c.key,
    };
    #[cfg(feature = "http")]
    let (after, res) = evaluate(lowered_client, request_json, cached_client);
    #[cfg(not(feature = "http"))]
    let (after, res) = evaluate(lowered_client, request_json);
    (
        Client {
            settings: orig_settings,
            budget: after.budget,
            key: after.key,
        },
        res,
    )
}

pub fn evaluate_for(
    scope_remaining: u64,
    c: Client,
    request_json: &str,
    cap: u64,
    #[cfg(feature = "http")] cached_client: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    if !(1..=MAX_TIMEOUT).contains(&cap) {
        return (c, fail(2, "timeout must be an integer within the operation limit"));
    }
    let ms = scope_remaining.min(cap).min(c.settings.timeout);
    #[cfg(feature = "http")]
    {
        evaluate_within(c, request_json, ms, cached_client)
    }
    #[cfg(not(feature = "http"))]
    {
        evaluate_within(c, request_json, ms)
    }
}

pub fn evaluate_request(
    scope_remaining: u64,
    c: Client,
    request_json: &str,
    cap: u64,
    provider: &str,
    credential: &str,
    #[cfg(feature = "http")] cached_client: Option<&HttpClient>,
) -> (Client, CoreResult<Json>) {
    if provider.is_empty() && credential.is_empty() {
        #[cfg(feature = "http")]
        return evaluate_for(scope_remaining, c, request_json, cap, cached_client);
        #[cfg(not(feature = "http"))]
        return evaluate_for(scope_remaining, c, request_json, cap);
    }
    let orig_settings = c.settings.clone();
    let orig_key = c.key.clone();
    if provider.is_empty() {
        let borrowed = Client {
            settings: c.settings,
            budget: c.budget,
            key: credential.to_string(),
        };
        #[cfg(feature = "http")]
        let (after, res) = evaluate_for(scope_remaining, borrowed, request_json, cap, cached_client);
        #[cfg(not(feature = "http"))]
        let (after, res) = evaluate_for(scope_remaining, borrowed, request_json, cap);
        return (
            Client {
                settings: orig_settings,
                budget: after.budget,
                key: orig_key,
            },
            res,
        );
    }
    let r = match policy::route(provider) {
        Ok(r) => r,
        Err(e) => return (c, Err(e)),
    };
    let model = policy::pick_model(&env_var("JEV_MODEL"), r.model).to_string();
    let provider_key = env_var(r.key_env);
    let chosen = Settings {
        endpoint: r.endpoint.to_string(),
        model,
        command: c.settings.command,
        timeout: c.settings.timeout,
    };
    let borrowed = Client {
        settings: chosen,
        budget: c.budget,
        key: if credential.is_empty() {
            provider_key
        } else {
            credential.to_string()
        },
    };
    #[cfg(feature = "http")]
    let (after, res) = evaluate_for(scope_remaining, borrowed, request_json, cap, cached_client);
    #[cfg(not(feature = "http"))]
    let (after, res) = evaluate_for(scope_remaining, borrowed, request_json, cap);
    (
        Client {
            settings: orig_settings,
            budget: after.budget,
            key: orig_key,
        },
        res,
    )
}

// ---- Session client (`src/jev/session.ts`, serialized N=1 or concurrent N>1) --

struct SessionInner {
    client: Client,
    state: ConcurrentBudget,
}

pub struct JevSession {
    concurrency: u32,
    inner: Mutex<SessionInner>,
    slot_cv: Condvar,
    cred_lock: Mutex<()>,
    #[cfg(feature = "http")]
    http: Option<HttpClient>,
}

struct SlotGuard<'a> {
    session: &'a JevSession,
}

impl Drop for SlotGuard<'_> {
    fn drop(&mut self) {
        let mut g = self.session.inner.lock().unwrap_or_else(|e| e.into_inner());
        g.state.release_slot();
        self.session.slot_cv.notify_one();
    }
}

impl crate::decision::decision::DecisionBudgetSink for JevSession {
    fn try_reserve(&self) -> Option<Budget> {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let next = g.state.try_reserve()?;
        g.client.budget = g.state.budget;
        Some(next)
    }

    fn abort_before_dispatch(&self) {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        g.state.abort_before_dispatch();
        g.client.budget = g.state.budget;
    }

    fn account(&self, usage: Usage) -> (Budget, &'static str) {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let res = g.state.account_decision(usage);
        g.client.budget = g.state.budget;
        res
    }

    fn account_speculative(&self, usage: Usage) -> (Budget, &'static str) {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let res = g.state.account_decision_speculative(usage);
        g.client.budget = g.state.budget;
        res
    }

    fn stop_budget(&self) -> Budget {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let b = g.state.stop_budget();
        g.client.budget = b;
        b
    }
}

impl JevSession {
    pub fn new(client: Client) -> Self {
        Self::with_concurrency(client, 1)
    }

    pub fn with_concurrency(client: Client, concurrency: u32) -> Self {
        let concurrency = concurrency.clamp(1, jev_core::cli::DECISION_CONCURRENCY_MAX);
        let state = ConcurrentBudget::new(concurrency, client.budget);
        #[cfg(feature = "http")]
        let http = HttpClient::new_with_pool(
            std::env::var("CURL_CA_BUNDLE").ok().as_deref(),
            concurrency as usize,
        )
        .ok();
        Self {
            concurrency,
            inner: Mutex::new(SessionInner { client, state }),
            slot_cv: Condvar::new(),
            cred_lock: Mutex::new(()),
            #[cfg(feature = "http")]
            http,
        }
    }

    pub fn concurrency(&self) -> u32 {
        self.concurrency
    }

    pub fn state_snapshot(&self) -> ConcurrentBudget {
        self.inner.lock().unwrap_or_else(|e| e.into_inner()).state
    }

    fn acquire_slot(&self, started: Instant, timeout_ms: u64) -> Option<SlotGuard<'_>> {
        let deadline = started + Duration::from_millis(timeout_ms);
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        while !g.state.try_acquire_slot() {
            let now = Instant::now();
            if now >= deadline {
                return None;
            }
            let wait_for = deadline.saturating_duration_since(now);
            let (next_g, _) = self
                .slot_cv
                .wait_timeout(g, wait_for)
                .unwrap_or_else(|e| e.into_inner());
            g = next_g;
        }
        Some(SlotGuard { session: self })
    }

    pub fn use_client<T>(&self, f: impl FnOnce(Client) -> (Client, T)) -> T {
        let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
        let taken = g.client.clone();
        let (next, out) = f(taken);
        g.state.budget = next.budget;
        g.client = next;
        out
    }

    pub fn evaluate_encoded(
        &self,
        scope_remaining: u64,
        request_json: &str,
        cap: u64,
        provider: &str,
        credential: &str,
    ) -> CoreResult<String> {
        if self.concurrency == 1 {
            return self.use_client(|client| {
                #[cfg(feature = "http")]
                let (next, res) = evaluate_request(
                    scope_remaining,
                    client,
                    request_json,
                    cap,
                    provider,
                    credential,
                    self.http.as_ref(),
                );
                #[cfg(not(feature = "http"))]
                let (next, res) = evaluate_request(
                    scope_remaining,
                    client,
                    request_json,
                    cap,
                    provider,
                    credential,
                );
                let encoded = match res {
                    Ok(v) => codec::encode(&v),
                    Err(e) => Err(e),
                };
                (next, encoded)
            });
        }

        if !(1..=MAX_TIMEOUT).contains(&cap) {
            return fail(2, "timeout must be an integer within the operation limit");
        }
        let base_settings = self
            .inner
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .client
            .settings
            .clone();
        let ms = scope_remaining.min(cap).min(base_settings.timeout);
        if ms == 0 {
            return fail(124, "scope deadline expired before Jev evaluation");
        }

        let (endpoint, model, provider_key_env) = if provider.is_empty() {
            (base_settings.endpoint.clone(), base_settings.model.clone(), None)
        } else {
            let r = policy::route(provider)?;
            (
                r.endpoint.to_string(),
                policy::pick_model(&env_var("JEV_MODEL"), r.model).to_string(),
                Some(r.key_env),
            )
        };

        let request = match wire::request(request_json) {
            Ok(r) => r,
            Err(_) => return fail(1, "Invalid Jev request"),
        };
        let body = match wire::body(&request, &model) {
            Ok(b) => b,
            Err(_) => return fail(1, "Invalid Jev request model"),
        };

        let started = Instant::now();
        let Some(_slot) = self.acquire_slot(started, ms) else {
            return fail(1, "Jev request timed out before dispatch");
        };

        {
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            if g.state.try_reserve().is_none() {
                return fail(1, "Jev budget exhausted");
            }
            g.client.budget = g.state.budget;
        }

        let elapsed = started.elapsed().as_millis() as u64;
        if elapsed >= ms {
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            g.state.abort_before_dispatch();
            g.client.budget = g.state.budget;
            return fail(1, "Jev request timed out before dispatch");
        }
        let cred_left = ms - elapsed;

        let resolved = if !credential.is_empty() {
            http_policy::check_credential(credential)
        } else if let Some(key_env) = provider_key_env {
            resolve_credential(&env_var(key_env), &base_settings.command, cred_left)
        } else {
            let _cred_guard = self.cred_lock.lock().unwrap_or_else(|e| e.into_inner());
            let current_key = self
                .inner
                .lock()
                .unwrap_or_else(|e| e.into_inner())
                .client
                .key
                .clone();
            let left = ms.saturating_sub(started.elapsed().as_millis() as u64);
            let res = resolve_credential(&current_key, &base_settings.command, left);
            if let Ok(ref valid_key) = res {
                let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
                g.client.key = valid_key.clone();
            }
            res
        };
        let resolved_key = match resolved {
            Ok(k) => k,
            Err(e) => {
                let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
                g.state.abort_before_dispatch();
                g.client.budget = g.state.budget;
                return Err(e);
            }
        };

        let elapsed2 = started.elapsed().as_millis() as u64;
        if elapsed2 >= ms {
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            g.state.abort_before_dispatch();
            g.client.budget = g.state.budget;
            return fail(1, "Jev request timed out before dispatch");
        }
        let post_timeout = ms - elapsed2;

        #[cfg(feature = "http")]
        let raw = post_https(&endpoint, &resolved_key, &body, post_timeout, self.http.as_ref());
        #[cfg(not(feature = "http"))]
        let raw = post_https(&endpoint, &resolved_key, &body, post_timeout);

        let bytes = raw?;
        let text = codec::decode_utf8(&bytes)
            .map_err(|_| ErrInfo::new(1, "Invalid UTF-8 Jev response"))?;
        let reply = wire::reply(&text, &request)
            .map_err(|_| ErrInfo::new(1, "Invalid typed Jev response"))?;
        let (input, output) =
            wire::reply_usage(&reply).map_err(|_| ErrInfo::new(1, "Invalid Jev usage"))?;

        {
            let mut g = self.inner.lock().unwrap_or_else(|e| e.into_inner());
            let res = g.state.account_jev(input, output);
            g.client.budget = g.state.budget;
            res?;
        }
        codec::encode(&reply.value)
    }

    pub fn evaluate_decision_encoded(
        &self,
        scope_remaining: u64,
        request_json: &str,
        credential: &str,
        cap: u64,
    ) -> CoreResult<String> {
        self.evaluate_decision_encoded_opts(scope_remaining, request_json, credential, cap, false, None)
    }

    pub fn evaluate_decision_encoded_opts(
        &self,
        scope_remaining: u64,
        request_json: &str,
        credential: &str,
        cap: u64,
        speculative: bool,
        cancelled: Option<&AtomicBool>,
    ) -> CoreResult<String> {
        let settings_timeout = self
            .inner
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .client
            .settings
            .timeout;
        let bounded = cap.min(settings_timeout);
        if !(1..=3_600_000).contains(&bounded) {
            return fail(2, "timeout must be an integer within the operation limit");
        }
        let ms = scope_remaining.min(bounded);
        if ms == 0 {
            return fail(124, "scope deadline expired before decision");
        }

        let started = Instant::now();
        let prepared = crate::decision::targets::resolve(request_json)?;
        let Some(_slot) = self.acquire_slot(started, ms) else {
            return fail(124, "decision deadline expired before credentials");
        };

        #[cfg(feature = "http")]
        {
            crate::decision::decision::evaluate_prepared_concurrent_opts(
                started,
                ms,
                &prepared,
                credential,
                self,
                speculative,
                cancelled,
                self.http.as_ref(),
            )
        }
        #[cfg(not(feature = "http"))]
        {
            crate::decision::decision::evaluate_prepared_concurrent_opts(
                started,
                ms,
                &prepared,
                credential,
                self,
                speculative,
                cancelled,
            )
        }
    }
}

// ---- CLI entry points (`src/jev/cli.ts`) ------------------------------------

pub fn jev_file(timeout: &str, path: &str, tokens: Option<&str>) -> CoreResult<String> {
    let ms = time_core::read_u32(timeout);
    let limit = match tokens {
        None => Some(100_000),
        Some(raw) => time_core::read_u32(raw),
    };
    let (Some(ms), Some(limit)) = (ms, limit) else {
        return fail(2, "Jev timeout and token limit must be integers");
    };
    let request = read_input(path)?;
    let client = from_env(ms as u64, 1, limit as u64)?;
    #[cfg(feature = "http")]
    let http = HttpClient::new(std::env::var("CURL_CA_BUNDLE").ok().as_deref()).ok();
    #[cfg(feature = "http")]
    let (_, res) = evaluate(client, &request, http.as_ref());
    #[cfg(not(feature = "http"))]
    let (_, res) = evaluate(client, &request);
    let value = res?;
    codec::encode(&value)
}

pub fn validate_file(path: &str) -> CoreResult<String> {
    let text = read_input(path)?;
    let value = wire::request(&text)?;
    codec::encode(&value)
}
