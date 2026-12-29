# Lossless decisions

`decide` is additive: it does not change `jev`, its strict choice/noul/score
answers, required distributions or required usage counters. It supports multiple
wire protocols, keeps the original provider response, and distinguishes native
decisions from generated estimates and local token-logprob readouts. Only make
model calls with authorization; validation and preset discovery are offline.

## CLI and clients

```sh
jev-fabric -- decision-providers                       # registered presets, offline
jev-fabric -- validate-decision request.json            # request schema, offline
jev-fabric -- decide --timeout-ms 30000 request.json 10000 # one evaluation
```

`max-tokens` defaults to 100000; the default timeout is
`JEV_FABRIC_JEV_TIMEOUT_MS`, else 30 seconds. A token cap bounds **reported**
usage, not the provider's bill or generated output length.

The [`serve` protocol](serve-protocol.md) advertises feature `decisions`:

| JSONL operation | Fields beyond `id` and `op` | TypeScript `Fabric` | Python `Fabric` |
| --- | --- | --- | --- |
| `decide` | `request`, `timeoutMs?`, `credential?` | `decide(request, { timeoutMs?, credential? })` | `decide(request, timeout_ms=…, credential=…)` |
| `validateDecision` | `request` | `validateDecision(request)` | `validate_decision(request)` |
| `decisionProviders` | none | `decisionProviders()` | `decision_providers()` |
| `resolveDecision` | `request` | `resolveDecision(request)` | `resolve_decision(request)` |

Feature `decision-targets` adds full offline resolution, profiles and bound
client views. See [decision targets](decision-targets.md) for the portable profile
format, model-selection flags and immutable handles sharing one session budget.

Unlike legacy `jev`, routing belongs **inside `request`**, not alongside it.
Validation returns the request after structural validation; it does not resolve
credentials, prove model availability, or exercise the provider-specific body
builder. Routing, opt-ins and adapter-specific constraints are checked before
model dispatch.

```ts
import { Fabric, type DecisionRequest } from './jev-fabric.ts';

const request: DecisionRequest = {
  provider: 'typesafe',
  state: { exitCode: 0, tests: 'passed' },
  questions: { healthy: { type: 'boolean', instructions: 'Are the tests healthy?' } },
};
const fabric = await Fabric.open({ maxEvaluations: 1, maxTokens: 10000 });
try {
  await fabric.validateDecision(request);
  // Explicit authorized model call; transport/preflight failures reject.
  const result = await fabric.decide(request, { timeoutMs: 30000 });
  if (result.status === 'error') throw new Error(result.error?.message);
  console.log(result.answers, result.budget);
} finally {
  await fabric.close();
}
```

## Request

```json
{
  "provider": "typesafe",
  "state": {"tests": "passed", "warnings": ["slow startup"]},
  "questions": {
    "healthy": {"type": "boolean", "instructions": "Is the service healthy?"},
    "next": {
      "type": "choice",
      "instructions": {"task": "Choose the next step"},
      "criteria": {"verify": "Check the deployment", "repair": {"when": "Broken tests"}}
    },
    "risk": {"type": "score", "instructions": "Assess risk", "criteria": ["Low", "High"]}
  }
}
```

- `state` and `instructions` accept the legacy structured descriptors: strings,
  arrays or objects, not scalar numbers/booleans/null. Nested JSON is retained;
  text-only wire slots receive JSON serialization, not string coercion.
