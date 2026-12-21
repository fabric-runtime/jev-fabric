//! llama.cpp chat readout driver (`src/decision/local.ts`).

use std::time::Instant;

use jev_core::codec::{self, field, Json};
use jev_core::decision::{local_core as core, w};
use jev_core::result::{fail, CoreResult};
use jev_core::spool::base64_encode;

#[cfg(feature = "http")]
use crate::http::HttpClient;

use super::{http, math};

struct Bag {
    left: usize,
    raw: Vec<Json>,
    input: Option<u64>,
    output: Option<u64>,
    had: bool,
    pending: bool,
}

struct Context {
    root: String,
    key: String,
    model: String,
    started: Instant,
    timeout: u64,
    allow_local: bool,
    temperature: String,
    prefix: String,
}

fn remaining(ctx: &Context) -> CoreResult<u64> {
    let elapsed = ctx.started.elapsed().as_millis() as u64;
    if elapsed >= ctx.timeout {
        return fail(22, "local evaluation deadline expired");
    }
    Ok(ctx.timeout - elapsed)
}

fn retain(
    bag: &mut Bag,
    path: &str,
    depth: Json,
    body: Json,
    text: &str,
    status: u16,
) -> CoreResult<()> {
    let entry = Json::Obj(vec![
        ("path".to_string(), Json::Str(path.to_string())),
        ("n_probs".to_string(), depth),
        ("httpStatus".to_string(), Json::Num(status.to_string())),
        ("body".to_string(), body),
        ("text".to_string(), Json::Str(text.to_string())),
    ]);
    let cost: Option<usize> = (|| {
        let serialized = codec::encode_profile(&entry, core::LIMIT, 400_000).ok()?;
        let charged = codec::encode_profile(
            &Json::Obj(vec![
                ("raw".to_string(), entry.clone()),
                ("rawJson".to_string(), Json::Str(serialized)),
            ]),
            core::LIMIT,
            400_000,
        )
        .ok()?;
        let mut preview = Vec::with_capacity(bag.raw.len() + 1);
        preview.push(entry.clone());
        preview.extend(bag.raw.iter().cloned());
        codec::encode_profile(&Json::Arr(preview), core::LIMIT, 400_000).ok()?;
        let bytes = charged.len();
        if bytes <= bag.left {
            Some(bag.left - bytes)
        } else {
            None
        }
    })();
    let Some(next_left) = cost else {
        return fail(
            22,
            "local raw retention byte/work limit; current response not retained",
        );
    };
    bag.left = next_left;
    bag.raw.insert(0, entry);
    Ok(())
}

fn captured_count(value: Option<&Json>) -> Option<u64> {
    w::scalar(value?, 0, w::NAT_MAX).ok()
}

fn add_count(a: Option<u64>, b: Option<u64>) -> Option<u64> {
    let (a, b) = (a?, b?);
    if b <= w::NAT_MAX.saturating_sub(a) {
        Some(a + b)
    } else {
        None
    }
}

fn account(bag: &mut Bag, completion: bool, value: &Json) {
    if !completion {
        return;
    }
    bag.input = add_count(bag.input, captured_count(field(value, "tokens_evaluated")));
    bag.output = add_count(bag.output, captured_count(field(value, "tokens_predicted")));
    bag.had = true;
    bag.pending = false;
}

fn readout(text: &str, large: bool) -> CoreResult<Json> {
    if large {
        codec::read_profile(text, core::LIMIT, 524_288)
    } else {
        codec::read_with_limit(text, core::LIMIT)
    }
}