- There are 1..128 questions with nonempty, printable IDs of at most 128 Unicode
  scalars (Gemini Decisions and OpenAI Decisions support more natively, while
  `jev-fabric`'s bounded request cap stays 128). `choice.criteria` has 1..255
  named options; descriptions may also be null. `score.criteria` has 2..255
  described levels structurally (non-Gemini adapters cap at 10 levels); scores
  may be fractional, from zero through the last index. Boolean aliases are
  `boolean`, `bool`, `noul`, `predicate`; optional criteria describe `true`
  and/or `false`.
- `box` asks TypeSafe for one bounding box around what `instructions` names in
  an image of the request (see [Images and multimodal media](#images)). It takes no criteria. Other
  adapters reject it. TypeSafe answers it with Jev 1.14 (`jev-latest` /
  `jev-1.14.0`); 1.13 refuses it.
- Optional fields: `images`, `media`, `profile`, `provider`, `api`, `model`, `endpoint`, `allowLocal`,
  `allowGenerated`, `providerOptions`, `temperature`. Questions on direct
  `openai-decisions` also accept an optional `images` array. Unknown request/question
  fields and duplicate JSON keys are rejected.
- Adapter caps can be narrower: Cloudflare Clef/Flash accepts at most 64
  questions, IDs matching `[A-Za-z0-9_.-]` (1..100 characters), and choices with
  at least two options. Direct OpenAI `openai-decisions` requires at least two
  options per choice and 2..10 score levels. Gemini `gemini-decisions` requires
  question IDs matching `[A-Za-z0-9_-]{1,64}`, choices with 2..255 options
  (keys 1..128 scalars / ≤512 UTF-8 bytes, no leading/trailing/non-ASCII spaces),
  and 2..255 non-empty score levels. Anthropic accepts 16 questions because each
  consumes an answer/refusal union; Google `generateContent` accepts 128. Local
  chat readouts accept 64 questions and 2..62 choice options. These are
  implementation limits, not a promise of every vendor's full schema.

## Registered presets and routing

Discovery lists **registered preset definitions**, not live service models,
credential availability or verified account access. Defaults below come from
[`src/decision/config.ts`](../src/decision/config.ts); a model name is not proof
that it exists or is enabled on your account. Discovery returns an array of 15
objects with `provider`, `api`, `defaultModel`, `endpoint`, `credentialEnv`,
`imageSupport` (`supported`, `unsupported`, `model-dependent`) and `generated`.
`custom` has empty defaults; Cloudflare's endpoint contains an account placeholder.
Image support describes the adapter, not every model behind it.

| `provider` | `api` | Default model | Default endpoint | Key variable |
| --- | --- | --- | --- | --- |
| `typesafe` | `system-one` | `jev-latest` | `https://api.typesafe.ai/v1/systemone` | `TYPESAFE_API_KEY` |
| `subq` | `system-one` | `subq-snap-preview` | `https://api.subq.ai/v1/systemone` | `SUBQ_API_KEY` |
| `openrouter` | `system-one` | `~typesafe/jev-latest` | `https://openrouter.ai/api/v1/systemone` | `OPENROUTER_API_KEY` |
| `vercel` | `system-one` | `typesafe-ai/jev` | `https://ai-gateway.vercel.sh/typesafe/v1/systemone` | `AI_GATEWAY_API_KEY` |
| `vercel-evaluate` | `vercel-evaluate` | `typesafe-ai/jev` | `https://ai-gateway.vercel.sh/v1/evaluate` | `AI_GATEWAY_API_KEY` |
| `vercel-decisions` | `openai-decisions` | `openai/gpt-6-luna-decisions` | `https://ai-gateway.vercel.sh/v1/decisions` | `AI_GATEWAY_API_KEY` |
| `openai` | `openai-decisions` | `gpt-6-luna` | `https://api.openai.com/v1/decisions` | `OPENAI_API_KEY` |
| `gemini` | `gemini-decisions` | `gemini-decision-2` | `https://generativelanguage.googleapis.com/v1beta/decisions` | `GEMINI_API_KEY`, fallback `GOOGLE_API_KEY` |
| `cloudflare-workers-ai` | `cloudflare` | `typesafe/jev` | `https://api.cloudflare.com/client/v4/accounts/{account}/ai/run` | `CLOUDFLARE_API_TOKEN`, fallback `CLOUDFLARE_API_KEY` |
| `opencode` | `system-one` | `jev-1.13` | `https://opencode.ai/zen/v1/systemone` | `OPENCODE_API_KEY` |
| `llama.cpp` | `llama-cpp` | `local` | `http://127.0.0.1:8080` (server root) | `LLAMA_API_KEY` |
| `llama-system-one` | `llama-system-one` | `local` | `http://127.0.0.1:8080/v1/systemone` | `LLAMA_API_KEY` |
| `anthropic` | `anthropic` | `claude-haiku-4-5-20251001` | `https://api.anthropic.com/v1/messages` | `ANTHROPIC_API_KEY` |
| `google` | `google` | `gemini-2.5-flash` | `https://generativelanguage.googleapis.com/v1beta/models/{model}:generateContent` | `GEMINI_API_KEY`, fallback `GOOGLE_API_KEY` |
| `custom` | explicit | explicit | explicit | `DECISION_API_KEY` |

OpenRouter's `~typesafe/jev-latest` follows the newest Jev, as TypeSafe's own
`jev-latest` does. OpenCode serves only `jev-1.13` (and `jev-1.13-free`), with no
such alias, so its default stays pinned; pass `--model` when it adds another.

`vercel-ai-gateway` aliases `vercel`, and `gemini-decisions` / `google-decisions`
alias `gemini`. Note that `gemini` calls the native Gemini Decisions API
(`gemini-decision-2`, calibrated probabilities, zero output tokens, no
`allowGenerated` opt-in), whereas `google` remains the generated `generateContent`
preset (`allowGenerated: true`). An explicit `profile` selects a trusted
named target; an explicit `provider` without a profile selects a fresh target
and does not inherit another target's ambient model or endpoint. Otherwise,
profile defaults and `DECISION_PROVIDER`, `DECISION_MODEL`, `DECISION_ENDPOINT`
apply before preset defaults. See [selection precedence](decision-targets.md#standalone-defaults-and-overrides).
For Gemini Decision 1 compatibility, set `model: "gemini-decision-1"` explicitly.
Decision 2 allows `noul` probabilities from 0 through 1 and uses spread-aware
score confidence. Recheck thresholds against labeled examples before migrating.

Provider ultimately defaults to `typesafe`; `api` must match a named preset.
`custom` requires **explicit request fields** `api`, `endpoint`, `model`:

```json
{
  "provider": "custom", "api": "system-one",
  "endpoint": "https://decisions.example.com/v1/systemone", "model": "deployment-alias",
  "state": "All checks passed",
  "questions": {"ready": {"type": "boolean", "instructions": "Ready to proceed?"}}
}
```

Explicit model IDs are accepted for compatible endpoints; there is no live
catalog allowlist. Cloudflare's constructed URL requires
`CLOUDFLARE_ACCOUNT_ID` (32 hex characters). The default `typesafe/jev` uses the
generic `/ai/run` text-only wrapper. Explicit `model: "clef"` or `"clef-flash"`
selects `/ai/run/@cf/cloudflare/{model}` and the image-capable flat body
(`@cf/cloudflare/…` model aliases are normalized). Other models need an explicit
compatible endpoint and remain text-only. An explicit endpoint removes the
account-ID requirement. `local` is a deployment alias placeholder, not a
downloaded model.

### Options and generated estimates

`providerOptions` is not unrestricted body injection. OpenRouter forwards the
object under wire key `provider`; Vercel presets forward `providerOptions`.
For example, merge either routing fragment with `state` and `questions`:

```json
{"provider": "openrouter", "providerOptions": {"allow_fallbacks": false}}
```

```json
{"provider": "vercel-evaluate", "providerOptions": {"gateway": {"models": ["typesafe-ai/jev"]}}}
```

Gateway fallback is an **explicit provider option**, not an HTTP retry by this
client, and may bill multiple stages. Consult the gateway's routing contract.
Direct OpenAI accepts `providerOptions.safety_identifier` (null or a nonempty
printable string up to 128 scalars), `prompt_cache_key` (null or up to 64
scalars), `prompt_cache_options` (null or `{mode?: "implicit"|"explicit"|null, ttl?: "30m"}`),
all forwarded as top-level body fields, plus opt-in `inputJson: true` (sends an
object or array-of-objects `state` as an OpenAI `input_json` part up to 256 KiB).
TypeSafe accepts only `providerOptions.longContext` (boolean), sent as
the `TypeSafe-Danger-Zone-Long-Context: true` header rather than a body field:
it raises Jev's context limit from 64k tokens a request (32k a question) to
262k, slower and less accurate by TypeSafe's account
([models](https://docs.typesafe.ai/models#context-length)). Gemini Decisions, SubQ, OpenCode,
Cloudflare and local adapters reject provider options.

```json
{"provider": "typesafe", "providerOptions": {"longContext": true}}
```

Anthropic and Google require `allowGenerated:true`. They generate schema-bound
answers, **not native probability distributions**. Their boolean probability is
an explicitly prompted estimate with no calibration guarantee. Generated
confidence/distribution fields are rejected, not invented by normalization.

Supported option fragments (merge with `state` and `questions`):

```json
{"provider": "anthropic", "allowGenerated": true, "providerOptions": {"max_tokens": 1024}}
```

```json
{"provider": "google", "allowGenerated": true, "temperature": 0.2, "providerOptions": {"maxOutputTokens": 1024, "topP": 0.9, "topK": 32}}
```

Anthropic accepts `max_tokens` (default 4096) and optional automatic prompt
caching via `"providerOptions":{"cache_control":{"type":"ephemeral","ttl":"5m"}}`.
The TTL can be omitted, `5m` or `1h`. Enable it only for repeated long prefixes.
[Anthropic charges for cache writes](https://platform.claude.com/docs/en/build-with-claude/prompt-caching)
and applies model-specific minimum lengths. A changed state in the single
evidence block can prevent reuse. No caching option is sent by default.

Google accepts
`maxOutputTokens`, `temperature` (0..2), `topP` (0..1), `topK`; integer limits
must be positive and at most 2147483647. Do not supply Google temperature both
at top level and in options. Top-level temperature is otherwise supported only
by `llama-cpp`, where it rescales the label-logprob readout (default 1; must be
positive, at most 2, and representable for the local math). Other transports
reject it.

### Images and multimodal media {#images}

Supply `images: [{"data": "<base64>", "mimeType": "image/png", "type": "image"}]`.
`type` is optional, as are `ref` (TypeSafe), `detail` (OpenAI: `low`, `high`, `auto`, `original`)
and `resolution` (Gemini: `low`, `medium`, `high`, `ultra_high`). Data must be nonempty canonical base64, without whitespace,
a URL or a data-URL prefix. No remote image URL is fetched by the client.
For richer multimodal inputs (feature `decision-media`), supply `media: [...]` with items of
`type: "image" | "audio" | "video" | "document"`, required `mimeType`, and either base64 `data`
or a public/signed HTTPS `uri` (passed through to the provider, never fetched by `jev-fabric`).
Audio, video and document `media` items (plus optional `channels`, `sampleRate`, `resolution`,
`processing`, `name`) are supported by `gemini-decisions`; direct `openai-decisions` accepts
`media` image items (inline `data` or HTTPS `uri`, plus `detail`) and per-question `images`.
Generic validation permits at most 128 images and 128 media items; adapter and byte limits still
apply. It validates encoding and MIME, not media pixels/bytes.

| Adapter | Implemented image & media behavior |
| --- | --- |
| Direct OpenAI `openai-decisions` | Inline `input_image` parts with `image_url` data URLs or HTTPS `media` URIs, optional `detail`, per-question `images`; PNG/JPEG/WebP/GIF |
| Gemini `gemini-decisions` | Native content blocks (`image`, `audio`, `video`, `document`) with base64 `data` or HTTPS `uri`, optional `resolution`, `processing`, `channels`, `sampleRate`, `name` |
| Cloudflare Clef/Flash | `{content_type, base64}` objects; PNG/JPEG/WebP; at most 4 images, 4 MiB decoded each, 8 MiB decoded total, 13 MiB encoded request body. The documented 16-megapixel/image limit is checked by the server, not locally |
| Cloudflare Jev/other models | No images |
| SubQ `system-one` | `{mediaType, base64}` objects; PNG/JPEG/WebP; at most 4 images, 4 MiB decoded each, 8 MiB decoded total, 13 MiB encoded request body |
| `llama-system-one` | Inline image data URL strings; needs a multimodal model and server `--mmproj` |
| `llama-cpp` chat/logprobs | No images; separate from native SystemOne |
| Anthropic | Generated opt-in; inline base64 image source, PNG/JPEG/WebP/GIF |
| Google | Generated opt-in; `inlineData`, PNG/JPEG/WebP through the public request schema |
| TypeSafe `system-one` | Referenced `assets` (`{type, format, data_base64}`); PNG/JPEG; every image needs a `ref`; sent with `TypeSafe-Danger-Zone-Images: true` |
| OpenRouter, OpenCode, Vercel | No images; Vercel custom routes to `ai-gateway.vercel.sh` are also rejected |

TypeSafe places each image where its `ref` appears: a state or instructions
string equal to the ref becomes the image, and a longer string has the ref
replaced in place ([images](https://docs.typesafe.ai/go/images)). So every
TypeSafe image needs a `ref` that appears in the `state`, a question's
`instructions` or its `criteria`. Refs are 1..1024 bytes, not only whitespace,
unique in a request and at most 65536 bytes together. Prefer something that
can't occur by accident, such as a UUID: a ref `cat` would also replace the
start of `category`. TypeSafe checks that each ref is used and that images are
256 to 1568 pixels a side. Other adapters attach images whole and ignore `ref`.

```json
{
  "provider": "typesafe",
  "model": "jev-preview",
  "state": {"photo": "img-7f3c"},
  "images": [{"ref": "img-7f3c", "data": "<base64>", "mimeType": "image/jpeg"}],
  "questions": {
    "present": {"type": "noul", "instructions": "Is there a coffee mug in img-7f3c?"},
    "mug": {"type": "box", "instructions": "the coffee mug in img-7f3c"}
  }
}
```

Images and Box questions are what TypeSafe calls danger-zone features: opt-in,
less reliable than text, not recommended for production, and liable to change
between releases. Sending images is the opt-in; jev-fabric adds the header. A
Box question needs at least one image in the request.

OpenRouter SystemOne has no documented image wire shape: an image request fails
even if a model catalog advertises vision. Capabilities are not inferred from
model names. Google HEIC/HEIF support in the lower-level generated builder does
not widen the public request MIME allowlist.

For example, in Python after authorization:

```python
import base64
from pathlib import Path
from jev_fabric import Fabric

request = {
    "provider": "openai",
    "state": "Inspect the attached image",
    "images": [{"data": base64.b64encode(Path("frame.png").read_bytes()).decode("ascii"),
                "mimeType": "image/png"}],
    "questions": {"clear": {"type": "boolean", "instructions": "Is the subject clearly visible?"}},
}
with Fabric(max_evaluations=1, max_tokens=10000) as fabric:
    fabric.validate_decision(request)
    result = fabric.decide(request, timeout_ms=30000)
    if result["status"] != "ok":
        raise RuntimeError(result.get("error"))
```

## Results, refusals and exact numbers

A decision result has `status: "ok" | "error"`, `provider`, `api`, `model`,
`answers`, `usage` and `budget`. Canonical native/generated answers are:

| Type | Value |
| --- | --- |
| `boolean` | `probability` in [0,1], not a thresholded truth value |
| `choice` | `choice`, one of the requested keys |
| `score` | `score` in [0,last index], with the request-derived `legend` |
| `box` | `box: {top, bottom, left, right}`, fractions of the image's height and width from its top-left corner, with top < bottom and left < right; optional `confidence` |
| `refusal` | Provider refusal fields; not a fabricated zero probability |

A Box answer is always a box: TypeSafe has no "not found", so ask a boolean
question too when the object may be missing. One question finds one object.

Choice/score `probabilities` and `confidence` are optional. They are never
filled in when the provider omits them. If supplied, probabilities must cover
exactly the requested keys/indices, each lie in [0,1], and sum within
[0.98,1.02], using exact decimal validation. No renormalization disguises invalid
provider data. A refusal for one question preserves successful siblings;
generated provider-wide refusals expand to refusals for every requested ID.
Other malformed answers invalidate the normalized answer set.

`provenance.kind` is `native`, `generated`, or `token-logprobs`. Local chat
readouts use verified single-token labels and temperature-scaled softmax, not
native classifier probabilities or generated-text guesses. A single evaluation
may make several tokenizer/template/completion requests and deepen `n_probs`
up to 32768; these are distinct readouts, not retries of failed HTTP requests.
Their responses and usage are retained. This is not a calibration guarantee.
Local score readouts use the same index-keyed probability and legend maps,
with original structured criteria retained in the legend.

`raw` retains the original provider JSON AST, including unknown fields. Numeric
lexemes survive native parsing/serialization. `rawJson` retains the original
UTF-8 response text, including whitespace and number spelling. Ordinary
JavaScript `JSON.parse` can round numbers in `raw` **and** normalized answers;
`JSON.stringify(result.raw)` cannot recover them. Keep `rawJson` and use an
exact-number reader when precision matters:

```python
import json
from decimal import Decimal

exact = json.loads(result["rawJson"], parse_float=Decimal)  # Python ints are already exact
```

For the multi-request local adapter, `raw` is a capture array with `path`,
`n_probs`, `httpStatus`, `body` and original response `text`; `rawJson` serializes that array.
Parse an entry's `text` with `parse_float=Decimal` to read that exact server
response. Retain the text itself if original numeric spelling matters.

Pre-dispatch credential and transport failures raise client errors (`ok:false`
in JSONL). Complete non-2xx responses, or malformed JSON/answers/usage, return
`ok:true` with **`result.status:"error"`**, an error object, captured `rawJson`
and known usage. Direct exchanges include `httpStatus`; `rawText` replaces
`raw` when JSON cannot be parsed. Inspect both envelope layers. Oversized or invalid-UTF-8 transport data cannot be
promised a retained result. The local multi-request driver also packages
post-dispatch failures as `status:error` with its captures/accounting.

## Budgets, credentials and transport

`jev` and `decide` share one session evaluation/token budget. By default
(`--decision-concurrency 1`), they run strictly one at a time in arrival order.
With opt-in `--decision-concurrency N` (`1..32`, `decisionConcurrency` in
TypeScript, `decision_concurrency` in Python, advertised by feature
`decision-concurrency`), up to `N` calls execute concurrently inside one `serve`
session: `max-evaluations` is reserved atomically before dispatch so call counts
never overshoot, and new dispatches are gated on `budget.exhausted`,
`tokens_used >= max_tokens`, or `unknown-usage` / transport errors. Note that
when `N > 1`, up to `N - 1` calls already in flight at the moment another call
hits token exhaustion or unknown usage may still complete and report their
results. Zero evaluation or token limits, invalid preflight and credential
failures cause no model dispatch. Each dispatched evaluation consumes a call; no
HTTP call is automatically retried.

Usage is extracted/accounted **before answer validation**, including a billed
response whose answers are malformed. Anthropic input counts include fresh,
cache-creation and cache-read tokens; Google output counts include candidates
and thoughts. Google cached prompt tokens are not counted twice. Conflicting
reported totals, malformed/overflowing counters, or nonzero Google tool-use
counts whose aggregate cannot be established fail closed. Original breakdowns
remain in `rawJson`. Unknown counters are null, never assumed
zero. Missing/unknown usage (`unknown-usage`), invalid usage (`invalid-usage`)
and uncertain dispatch outcomes conservatively stop remaining shared calls.
If reported tokens exceed the cap, the original result is returned with
`budget:{"exhausted":true,"reason":"reported-token-limit"}`; later `jev` and
`decide` calls are blocked. The final bill may exceed your cap. Ordinary call
exhaustion can have an empty reason; always inspect `budget.exhausted`.

Credentials come from the preset key variable, `DECISION_API_KEY` for `custom`,
or `DECISION_CREDENTIAL_COMMAND` (a trusted JSON argv resolver, not shell text).
A JSONL/client `credential` applies only to that request. Decision credentials
are resolved per evaluation, never cached in the shared Jev client, echoed or
logged. They travel in request headers (or over private pipes to a credential
command), never in process argv. Do not put credentials into persisted request examples.

Decisions use the native `rustls` + `ring` HTTP client (`ureq`) with pooled
keep-alive HTTPS connections within a `serve` session (sized to
`--decision-concurrency`), and need no curl (0.8.1 ran the curl 7.82+
executable). `JEV_FABRIC_HTTP` selects only the legacy `jev` transport.
Credentials remain per-request headers (never stored on the pool or cookies),
redirects are not followed (a 3xx is returned as is), environment proxies are
ignored, HTTPS certificates and host names are verified (`CURL_CA_BUNDLE` may
name the trust anchors), and a response over 16 MiB fails the transfer rather
than being truncated.
Plain HTTP requires `allowLocal:true` and exactly `127.0.0.1` or `[::1]`
(optionally port 1..65535), not `localhost`, DNS aliases or other loopback
spellings. Local APIs require the opt-in even with HTTPS. Anonymous bearer
requests are allowed only on opted-in exact loopback; Anthropic/Google still
need a key. URL userinfo, queries, fragments and backslashes are rejected.

Endpoint overrides, resolver executables, PATH and CA configuration are
trusted deployment inputs, not a sandbox. An explicit endpoint receives your
selected credential and evidence; never copy one from untrusted model output.

## Size limits and evidence

New decision requests/results and the JSONL line ceiling are 16 MiB (16777216
bytes). The full result, including duplicated AST and escaped `rawJson`, must
fit: a provider response below 16 MiB can still exceed the final envelope cap.
Ordinary serve operations retain their 1 MiB encoded/schema cap. Legacy
`Codec` entry points and `jev` retain 1 MiB; the local chat request planner also
uses that legacy cap. Explicit decision codec entry points do not relax depth
64, 256 fields/object, key length 256 or numeric lexeme length 1024. Local
logprob replies/results alone use a wider structural profile (up to 524288 work
units), still under 16 MiB; capture storage is additionally bounded, not silently
truncated into a successful answer.

Implementation: [`decision.ts`](../src/decision/decision.ts),
[`wire.ts`](../src/decision/wire.ts),
[`generated.ts`](../src/decision/generated.ts),
[`local.ts`](../src/decision/local.ts), and
[`http-core.ts`](../src/decision/http-core.ts) in `src/decision/`.
Primary references recorded by those modules:

- [TypeSafe API](https://docs.typesafe.ai/api.md) and [models](https://docs.typesafe.ai/models.md).
- [SubQ Decisions API](https://docs.subq.ai/endpoints/decisions-api/) and [models](https://docs.subq.ai/using-the-api/models/).
- [OpenRouter SystemOne](https://openrouter.ai/docs/client-sdks/typescript/sdks/systemone/README.md) and [request schema](https://openrouter.ai/docs/client-sdks/typescript/models/decisionsrequest.md).
- [Vercel decisions](https://vercel.com/docs/ai-gateway/modalities/decision) and [OpenAI Decisions compatibility](https://vercel.com/docs/ai-gateway/sdks-and-apis/openai-decisions).
- [OpenAI Decisions](https://developers.openai.com/api/docs/guides/decisions.md) and [create decision reference](https://developers.openai.com/api/reference/resources/decisions/methods/create.md).
- [Google Gemini Decisions API](https://aistudio.google.com/docs/decisions-api.md) and [Gemini Decision 2](https://aistudio.google.com/docs/models/gemini-decision-2.md).
- Cloudflare [Clef](https://developers.cloudflare.com/workers-ai/models/clef/schema-input.json) and [Clef Flash](https://developers.cloudflare.com/workers-ai/models/clef-flash/schema-input.json) input schemas.
- [OpenCode Zen](https://opencode.ai/docs/zen/) and [llama.cpp server](https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md).
- Anthropic [Messages](https://platform.claude.com/docs/en/api/messages/create) and [structured outputs](https://platform.claude.com/docs/en/build-with-claude/structured-outputs).
- Google [GenerationConfig](https://ai.google.dev/api/generate-content#GenerationConfig), [TextResponseFormat](https://ai.google.dev/api/generate-content#TextResponseFormat) and [images](https://ai.google.dev/gemini-api/docs/image-understanding).

These are wire-format references, not live conformance certificates. SubQ is
the one route exercised live for this documentation (2026-10-13,
`subq-snap-preview`): `jev`, `decide` with and without an image, and its 401 and
422 replies. No other paid or live provider calls were performed; model
availability, account access and full vendor conformance are not claimed.

## Checking repeated inputs and token usage offline

Run `bun scripts/decision-usage.ts < decisions.jsonl` from this checkout.
In an extracted release or npm package use `bun scripts/decision-usage.js < decisions.jsonl`.
It accepts one decision request, result or serve envelope per line. It also
reads Reflex gate rows containing `decisionUsage`. Use a single source per
event to avoid counting it twice. Keep sensitive records local.

The report separates identical request bodies from repeated question maps.
It compares compact JSON in field order, preserving number spelling and
ignoring serve IDs. The byte totals are payload measurements, not token counts.
The tool retains hashes in memory and prints aggregate data only. It does
not dispatch requests or reuse answers.

`byApi` sums reported input and output counters independently as decimal strings.
`unknown` counts responses missing either total. `skipped` includes malformed
lines and old gate entries without usage. Cache reads and writes are subsets
of input. Check `cacheReports` before interpreting zeros. Raw responses can
supply cache details that aggregate gate logs omit. These totals cover only
the records provided and can combine different models or gateways.

For [Gemini Decision 2](https://aistudio.google.com/docs/pricing#gemini-decision),
put independent questions about the same state in a single question map.
Shared input is billed once per request and each rubric adds input tokens.
Context caching is unavailable. Repeated question bytes identify instructions
worth reviewing for redundancy. Keep distinct state and authorization contexts
separate. Other native adapters also accept shared state, subject to their
individual limits and billing rules.