fn post(
    bag: &mut Bag,
    ctx: &Context,
    path: &str,
    body: &Json,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Json> {
    let encoded = codec::encode_with_limit(body, core::LIMIT)?;
    let ms = remaining(ctx)?;
    let completion = path == "/completion";
    if completion {
        bag.pending = true;
    }
    let url = format!("{}{}", ctx.root, path);
    #[cfg(feature = "http")]
    let exchange = http::exchange(&url, &ctx.key, &encoded, ms, ctx.allow_local, "bearer", cached)?;
    #[cfg(not(feature = "http"))]
    let exchange = http::exchange(&url, &ctx.key, &encoded, ms, ctx.allow_local, "bearer")?;

    let depth = field(body, "n_probs").cloned().unwrap_or(Json::Null);
    let decoded = codec::decode_utf8_with_limit(&exchange.bytes, core::LIMIT);
    let text = match decoded {
        Ok(t) => t,
        Err(e) => {
            retain(
                bag,
                path,
                depth,
                Json::Obj(vec![
                    ("encoding".to_string(), Json::Str("base64".to_string())),
                    ("data".to_string(), Json::Str(base64_encode(&exchange.bytes))),
                ]),
                "",
                exchange.status,
            )?;
            return Err(e);
        }
    };
    let parsed = match readout(&text, completion) {
        Ok(v) => v,
        Err(e) => {
            retain(bag, path, depth, Json::Null, &text, exchange.status)?;
            return Err(e);
        }
    };
    account(bag, completion, &parsed);
    retain(bag, path, depth, parsed.clone(), &text, exchange.status)?;
    if !(200..300).contains(&exchange.status) {
        return fail(
            exchange.status as i32,
            format!("local decision HTTP status {}", exchange.status),
        );
    }
    remaining(ctx)?;
    Ok(parsed)
}

fn tokenize(
    bag: &mut Bag,
    ctx: &Context,
    content: &str,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Vec<String>> {
    let req = Json::Obj(vec![
        ("model".to_string(), Json::Str(ctx.model.clone())),
        ("content".to_string(), Json::Str(content.to_string())),
        ("add_special".to_string(), Json::Bool(false)),
        ("parse_special".to_string(), Json::Bool(false)),
    ]);
    #[cfg(feature = "http")]
    let value = post(bag, ctx, "/tokenize", &req, cached)?;
    #[cfg(not(feature = "http"))]
    let value = post(bag, ctx, "/tokenize", &req)?;
    let arr = w::array(w::need(&value, "tokens")?)?;
    let mut out = Vec::with_capacity(arr.len());
    for v in arr {
        out.push(core::token_value(v)?);
    }
    Ok(out)
}

fn label_tokens(
    bag: &mut Bag,
    ctx: &Context,
    labels: &[core::Label],
    newline: &[String],
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Vec<String>> {
    let mut seen = Vec::with_capacity(labels.len());
    for label in labels {
        let with_nl = format!("\n{}", label.token);
        #[cfg(feature = "http")]
        let tokens = tokenize(bag, ctx, &with_nl, cached)?;
        #[cfg(not(feature = "http"))]
        let tokens = tokenize(bag, ctx, &with_nl)?;
        let id = match core::prefixed_id(newline, &tokens) {
            Some(i) => i,
            None => {
                #[cfg(feature = "http")]
                let alone = tokenize(bag, ctx, &label.token, cached)?;
                #[cfg(not(feature = "http"))]
                let alone = tokenize(bag, ctx, &label.token)?;
                if alone.len() != 1 {
                    return fail(22, "local answer label is not a single token");
                }
                alone[0].clone()
            }
        };
        if seen.contains(&id) {
            return fail(22, "local answer labels share a token");
        }
        seen.push(id);
    }
    Ok(seen)
}

fn render_prompt(
    bag: &mut Bag,
    ctx: &Context,
    task: &str,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<String> {
    let req = Json::Obj(vec![
        ("model".to_string(), Json::Str(ctx.model.clone())),
        (
            "messages".to_string(),
            Json::Arr(vec![
                Json::Obj(vec![
                    ("role".to_string(), Json::Str("system".to_string())),
                    ("content".to_string(), Json::Str(core::SYSTEM.to_string())),
                ]),
                Json::Obj(vec![
                    ("role".to_string(), Json::Str("user".to_string())),
                    (
                        "content".to_string(),
                        Json::Str(format!("{}{}", ctx.prefix, task)),
                    ),
                ]),
            ]),
        ),
        (
            "chat_template_kwargs".to_string(),
            Json::Obj(vec![("enable_thinking".to_string(), Json::Bool(false))]),
        ),
    ]);
    #[cfg(feature = "http")]
    let value = post(bag, ctx, "/apply-template", &req, cached)?;
    #[cfg(not(feature = "http"))]
    let value = post(bag, ctx, "/apply-template", &req)?;
    Ok(core::close_think(w::string(w::need(&value, "prompt")?)?))
}

fn read_depths(
    bag: &mut Bag,
    ctx: &Context,
    prompt: &str,
    ids: &[String],
    depths: &[usize],
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Vec<String>> {
    for &depth in depths {
        let req = Json::Obj(vec![
            ("model".to_string(), Json::Str(ctx.model.clone())),
            ("prompt".to_string(), Json::Str(prompt.to_string())),
            ("n_predict".to_string(), Json::Num("1".to_string())),
            ("n_probs".to_string(), Json::Num(depth.to_string())),
            ("post_sampling_probs".to_string(), Json::Bool(false)),
            ("cache_prompt".to_string(), Json::Bool(true)),
            ("temperature".to_string(), Json::Num("0".to_string())),
        ]);
        #[cfg(feature = "http")]
        let value = post(bag, ctx, "/completion", &req, cached)?;
        #[cfg(not(feature = "http"))]
        let value = post(bag, ctx, "/completion", &req)?;
        let dist = core::distribution(&value)?;
        if let Some(logs) = core::collect_logs(ids, &dist) {
            return Ok(logs);
        }
    }
    fail(22, "local labels missing from top 32768 tokens")
}

fn answer_one(
    bag: &mut Bag,
    ctx: &Context,
    plan: &core::Plan,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Json> {
    #[cfg(feature = "http")]
    let newline = tokenize(bag, ctx, "\n", cached)?;
    #[cfg(not(feature = "http"))]
    let newline = tokenize(bag, ctx, "\n")?;
    #[cfg(feature = "http")]
    let ids = label_tokens(bag, ctx, &plan.labels, &newline, cached)?;
    #[cfg(not(feature = "http"))]
    let ids = label_tokens(bag, ctx, &plan.labels, &newline)?;
    #[cfg(feature = "http")]
    let prompt = render_prompt(bag, ctx, &plan.task, cached)?;
    #[cfg(not(feature = "http"))]
    let prompt = render_prompt(bag, ctx, &plan.task)?;
    let depth = (16 * ids.len()).max(256);
    #[cfg(feature = "http")]
    let logs = read_depths(bag, ctx, &prompt, &ids, &[depth, 4096, 32_768], cached)?;
    #[cfg(not(feature = "http"))]
    let logs = read_depths(bag, ctx, &prompt, &ids, &[depth, 4096, 32_768])?;
    let encoded = math::statistics(&ctx.temperature, &logs.join("\n"))?;
    let stats = codec::read(&encoded)?;
    let mut fields = core::answer_fields(&plan.kind, &plan.labels, &stats)?;
    remaining(ctx)?;
    fields.push((
        "provenance".to_string(),
        Json::Obj(vec![
            ("kind".to_string(), Json::Str("token-logprobs".to_string())),
            ("nativeProbabilities".to_string(), Json::Bool(false)),
            ("method".to_string(), Json::Str("label-softmax".to_string())),
            ("temperature".to_string(), Json::Num(ctx.temperature.clone())),
            (
                "labels".to_string(),
                Json::Arr(core::label_mapping(&plan.labels, &ids, &logs)),
            ),
        ]),
    ));
    Ok(Json::Obj(fields))
}

fn count_json(value: Option<u64>, known: bool) -> Json {
    match value {
        Some(v) if known => Json::Num(v.to_string()),
        _ => Json::Null,
    }
}

fn envelope(
    provider: &str,
    model: &str,
    bag: &Bag,
    answers: Json,
    status: &str,
    error: Json,
) -> CoreResult<Json> {
    let mut original_items = bag.raw.clone();
    original_items.reverse();
    let original = Json::Arr(original_items);
    let raw_json = codec::encode_profile(&original, core::LIMIT, 524_288)?;
    let known = bag.had && !bag.pending;
    let doc = Json::Obj(vec![
        ("provider".to_string(), Json::Str(provider.to_string())),
        ("api".to_string(), Json::Str("llama-cpp".to_string())),
        ("model".to_string(), Json::Str(model.to_string())),
        ("status".to_string(), Json::Str(status.to_string())),
        ("error".to_string(), error),
        ("answers".to_string(), answers),
        (
            "usage".to_string(),
            Json::Obj(vec![
                ("input_tokens".to_string(), count_json(bag.input, known)),
                ("output_tokens".to_string(), count_json(bag.output, known)),
            ]),
        ),
        (
            "provenance".to_string(),
            Json::Obj(vec![
                ("kind".to_string(), Json::Str("token-logprobs".to_string())),
                ("nativeProbabilities".to_string(), Json::Bool(false)),
                ("method".to_string(), Json::Str("label-softmax".to_string())),
            ]),
        ),
        ("raw".to_string(), original),
        ("rawJson".to_string(), Json::Str(raw_json)),
        ("rawComplete".to_string(), Json::Bool(status == "ok")),
    ]);
    codec::validate_profile(&doc, core::LIMIT, 524_288)?;
    Ok(doc)
}

pub fn evaluate(
    request: &Json,
    provider: &str,
    model: &str,
    endpoint: &str,
    key: &str,
    timeout: u64,
    allow_local: bool,
    #[cfg(feature = "http")] cached: Option<&HttpClient>,
) -> CoreResult<Json> {
    let started = Instant::now();
    let prepared = core::prepared_for(request, provider, model, timeout, allow_local)?;
    let ctx = Context {
        root: core::server_root(endpoint),
        key: key.to_string(),
        model: model.to_string(),
        started,
        timeout,
        allow_local,
        temperature: prepared.temperature,
        prefix: prepared.prefix,
    };
    let mut bag = Bag {
        left: 8_388_608,
        raw: Vec::new(),
        input: Some(0),
        output: Some(0),
        had: false,
        pending: false,
    };
    let mut answers = Vec::with_capacity(prepared.plans.len());
    for plan in &prepared.plans {
        #[cfg(feature = "http")]
        let res = answer_one(&mut bag, &ctx, plan, cached);
        #[cfg(not(feature = "http"))]
        let res = answer_one(&mut bag, &ctx, plan);
        match res {
            Ok(ans) => answers.push((plan.id.clone(), ans)),
            Err(e) => {
                return envelope(
                    provider,
                    model,
                    &bag,
                    Json::Obj(Vec::new()),
                    "error",
                    Json::Obj(vec![
                        ("code".to_string(), Json::Num(e.code.to_string())),
                        ("message".to_string(), Json::Str(e.message)),
                    ]),
                );
            }
        }
    }
    envelope(provider, model, &bag, Json::Obj(answers), "ok", Json::Null)
}
