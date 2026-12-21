//! Multi-provider decision protocol wire validation, request bodies, usage
//! extraction, and lossless reply normalization (`src/decision/wire.ts`).

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

use crate::codec::{self, field, Json, Member};
use crate::decision::{generated, w};
use crate::result::{fail, CoreResult};
use crate::text::cp_length;

pub const BYTES_MAX: usize = 16_777_216;

pub const TYPESAFE_IMAGES: &str = "TypeSafe-Danger-Zone-Images: true";
pub const TYPESAFE_LONG_CONTEXT: &str = "TypeSafe-Danger-Zone-Long-Context: true";

pub fn kind(value: &str) -> &str {
    match value {
        "bool" | "noul" | "predicate" => "boolean",
        other => other,
    }
}

pub fn clean(s: &str) -> bool {
    s.chars().all(|ch| {
        let c = ch as u32;
        c >= 32 && c != 127
    })
}

pub fn identifier(s: &str, limit: usize) -> bool {
    w::label(s, limit) && clean(s)
}

pub fn optional_model(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let Json::Str(text) = v else {
        return fail(22, "Decision model must be a string");
    };
    if !text.is_empty() && cp_length(text) <= 256 && clean(text) {
        Ok(())
    } else {
        fail(22, "Invalid decision target model")
    }
}

pub fn optional_string(value: Option<&Json>, limit: usize) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    if identifier(w::string(v)?, limit) {
        Ok(())
    } else {
        fail(22, "invalid decision label")
    }
}

const PROFILE_FORBIDDEN: &[&str] = &["__proto__", "prototype", "constructor"];

pub fn profile_name(text: &str) -> bool {
    if text.is_empty() || cp_length(text) > 128 {
        return false;
    }
    if !text
        .bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b'-'))
    {
        return false;
    }
    !PROFILE_FORBIDDEN.contains(&text)
}

fn optional_profile(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let Json::Str(s) = v else {
        return fail(22, "Decision profile must be a string");
    };
    if profile_name(s) {
        Ok(())
    } else {
        fail(22, "Invalid decision profile name")
    }
}

pub fn optional_bool(value: Option<&Json>) -> CoreResult<()> {
    match value {
        None | Some(Json::Bool(_)) => Ok(()),
        Some(_) => fail(22, "expected boolean option"),
    }
}

pub fn optional_temperature(value: Option<&Json>) -> CoreResult<()> {
    if let Some(v) = value {
        w::decimal(v, 2)?;
    }
    Ok(())
}

pub fn check_options(value: Option<&Json>) -> CoreResult<()> {
    if let Some(v) = value {
        w::object(v)?;
    }
    Ok(())
}

fn is_b64(c: u8) -> bool {
    c.is_ascii_alphanumeric() || c == b'+' || c == b'/'
}

const TAIL2: &[u8] = b"AQgw";
const TAIL3: &[u8] = b"AEIMQUYcgkosw048";

pub fn base64(s: &str) -> bool {
    let bytes = s.as_bytes();
    let n = bytes.len();
    let mut i = 0usize;
    while i < n {
        let rest = n - i;
        if rest < 4 {
            return false;
        }
        let (a, b, c, d) = (bytes[i], bytes[i + 1], bytes[i + 2], bytes[i + 3]);
        if rest == 4 && c == b'=' && d == b'=' {
            return is_b64(a) && TAIL2.contains(&b);
        }
        if rest == 4 && d == b'=' {
            return is_b64(a) && is_b64(b) && TAIL3.contains(&c);
        }
        if !(is_b64(a) && is_b64(b) && is_b64(c) && is_b64(d)) {
            return false;
        }
        i += 4;
    }
    true
}

fn is_blank(s: &str) -> bool {
    s.bytes().all(|b| matches!(b, b' ' | b'\t' | b'\n' | b'\r'))
}

pub fn string_cost(s: &str, budget: usize) -> Option<usize> {
    if s.len() > budget {
        None
    } else {
        Some(budget - s.len())
    }
}

fn image_ref(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let Json::Str(s) = v else {
        return fail(22, "image ref must be a string");
    };
    if is_blank(s) {
        return fail(22, "invalid image ref");
    }
    if string_cost(s, 1024).is_none() {
        return fail(22, "image ref exceeds 1024 bytes");
    }
    Ok(())
}

const IMAGE_MIMES: &[&str] = &["image/png", "image/jpeg", "image/webp", "image/gif"];
const GEMINI_IMAGE_MIMES: &[&str] = &[
    "image/png",
    "image/jpeg",
    "image/webp",
    "image/gif",
    "image/heic",
    "image/heif",
    "image/bmp",
    "image/tiff",
];
const AUDIO_MIMES: &[&str] = &[
    "audio/wav",
    "audio/mp3",
    "audio/mpeg",
    "audio/aiff",
    "audio/aac",
    "audio/ogg",
    "audio/flac",
    "audio/m4a",
    "audio/l16",
    "audio/opus",
    "audio/alaw",
    "audio/mulaw",
    "audio/webm",
];
const VIDEO_MIMES: &[&str] = &[
    "video/mp4",
    "video/mpeg",
    "video/mpg",
    "video/mov",
    "video/avi",
    "video/x-flv",
    "video/webm",
    "video/wmv",
    "video/3gpp",
];
const DOCUMENT_MIMES: &[&str] = &[
    "application/pdf",
    "text/csv",
    "application/vnd.openxmlformats-officedocument.presentationml.presentation",
    "application/vnd.ms-powerpoint",
    "application/vnd.oasis.opendocument.presentation",
    "application/vnd.openxmlformats-officedocument.wordprocessingml.document",
    "application/msword",
    "application/vnd.openxmlformats-officedocument.wordprocessingml.template",
    "application/vnd.oasis.opendocument.text",
    "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet",
    "application/vnd.ms-excel",
    "application/vnd.oasis.opendocument.spreadsheet",
];
const IMAGE_DETAILS: &[&str] = &["low", "high", "auto", "original"];
const MEDIA_RESOLUTIONS: &[&str] = &["low", "medium", "high", "ultra_high"];

fn optional_enum(value: Option<&Json>, allowed: &[&str], message: &str) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    match v {
        Json::Str(s) if allowed.contains(&s.as_str()) => Ok(()),
        _ => fail(22, message),
    }
}

fn media_uri(value: &Json) -> CoreResult<&str> {
    let u = w::string(value)?;
    if !u.starts_with("https://") || cp_length(u) > 4096 {
        return fail(22, "invalid media URI");
    }
    if !u.bytes().all(|b| (33..=126).contains(&b) && b != b'\\') {
        return fail(22, "invalid media URI");
    }
    let rest = &u[8..];
    let authority = rest.split(['/', '?', '#']).next().unwrap_or("");
    if authority.is_empty() || authority.contains('@') {
        return fail(22, "invalid media URI");
    }
    let mut parts = authority.split(':');
    let ok = match (parts.next(), parts.next(), parts.next()) {
        (Some(h), None, None) => {
            !h.is_empty()
                && h.bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'-')
        }
        (Some(h), Some(p), None) => {
            !h.is_empty()
                && h.bytes()
                    .all(|b| b.is_ascii_alphanumeric() || b == b'.' || b == b'-')
                && !p.is_empty()
                && p.bytes().all(|b| b.is_ascii_digit())
        }
        _ => false,
    };
    if !ok {
        return fail(22, "invalid media URI");
    }
    Ok(u)
}

fn positive_int(value: &Json, max: u64, message: &str) -> CoreResult<()> {
    let n = w::scalar(value, 0, max)?;
    if n < 1 {
        return fail(22, message);
    }
    Ok(())
}

fn duration_string(value: &Json, message: &str) -> CoreResult<()> {
    let s = w::string(value)?;
    let Some(body) = s.strip_suffix('s') else {
        return fail(22, message);
    };
    let mut parts = body.split('.');
    let ok = match (parts.next(), parts.next(), parts.next()) {
        (Some(a), None, None) => !a.is_empty() && a.bytes().all(|b| b.is_ascii_digit()),
        (Some(a), Some(b), None) => {
            !a.is_empty()
                && a.bytes().all(|b| b.is_ascii_digit())
                && !b.is_empty()
                && b.bytes().all(|b| b.is_ascii_digit())
        }
        _ => false,
    };
    if ok {
        Ok(())
    } else {
        fail(22, message)
    }
}

fn string_array_enum(value: &Json, allowed: &[&str], message: &str) -> CoreResult<()> {
    let items = w::array(value)?;
    if items.is_empty() || items.len() > allowed.len() {
        return fail(22, message);
    }
    for item in items {
        match item {
            Json::Str(s) if allowed.contains(&s.as_str()) => {}
            _ => return fail(22, message),
        }
    }
    Ok(())
}

fn audio_processing(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    if let Json::Str(s) = v {
        return if s == "static" {
            Ok(())
        } else {
            fail(22, "invalid audio processing mode")
        };
    }
    let fields = w::object(v)?;
    if !w::only(fields, &["type", "start_offset", "end_offset"]) {
        return fail(22, "unknown audio processing field");
    }
    if w::string(w::need(v, "type")?)? != "static" {
        return fail(22, "invalid audio processing mode");
    }
    if let Some(s) = field(v, "start_offset") {
        duration_string(s, "invalid audio offset")?;
    }
    if let Some(e) = field(v, "end_offset") {
        duration_string(e, "invalid audio offset")?;
    }
    Ok(())
}

fn video_processing(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    if let Json::Str(s) = v {
        return if s == "static" || s == "agentic" {
            Ok(())
        } else {
            fail(22, "invalid video processing mode")
        };
    }
    let fields = w::object(v)?;
    if !w::only(
        fields,
        &["type", "start_offset", "end_offset", "fps", "content_layers"],
    ) {
        return fail(22, "unknown video processing field");
    }
    if w::string(w::need(v, "type")?)? != "static" {
        return fail(22, "invalid video processing mode");
    }
    if let Some(s) = field(v, "start_offset") {
        duration_string(s, "invalid video offset")?;
    }
    if let Some(e) = field(v, "end_offset") {
        duration_string(e, "invalid video offset")?;
    }
    if let Some(fps) = field(v, "fps") {
        let d = w::decimal(fps, 1000)?;
        if d.whole == 0 && !d.fraction.bytes().any(|b| (b'1'..=b'9').contains(&b)) {
            return fail(22, "invalid video fps");
        }
    }
    if let Some(layers) = field(v, "content_layers") {
        string_array_enum(
            layers,
            &["frames", "audio", "transcript"],
            "invalid video content_layers",
        )?;
    }
    Ok(())
}

fn page_options(value: &Json) -> CoreResult<()> {
    let fields = w::object(value)?;
    if !w::only(fields, &["start_page", "end_page", "content_layers"]) {
        return fail(22, "unknown document page_options field");
    }
    if let Some(s) = field(value, "start_page") {
        positive_int(s, 2_147_483_647, "invalid document start_page")?;
    }
    if let Some(e) = field(value, "end_page") {
        positive_int(e, 2_147_483_647, "invalid document end_page")?;
    }
    if let Some(l) = field(value, "content_layers") {
        string_array_enum(l, &["page_image", "page_text"], "invalid document content_layers")?;
    }
    Ok(())
}

fn spreadsheet_options(value: &Json) -> CoreResult<()> {
    let fields = w::object(value)?;
    if !w::only(fields, &["visible_cells", "sheet_index", "content_layers"]) {
        return fail(22, "unknown document spreadsheet_options field");
    }
    if let Some(cells) = field(value, "visible_cells") {
        if !identifier(w::string(cells)?, 128) {
            return fail(22, "invalid document visible_cells");
        }
    }
    if let Some(sheet) = field(value, "sheet_index") {
        positive_int(sheet, 2_147_483_647, "invalid document sheet_index")?;
    }
    if let Some(layers) = field(value, "content_layers") {
        string_array_enum(
            layers,
            &["visual", "data", "formulas"],
            "invalid spreadsheet content_layers",
        )?;
    }
    Ok(())
}

fn document_processing(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    if let Json::Str(s) = v {
        return if s == "static" {
            Ok(())
        } else {
            fail(22, "invalid document processing mode")
        };
    }
    let fields = w::object(v)?;
    if !w::only(fields, &["type", "page_options", "spreadsheet_options"]) {
        return fail(22, "unknown document processing field");
    }
    if w::string(w::need(v, "type")?)? != "static" {
        return fail(22, "invalid document processing mode");
    }
    if let Some(p) = field(v, "page_options") {
        page_options(p)?;
    }
    if let Some(s) = field(v, "spreadsheet_options") {
        spreadsheet_options(s)?;
    }
    Ok(())
}

fn check_images(items: &[Json]) -> CoreResult<()> {
    for image in items {
        let fields = w::object(image)?;
        if !w::only(
            fields,
            &["type", "data", "mimeType", "ref", "detail", "resolution"],
        ) {
            return fail(22, "unknown image field");
        }
        if let Some(t) = field(image, "type") {
            if !matches!(t, Json::Str(s) if s == "image") {
                return fail(22, "invalid image type");
            }
        }
        image_ref(field(image, "ref"))?;
        optional_enum(field(image, "detail"), IMAGE_DETAILS, "invalid image detail")?;
        optional_enum(
            field(image, "resolution"),
            MEDIA_RESOLUTIONS,
            "invalid media resolution",
        )?;
        let data = w::string(w::need(image, "data")?)?;
        if data.is_empty() || !base64(data) {
            return fail(22, "invalid image base64");
        }
        let mime = w::string(w::need(image, "mimeType")?)?;
        if !IMAGE_MIMES.contains(&mime) {
            return fail(22, "invalid image MIME type");
        }
    }
    Ok(())
}

fn optional_images(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let items = w::array(v)?;
    if items.len() > 128 {
        return fail(22, "too many images");
    }
    check_images(items)
}

fn media_item(item: &Json) -> CoreResult<()> {
    let fields = w::object(item)?;
    let kind_text = w::string(w::need(item, "type")?)?;
    let data = field(item, "data");
    let uri = field(item, "uri");
    if data.is_some() == uri.is_some() {
        return fail(22, "media item requires exactly one of data or uri");
    }
    if let Some(d) = data {
        let raw = w::string(d)?;
        if raw.is_empty() || !base64(raw) {
            return fail(22, "invalid media base64");
        }
    }
    if let Some(u) = uri {
        media_uri(u)?;
    }
    let mime = w::string(w::need(item, "mimeType")?)?;
    match kind_text {
        "image" => {
            if !w::only(
                fields,
                &[
                    "type",
                    "data",
                    "uri",
                    "mimeType",
                    "ref",
                    "detail",
                    "resolution",
                ],
            ) {
                return fail(22, "unknown media field");
            }
            if !GEMINI_IMAGE_MIMES.contains(&mime) {
                return fail(22, "invalid image MIME type");
            }
            image_ref(field(item, "ref"))?;
            optional_enum(field(item, "detail"), IMAGE_DETAILS, "invalid image detail")?;
            optional_enum(
                field(item, "resolution"),
                MEDIA_RESOLUTIONS,
                "invalid media resolution",
            )
        }
        "audio" => {
            if !w::only(
                fields,
                &[
                    "type",
                    "data",
                    "uri",
                    "mimeType",
                    "channels",
                    "sampleRate",
                    "processing",
                ],
            ) {
                return fail(22, "unknown media field");
            }
            if !AUDIO_MIMES.contains(&mime) {
                return fail(22, "invalid audio MIME type");
            }
            if let Some(ch) = field(item, "channels") {
                positive_int(ch, 256, "invalid audio channels")?;
            }
            if let Some(sr) = field(item, "sampleRate") {
                positive_int(sr, 1_000_000, "invalid audio sampleRate")?;
            }
            audio_processing(field(item, "processing"))
        }
        "video" => {
            if !w::only(
                fields,
                &[
                    "type",
                    "data",
                    "uri",
                    "mimeType",
                    "resolution",
                    "processing",
                    "name",
                ],
            ) {
                return fail(22, "unknown media field");
            }
            if !VIDEO_MIMES.contains(&mime) {
                return fail(22, "invalid video MIME type");
            }
            optional_enum(
                field(item, "resolution"),
                MEDIA_RESOLUTIONS,
                "invalid media resolution",
            )?;
            video_processing(field(item, "processing"))?;
            optional_string(field(item, "name"), 256)
        }
        "document" => {
            if !w::only(
                fields,
                &[
                    "type",
                    "data",
                    "uri",
                    "mimeType",
                    "resolution",
                    "processing",
                ],
            ) {
                return fail(22, "unknown media field");
            }
            if !DOCUMENT_MIMES.contains(&mime) {
                return fail(22, "invalid document MIME type");
            }
            optional_enum(
                field(item, "resolution"),
                MEDIA_RESOLUTIONS,
                "invalid media resolution",
            )?;
            document_processing(field(item, "processing"))
        }
        _ => fail(22, "invalid media type"),
    }
}

fn optional_media(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let items = w::array(v)?;
    if items.len() > 128 {
        return fail(22, "too many media items");
    }
    for item in items {
        media_item(item)?;
    }
    Ok(())
}

fn question_images(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    let items = w::array(v)?;
    if items.len() > 128 {
        return fail(22, "too many question images");
    }
    for image in items {
        let fields = w::object(image)?;
        if !w::only(fields, &["type", "data", "uri", "mimeType", "detail"]) {
            return fail(22, "unknown question image field");
        }
        if let Some(t) = field(image, "type") {
            if !matches!(t, Json::Str(s) if s == "image") {
                return fail(22, "invalid image type");
            }
        }
        let data = field(image, "data");
        let uri = field(image, "uri");
        if data.is_some() == uri.is_some() {
            return fail(22, "question image requires exactly one of data or uri");
        }
        if let Some(d) = data {
            let raw = w::string(d)?;
            if raw.is_empty() || !base64(raw) {
                return fail(22, "invalid image base64");
            }
            let mime = w::string(w::need(image, "mimeType")?)?;
            if !IMAGE_MIMES.contains(&mime) {
                return fail(22, "invalid image MIME type");
            }
        } else if let Some(u) = uri {
            media_uri(u)?;
            if let Some(m) = field(image, "mimeType") {
                if !IMAGE_MIMES.contains(&w::string(m)?) {
                    return fail(22, "invalid image MIME type");
                }
            }
        }
        optional_enum(field(image, "detail"), IMAGE_DETAILS, "invalid image detail")?;
    }
    Ok(())
}

fn check_question_kind(k: &str, q: &Json) -> CoreResult<()> {
    if k == "boolean" {
        return w::noul_criteria(field(q, "criteria"));
    }
    if k == "box" {
        if field(q, "criteria").is_some() {
            return fail(22, "Box questions take no criteria");
        }
        return Ok(());
    }
    if k == "score" {
        let items = w::array(w::need(q, "criteria")?)?;
        if (2..=255).contains(&items.len()) && items.iter().all(w::description) {
            return Ok(());
        }
        return fail(22, "invalid Score criteria");
    }
    w::question_kind(k, q)
}

fn check_question(q: &Json) -> CoreResult<()> {
    let fields = w::object(q)?;
    if !w::only(fields, &["type", "instructions", "criteria", "images"]) {
        return fail(22, "unknown question field");
    }
    if !w::description(w::need(q, "instructions")?) {
        return fail(22, "invalid instructions");
    }
    let k = kind(w::string(w::need(q, "type")?)?);
    check_question_kind(k, q)?;
    question_images(field(q, "images"))
}

pub const REQUEST_FIELDS: &[&str] = &[
    "state",
    "questions",
    "images",
    "media",
    "model",
    "provider",
    "profile",
    "api",
    "endpoint",
    "allowLocal",
    "allowGenerated",
    "providerOptions",
    "temperature",
];

fn check_request(value: &Json) -> CoreResult<()> {
    codec::validate_with_limit(value, BYTES_MAX)?;
    let fields = w::object(value)?;
    if !w::only(fields, REQUEST_FIELDS) {
        return fail(22, "unknown decision request field");
    }
    if !w::description(w::need(value, "state")?) {
        return fail(22, "invalid decision state");
    }
    let qfields = w::object(w::need(value, "questions")?)?;
    if qfields.is_empty() || qfields.len() > 128 {
        return fail(22, "invalid question count");
    }
    for (id, q) in qfields {
        if !identifier(id, 128) {
            return fail(22, "invalid question id");
        }
        check_question(q)?;
    }
    optional_model(field(value, "model"))?;
    optional_string(field(value, "provider"), 128)?;
    optional_profile(field(value, "profile"))?;
    optional_string(field(value, "api"), 128)?;
    optional_string(field(value, "endpoint"), 4096)?;
    optional_bool(field(value, "allowLocal"))?;
    optional_bool(field(value, "allowGenerated"))?;
    optional_temperature(field(value, "temperature"))?;
    check_options(field(value, "providerOptions"))?;
    optional_images(field(value, "images"))?;
    optional_media(field(value, "media"))?;
    Ok(())
}

pub fn validate_request(value: &Json) -> CoreResult<Json> {
    check_request(value)?;
    Ok(value.clone())
}

pub fn request(text: &str) -> CoreResult<Json> {
    let val = codec::read_with_limit(text, BYTES_MAX)?;
    check_request(&val)?;
    Ok(val)
}

pub fn optional_member(key: &str, value: Option<&Json>) -> Vec<Member> {
    match value {
        None => Vec::new(),
        Some(v) => vec![(key.to_string(), v.clone())],
    }
}

fn no_option(value: Option<&Json>) -> CoreResult<()> {
    if value.is_some() {
        fail(22, "option unsupported by decision API")
    } else {
        Ok(())
    }
}

fn text_of(value: &Json) -> CoreResult<String> {
    match value {
        Json::Str(s) => Ok(s.clone()),
        other => codec::encode_with_limit(other, BYTES_MAX),
    }
}

fn boolean_wire_kind(api: &str) -> &'static str {
    match api {
        "system-one" | "llama-system-one" | "cloudflare" | "gemini-decisions" => "noul",
        "openai-decisions" => "predicate",
        _ => "boolean",
    }
}

fn wire_kind<'a>(k: &'a str, api: &str) -> &'a str {
    if k == "boolean" {
        boolean_wire_kind(api)
    } else {
        k
    }
}

fn no_question_images(fields: &[Member], message: &str) -> CoreResult<()> {
    for (_, q) in fields {
        if let Some(imgs) = field(q, "images") {
            if !w::array(imgs)?.is_empty() {
                return fail(22, message);
            }
        }
    }
    Ok(())
}

fn standard_questions(fields: &[Member], api: &str) -> CoreResult<Vec<Member>> {
    no_question_images(
        fields,
        "Per-question images are supported only by direct openai-decisions",
    )?;
    let mut out = Vec::with_capacity(fields.len());
    for (id, q) in fields {
        let k = kind(w::string(w::need(q, "type")?)?);
        if k == "score" && w::array(w::need(q, "criteria")?)?.len() > 10 {
            return fail(22, "invalid Score criteria");
        }
        let instruction = w::need(q, "instructions")?.clone();
        let mut qm = vec![
            ("type".to_string(), Json::Str(wire_kind(k, api).to_string())),
            ("instructions".to_string(), instruction),
        ];
        qm.extend(optional_member("criteria", field(q, "criteria")));
        out.push((id.clone(), Json::Obj(qm)));
    }
    Ok(out)
}

fn openai_criteria(k: &str, q: &Json) -> CoreResult<Vec<Member>> {
    if k == "choice" {
        let fields = w::object(w::need(q, "criteria")?)?;
        if !(2..=255).contains(&fields.len()) {
            return fail(22, "OpenAI choice requires 2..255 options");
        }
        let mut choices = Vec::with_capacity(fields.len());
        for (id, d) in fields {
            let mut m = vec![("value".to_string(), Json::Str(id.clone()))];
            if !matches!(d, Json::Null) {
                m.push(("description".to_string(), Json::Str(text_of(d)?)));
            }
            choices.push(Json::Obj(m));
        }
        return Ok(vec![("choices".to_string(), Json::Arr(choices))]);
    }
    if k == "score" {
        let items = w::array(w::need(q, "criteria")?)?;
        if !(2..=10).contains(&items.len()) {
            return fail(22, "invalid Score criteria");
        }
        let mut levels = Vec::with_capacity(items.len());
        for (i, item) in items.iter().enumerate() {
            levels.push(Json::Obj(vec![
                ("label".to_string(), Json::Str(i.to_string())),
                ("description".to_string(), Json::Str(text_of(item)?)),
            ]));
        }
        return Ok(vec![("levels".to_string(), Json::Arr(levels))]);
    }
    Ok(Vec::new())
}

fn openai_instruction(
    instruction: &Json,
    k: &str,
    criteria: Option<&Json>,
) -> CoreResult<String> {
    if k == "boolean" {
        if let Some(c) = criteria {
            return text_of(&Json::Obj(vec![
                ("instructions".to_string(), instruction.clone()),
                ("criteria".to_string(), c.clone()),
            ]));
        }
    }
    text_of(instruction)
}

fn openai_image_part(image: &Json) -> CoreResult<Json> {
    let image_url = if let Some(data) = field(image, "data") {
        let mime = w::string(w::need(image, "mimeType")?)?;
        if !IMAGE_MIMES.contains(&mime) {
            return fail(22, "unsupported OpenAI image MIME");
        }
        format!("data:{};base64,{}", mime, w::string(data)?)
    } else {
        w::string(w::need(image, "uri")?)?.to_string()
    };
    let mut m = vec![
        ("type".to_string(), Json::Str("input_image".to_string())),
        ("image_url".to_string(), Json::Str(image_url)),
    ];
    if let Some(detail) = field(image, "detail") {
        m.push(("detail".to_string(), detail.clone()));
    }
    Ok(Json::Obj(m))
}

fn openai_questions(fields: &[Member], allow_question_images: bool) -> CoreResult<Vec<Json>> {
    let mut out = Vec::with_capacity(fields.len());
    for (id, q) in fields {
        let k = kind(w::string(w::need(q, "type")?)?);
        let instruction = w::need(q, "instructions")?;
        let instr_text = openai_instruction(instruction, k, field(q, "criteria"))?;
        let q_img_items = match field(q, "images") {
            None => &[][..],
            Some(v) => w::array(v)?,
        };
        if !q_img_items.is_empty() && !allow_question_images {
            return fail(
                22,
                "Per-question images are supported only by direct openai-decisions",
            );
        }
        let instructions_value = if q_img_items.is_empty() {
            Json::Str(instr_text)
        } else {
            let mut parts = Vec::with_capacity(1 + q_img_items.len());
            parts.push(Json::Obj(vec![
                ("type".to_string(), Json::Str("input_text".to_string())),
                ("text".to_string(), Json::Str(instr_text)),
            ]));
            for img in q_img_items {
                parts.push(openai_image_part(img)?);
            }
            Json::Arr(parts)
        };
        let mut m = vec![
            ("name".to_string(), Json::Str(id.clone())),
            (
                "type".to_string(),
                Json::Str(wire_kind(k, "openai-decisions").to_string()),
            ),
            ("instructions".to_string(), instructions_value),
        ];
        m.extend(openai_criteria(k, q)?);
        out.push(Json::Obj(m));
    }
    Ok(out)
}

fn openai_input(
    state: &Json,
    imgs: Option<&Json>,
    media: Option<&Json>,
    use_input_json: bool,
) -> CoreResult<Json> {
    let mut parts = Vec::new();
    if let Some(im) = imgs {
        for item in w::array(im)? {
            parts.push(openai_image_part(item)?);
        }
    }
    let mut has_media_parts = false;
    if let Some(m) = media {
        for item in w::array(m)? {
            if w::string(w::need(item, "type")?)? != "image" {
                return fail(22, "non-image media unsupported by decision API");
            }
            parts.push(openai_image_part(item)?);
            has_media_parts = true;
        }
    }
    if use_input_json {
        let valid_json_input = match state {
            Json::Obj(_) => true,
            Json::Arr(items) => items.iter().all(|i| matches!(i, Json::Obj(_))),
            _ => false,
        };
        if !valid_json_input {
            return fail(
                22,
                "OpenAI inputJson requires state to be an object or array of objects",
            );
        }
        codec::encode_with_limit(state, 262_144)?;
        let mut content = Vec::with_capacity(1 + parts.len());
        content.push(Json::Obj(vec![
            ("type".to_string(), Json::Str("input_json".to_string())),
            ("data".to_string(), state.clone()),
        ]));
        content.extend(parts);
        return Ok(Json::Arr(vec![Json::Obj(vec![
            ("role".to_string(), Json::Str("user".to_string())),
            ("content".to_string(), Json::Arr(content)),
        ])]));
    }
    let state_text = text_of(state)?;
    if imgs.is_none() && !has_media_parts {
        return Ok(Json::Str(state_text));
    }
    let mut content = Vec::with_capacity(1 + parts.len());
    content.push(Json::Obj(vec![
        ("type".to_string(), Json::Str("input_text".to_string())),
        ("text".to_string(), Json::Str(state_text)),
    ]));
    content.extend(parts);
    Ok(Json::Arr(vec![Json::Obj(vec![
        ("role".to_string(), Json::Str("user".to_string())),
        ("content".to_string(), Json::Arr(content)),
    ])]))
}

fn combined_inline_images(req: &Json, allow_wide_mimes: bool) -> CoreResult<Option<Vec<Json>>> {
    let imgs = field(req, "images");
    let media = field(req, "media");
    let mut from_media = Vec::new();
    if let Some(m) = media {
        for item in w::array(m)? {
            if w::string(w::need(item, "type")?)? != "image" {
                return fail(22, "non-image media unsupported by decision API");
            }
            if field(item, "uri").is_some() {
                return fail(22, "media URI unsupported by decision API");
            }
            if !allow_wide_mimes && !IMAGE_MIMES.contains(&w::string(w::need(item, "mimeType")?)?) {
                return fail(22, "invalid image MIME type");
            }
            from_media.push(item.clone());
        }
    }
    if imgs.is_none() && from_media.is_empty() {
        return Ok(None);
    }
    let mut all = match imgs {
        None => Vec::new(),
        Some(v) => w::array(v)?.to_vec(),
    };
    all.extend(from_media);
    if all.len() > 128 {
        return fail(22, "too many images");
    }
    Ok(Some(all))
}

fn no_images(items: Option<&[Json]>) -> CoreResult<()> {
    match items {
        None | Some([]) => Ok(()),
        Some(_) => fail(22, "images unsupported by decision API"),
    }
}

fn cloudflare_model(model: &str) -> CoreResult<&'static str> {
    match model {
        "@cf/cloudflare/clef" | "clef" => Ok("clef"),
        "@cf/cloudflare/clef-flash" | "clef-flash" => Ok("clef-flash"),
        _ => fail(22, "unsupported Cloudflare decision model"),
    }
}

fn cloudflare_id(s: &str) -> bool {
    s.bytes()
        .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'.' | b'-'))
}

fn cloudflare_questions(fields: &[Member]) -> CoreResult<()> {
    for (id, q) in fields {
        if !(w::label(id, 100) && cloudflare_id(id)) {
            return fail(22, "invalid Cloudflare question id");
        }
        let instr = w::need(q, "instructions")?;
        let instr_ok = match instr {
            Json::Str(s) => !s.is_empty(),
            other => w::description(other),
        };
        if !instr_ok {
            return fail(22, "invalid Cloudflare instructions");
        }
        if w::string(w::need(q, "type")?)? == "choice"
            && w::object(w::need(q, "criteria")?)?.len() < 2
        {
            return fail(22, "Cloudflare choice requires two options");
        }
    }
    Ok(())
}

pub fn decoded_bytes(data: &str) -> usize {
    let pad = if data.ends_with("==") {
        2
    } else if data.ends_with('=') {
        1
    } else {
        0
    };
    ((cp_length(data) / 4) * 3).saturating_sub(pad)
}

fn flat_image_rows(
    items: &[Json],
    mut remaining: usize,
    type_key: &str,
    label: &str,
) -> CoreResult<Vec<Json>> {
    let mut rows = Vec::with_capacity(items.len());
    for image in items {
        let data = w::string(w::need(image, "data")?)?;
        let mime = w::string(w::need(image, "mimeType")?)?;
        if !matches!(mime, "image/png" | "image/jpeg" | "image/webp") {
            return fail(22, format!("unsupported {} image MIME", label));
        }
        let n = decoded_bytes(data);
        if n > 4_194_304 || n > remaining {
            return fail(22, format!("{} decoded image byte limit", label));
        }
        remaining -= n;
        rows.push(Json::Obj(vec![
            (type_key.to_string(), Json::Str(mime.to_string())),
            ("base64".to_string(), Json::Str(data.to_string())),
        ]));
    }
    Ok(rows)
}

fn flat_images(
    items: Option<&[Json]>,
    type_key: &str,
    label: &str,
) -> CoreResult<Vec<Member>> {
    let Some(list) = items else {
        return Ok(Vec::new());
    };
    if list.len() > 4 {
        return fail(22, format!("{} image count limit", label));
    }
    let rows = flat_image_rows(list, 8_388_608, type_key, label)?;
    Ok(vec![("images".to_string(), Json::Arr(rows))])
}

const CLEF_MODELS: &[&str] = &[
    "clef",
    "clef-flash",
    "@cf/cloudflare/clef",
    "@cf/cloudflare/clef-flash",
];

fn cloudflare_body(state: &Json, qs: &[Member], req: &Json, model: &str) -> CoreResult<String> {
    no_option(field(req, "providerOptions"))?;
    let combined = combined_inline_images(req, false)?;
    if CLEF_MODELS.contains(&model) {
        let selector = cloudflare_model(model)?;
        if qs.len() > 64 {
            return fail(22, "Cloudflare question count limit");
        }
        cloudflare_questions(qs)?;
        let questions = standard_questions(qs, "cloudflare")?;
        let imgs = flat_images(combined.as_deref(), "content_type", "Cloudflare")?;
        let mut fields = vec![
            ("model".to_string(), Json::Str(selector.to_string())),
            ("state".to_string(), state.clone()),
            ("questions".to_string(), Json::Obj(questions)),
        ];
        fields.extend(imgs);
        codec::encode_with_limit(&Json::Obj(fields), 13_631_488)
    } else {
        no_images(combined.as_deref())?;
        let questions = standard_questions(qs, "cloudflare")?;
        let input = Json::Obj(vec![
            ("state".to_string(), state.clone()),
            ("questions".to_string(), Json::Obj(questions)),
        ]);
        codec::encode_with_limit(
            &Json::Obj(vec![
                ("model".to_string(), Json::Str(model.to_string())),
                ("input".to_string(), input),
            ]),
            BYTES_MAX,
        )
    }
}

fn llama_body(state: &Json, qs: &[Member], req: &Json, model: &str) -> CoreResult<String> {
    no_option(field(req, "providerOptions"))?;
    let questions = standard_questions(qs, "llama-system-one")?;
    let mut fields = vec![
        ("model".to_string(), Json::Str(model.to_string())),
        ("state".to_string(), state.clone()),
        ("questions".to_string(), Json::Obj(questions)),
    ];
    if let Some(items) = combined_inline_images(req, false)? {
        let mut urls = Vec::with_capacity(items.len());
        for image in &items {
            let data = w::string(w::need(image, "data")?)?;
            let mime = w::string(w::need(image, "mimeType")?)?;
            urls.push(Json::Str(format!("data:{};base64,{}", mime, data)));
        }
        fields.push(("images".to_string(), Json::Arr(urls)));
    }
    codec::encode_with_limit(&Json::Obj(fields), BYTES_MAX)
}

fn provider_name(value: Option<&Json>) -> &str {
    match value {
        Some(Json::Str(s)) => s.as_str(),
        _ => "",
    }
}

pub fn typesafe_route(provider: &str, api: &str) -> bool {
    provider == "typesafe" && api == "system-one"
}

fn standard_options(
    value: Option<&Json>,
    provider: &str,
    api: &str,
) -> CoreResult<Vec<Member>> {
    let Some(v) = value else {
        return Ok(Vec::new());
    };
    if typesafe_route(provider, api) {
        let fields = w::object(v)?;
        if !w::only(fields, &["longContext"]) {
            return fail(22, "unsupported TypeSafe option");
        }
        optional_bool(field(v, "longContext"))?;
        return Ok(Vec::new());
    }
    let key = if api == "vercel-evaluate" {
        "providerOptions"
    } else if provider == "openrouter" {
        "provider"
    } else if matches!(provider, "vercel" | "vercel-evaluate" | "vercel-decisions") {
        "providerOptions"
    } else {
        return fail(22, "providerOptions unsupported by decision provider");
    };
    Ok(vec![(key.to_string(), v.clone())])
}

fn openai_cache_options(value: Option<&Json>) -> CoreResult<()> {
    let Some(v) = value else { return Ok(()) };
    if matches!(v, Json::Null) {
        return Ok(());
    }
    let fields = w::object(v)?;
    if !w::only(fields, &["mode", "ttl"]) {
        return fail(22, "unsupported OpenAI prompt_cache_options field");
    }
    if let Some(m) = field(v, "mode") {
        if !matches!(m, Json::Null) {
            optional_enum(
                Some(m),
                &["implicit", "explicit"],
                "invalid OpenAI prompt_cache_options mode",
            )?;
        }
    }
    optional_enum(
        field(v, "ttl"),
        &["30m"],
        "invalid OpenAI prompt_cache_options ttl",
    )
}

fn openai_options(
    value: Option<&Json>,
    provider: &str,
) -> CoreResult<(Vec<Member>, bool)> {
    if provider == "vercel-decisions" {
        return Ok((optional_member("providerOptions", value), false));
    }
    let Some(v) = value else {
        return Ok((Vec::new(), false));
    };
    let fields = w::object(v)?;
    if !w::only(
        fields,
        &[
            "safety_identifier",
            "prompt_cache_key",
            "prompt_cache_options",
            "inputJson",
        ],
    ) {
        return fail(22, "unsupported OpenAI decision option");
    }
    if let Some(s) = field(v, "safety_identifier") {
        if !matches!(s, Json::Null) {
            optional_string(Some(s), 128)?;
        }
    }
    if let Some(k) = field(v, "prompt_cache_key") {
        if !matches!(k, Json::Null) {
            optional_string(Some(k), 64)?;
        }
    }
    openai_cache_options(field(v, "prompt_cache_options"))?;
    let ij = field(v, "inputJson");
    optional_bool(ij)?;
    let input_json = matches!(ij, Some(Json::Bool(true)));
    let extras = fields
        .iter()
        .filter(|(name, _)| name != "inputJson")
        .cloned()
        .collect();
    Ok((extras, input_json))
}

fn gemini_question_id(id: &str) -> bool {
    (1..=64).contains(&id.len())
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
}

fn gemini_choice_key(key: &str) -> bool {
    !key.is_empty()
        && cp_length(key) <= 128
        && string_cost(key, 512).is_some()
        && clean(key)
        && !key.starts_with(' ')
        && !key.ends_with(' ')
        && !key.chars().any(|c| c.is_whitespace() && c != ' ')
}

fn gemini_noul_criteria(value: Option<&Json>) -> CoreResult<Vec<Member>> {
    let Some(v) = value else {
        return Ok(Vec::new());
    };
    let fields = w::object(v)?;
    let mut mapped = Vec::new();
    for (k, val) in fields {
        if k == "true" {
            mapped.push(("true_description".to_string(), Json::Str(text_of(val)?)));
        } else if k == "false" {
            mapped.push(("false_description".to_string(), Json::Str(text_of(val)?)));
        }
    }
    if mapped.is_empty() {
        Ok(Vec::new())
    } else {
        Ok(vec![("criteria".to_string(), Json::Obj(mapped))])
    }
}

fn gemini_questions(qs: &[Member]) -> CoreResult<Vec<Member>> {
    no_question_images(qs, "Gemini question instructions are text-only")?;
    let mut out = Vec::with_capacity(qs.len());
    for (id, q) in qs {
        if !gemini_question_id(id) {
            return fail(22, "invalid Gemini question id");
        }
        let k = kind(w::string(w::need(q, "type")?)?);
        let instr = text_of(w::need(q, "instructions")?)?;
        if instr.is_empty() {
            return fail(22, "invalid Gemini instructions");
        }
        match k {
            "boolean" => {
                let mut m = vec![
                    ("type".to_string(), Json::Str("noul".to_string())),
                    ("instructions".to_string(), Json::Str(instr)),
                ];
                m.extend(gemini_noul_criteria(field(q, "criteria"))?);
                out.push((id.clone(), Json::Obj(m)));
            }
            "choice" => {
                let fields = w::object(w::need(q, "criteria")?)?;
                if !(2..=255).contains(&fields.len()) {
                    return fail(22, "Gemini choice requires 2..255 options");
                }
                let mut mapped = Vec::with_capacity(fields.len());
                for (opt, desc) in fields {
                    if !gemini_choice_key(opt) {
                        return fail(22, "invalid Gemini choice key");
                    }
                    let d = if matches!(desc, Json::Null) {
                        String::new()
                    } else {
                        text_of(desc)?
                    };
                    mapped.push((opt.clone(), Json::Str(d)));
                }
                out.push((
                    id.clone(),
                    Json::Obj(vec![
                        ("type".to_string(), Json::Str("choice".to_string())),
                        ("instructions".to_string(), Json::Str(instr)),
                        ("criteria".to_string(), Json::Obj(mapped)),
                    ]),
                ));
            }
            "score" => {
                let items = w::array(w::need(q, "criteria")?)?;
                if !(2..=255).contains(&items.len()) {
                    return fail(22, "Gemini score requires 2..255 levels");
                }
                let mut mapped = Vec::with_capacity(items.len());
                for item in items {
                    let s = text_of(item)?;
                    if s.is_empty() {
                        return fail(22, "Gemini score level must not be empty");
                    }
                    mapped.push(Json::Str(s));
                }
                out.push((
                    id.clone(),
                    Json::Obj(vec![
                        ("type".to_string(), Json::Str("score".to_string())),
                        ("instructions".to_string(), Json::Str(instr)),
                        ("criteria".to_string(), Json::Arr(mapped)),
                    ]),
                ));
            }
            _ => return fail(22, "unsupported Gemini question type"),
        }
    }
    Ok(out)
}

fn gemini_media_block(item: &Json) -> CoreResult<Json> {
    let kind_text = match field(item, "type") {
        None => "image",
        Some(t) => w::string(t)?,
    };
    let mut base = vec![("type".to_string(), Json::Str(kind_text.to_string()))];
    if let Some(d) = field(item, "data") {
        base.push(("data".to_string(), d.clone()));
    }
    if let Some(u) = field(item, "uri") {
        base.push(("uri".to_string(), u.clone()));
    }
    base.push(("mime_type".to_string(), w::need(item, "mimeType")?.clone()));
    match kind_text {
        "image" => {
            base.extend(optional_member("resolution", field(item, "resolution")));
        }
        "audio" => {
            base.extend(optional_member("channels", field(item, "channels")));
            base.extend(optional_member("sample_rate", field(item, "sampleRate")));
            base.extend(optional_member("processing", field(item, "processing")));
        }
        "video" => {
            base.extend(optional_member("resolution", field(item, "resolution")));
            base.extend(optional_member("processing", field(item, "processing")));
            base.extend(optional_member("name", field(item, "name")));
        }
        _ => {
            base.extend(optional_member("resolution", field(item, "resolution")));
            base.extend(optional_member("processing", field(item, "processing")));
        }
    }
    Ok(Json::Obj(base))
}

fn gemini_body(state: &Json, qs: &[Member], req: &Json, model: &str) -> CoreResult<String> {
    no_option(field(req, "providerOptions"))?;
    let mut blocks = Vec::new();
    if let Some(imgs) = field(req, "images") {
        for img in w::array(imgs)? {
            blocks.push(gemini_media_block(img)?);
        }
    }
    if let Some(media) = field(req, "media") {
        for item in w::array(media)? {
            blocks.push(gemini_media_block(item)?);
        }
    }
    let state_text = text_of(state)?;
    let input = if blocks.is_empty() {
        if state_text.is_empty() {
            return fail(22, "Gemini input must not be empty");
        }
        Json::Str(state_text)
    } else {
        let mut all = Vec::with_capacity(1 + blocks.len());
        if !state_text.is_empty() {
            all.push(Json::Obj(vec![
                ("type".to_string(), Json::Str("text".to_string())),
                ("text".to_string(), Json::Str(state_text)),
            ]));
        }
        all.extend(blocks);
        Json::Arr(all)
    };
    let questions = gemini_questions(qs)?;
    codec::encode_with_limit(
        &Json::Obj(vec![
            ("model".to_string(), Json::Str(model.to_string())),
            ("input".to_string(), input),
            ("questions".to_string(), Json::Obj(questions)),
        ]),
        BYTES_MAX,
    )
}

fn has_box(qs: &[Member]) -> bool {
    qs.iter()
        .any(|(_, q)| kind(provider_name(field(q, "type"))) == "box")
}

fn typesafe_assets(items: Option<&[Json]>, qs: &[Member]) -> CoreResult<Vec<Member>> {
    let list = items.unwrap_or(&[]);
    if has_box(qs) && list.is_empty() {
        return fail(22, "Box questions need an image");
    }
    if list.is_empty() {
        return Ok(Vec::new());
    }
    let mut seen: Vec<&str> = Vec::with_capacity(list.len());
    let mut budget = 65_536usize;
    let mut rows = Vec::with_capacity(list.len());
    for image in list {
        let Some(Json::Str(r)) = field(image, "ref") else {
            return fail(
                22,
                "TypeSafe images need a ref that appears in the state, instructions or criteria",
            );
        };
        if seen.contains(&r.as_str()) {
            return fail(22, "duplicate TypeSafe image ref");
        }
        let Some(left) = string_cost(r, budget) else {
            return fail(22, "TypeSafe image refs exceed 65536 bytes");
        };
        let data = w::string(w::need(image, "data")?)?;
        let mime = w::string(w::need(image, "mimeType")?)?;
        let fmt = match mime {
            "image/png" => "png",
            "image/jpeg" => "jpg",
            _ => return fail(22, "unsupported TypeSafe image MIME"),
        };
        seen.push(r.as_str());
        budget = left;
        rows.push((
            r.clone(),
            Json::Obj(vec![
                ("type".to_string(), Json::Str("image".to_string())),
                ("format".to_string(), Json::Str(fmt.to_string())),
                ("data_base64".to_string(), Json::Str(data.to_string())),
            ]),
        ));
    }
    Ok(vec![("assets".to_string(), Json::Obj(rows))])
}

fn native_body(req: &Json, api: &str, model: &str) -> CoreResult<String> {
    no_option(field(req, "temperature"))?;
    let state = w::need(req, "state")?;
    let qs = w::object(w::need(req, "questions")?)?;
    match api {
        "cloudflare" => cloudflare_body(state, qs, req, model),
        "llama-system-one" => llama_body(state, qs, req, model),
        "gemini-decisions" => gemini_body(state, qs, req, model),
        "openai-decisions" => {
            let provider = provider_name(field(req, "provider"));
            let (extras, input_json) = openai_options(field(req, "providerOptions"), provider)?;
            let input = openai_input(state, field(req, "images"), field(req, "media"), input_json)?;
            let questions = openai_questions(qs, provider != "vercel-decisions")?;
            let mut fields = vec![
                ("model".to_string(), Json::Str(model.to_string())),
                ("input".to_string(), input),
                ("questions".to_string(), Json::Arr(questions)),
            ];
            fields.extend(extras);
            codec::encode_with_limit(&Json::Obj(fields), BYTES_MAX)
        }
        "system-one" | "vercel-evaluate" => {
            let provider = if api == "system-one" {
                provider_name(field(req, "provider"))
            } else {
                ""
            };
            let subq = provider == "subq";
            let combined = combined_inline_images(req, false)?;
            let imgs = if provider == "subq" {
                flat_images(combined.as_deref(), "mediaType", "SubQ")?
            } else if provider == "typesafe" {
                typesafe_assets(combined.as_deref(), qs)?
            } else {
                no_images(combined.as_deref())?;
                Vec::new()
            };
            let questions = standard_questions(qs, api)?;
            let mut fields = vec![
                ("state".to_string(), state.clone()),
                ("questions".to_string(), Json::Obj(questions)),
                ("model".to_string(), Json::Str(model.to_string())),
            ];
            fields.extend(standard_options(
                field(req, "providerOptions"),
                provider_name(field(req, "provider")),
                api,
            )?);
            fields.extend(imgs);
            codec::encode_with_limit(
                &Json::Obj(fields),
                if subq { 13_631_488 } else { BYTES_MAX },
            )
        }
        _ => fail(22, "unsupported decision API"),
    }
}

fn generated_body(req: &Json, api: &str, model: &str) -> CoreResult<String> {
    let state = w::need(req, "state")?;
    let qs = w::need(req, "questions")?;
    no_question_images(
        w::object(qs)?,
        "Per-question images are supported only by direct openai-decisions",
    )?;
    let mut opt_fields = match field(req, "providerOptions") {
        None => Vec::new(),
        Some(v) => w::object(v)?.to_vec(),
    };
    if let Some(temp) = field(req, "temperature") {
        if api != "google" {
            return fail(22, "temperature unsupported by decision API");
        }
        if w::named(&opt_fields, "temperature") {
            return fail(22, "duplicate temperature option");
        }
        opt_fields.insert(0, ("temperature".to_string(), temp.clone()));
    }
    let combined = combined_inline_images(req, api == "google")?;
    let mut projected = vec![
        ("state".to_string(), state.clone()),
        ("questions".to_string(), qs.clone()),
        ("model".to_string(), Json::Str(model.to_string())),
        ("providerOptions".to_string(), Json::Obj(opt_fields)),
    ];
    if let Some(items) = combined {
        let mut stripped = Vec::with_capacity(items.len());
        for img in &items {
            let mut m = optional_member("type", field(img, "type"));
            m.push(("data".to_string(), w::need(img, "data")?.clone()));
            m.push(("mimeType".to_string(), w::need(img, "mimeType")?.clone()));
            stripped.push(Json::Obj(m));
        }
        projected.push(("images".to_string(), Json::Arr(stripped)));
    }
    generated::body(&Json::Obj(projected), api, model)
}

pub fn body(value: &Json, api: &str, model: &str) -> CoreResult<String> {
    check_request(value)?;
    optional_model(Some(&Json::Str(model.to_string())))?;
    let qfields = w::object(w::need(value, "questions")?)?;
    if has_box(qfields) && !typesafe_route(provider_name(field(value, "provider")), api) {
        return fail(22, "Box questions are supported only by TypeSafe");
    }
    if api == "anthropic" || api == "google" {
        generated_body(value, api, model)
    } else {
        native_body(value, api, model)
    }
}

pub fn headers(req: &Json, provider: &str, api: &str) -> Vec<String> {
    if !typesafe_route(provider, api) {
        return Vec::new();
    }
    let mut out = Vec::new();
    let has_imgs = matches!(field(req, "images"), Some(Json::Arr(a)) if !a.is_empty())
        || matches!(field(req, "media"), Some(Json::Arr(a)) if !a.is_empty());
    if has_imgs {
        out.push(TYPESAFE_IMAGES.to_string());
    }
    if let Some(opts) = field(req, "providerOptions") {
        if matches!(field(opts, "longContext"), Some(Json::Bool(true))) {
            out.push(TYPESAFE_LONG_CONTEXT.to_string());
        }
    }
    out
}

// ---- Usage ------------------------------------------------------------------

pub type Counts = Option<(u64, u64)>;

fn opt_count(value: Option<&Json>) -> CoreResult<Option<u64>> {
    match value {
        None | Some(Json::Null) => Ok(None),
        Some(v) => Ok(Some(w::scalar(v, 0, w::NAT_MAX)?)),
    }
}

fn usage_counts(u: &Json, input_key: &str, output_key: &str) -> CoreResult<Counts> {
    w::object(u)?;
    let i = opt_count(field(u, input_key))?;
    let o = opt_count(field(u, output_key))?;
    Ok(match (i, o) {
        (Some(a), Some(b)) => Some((a, b)),
        _ => None,
    })
}

pub fn maybe_usage(value: Option<&Json>, i: &str, o: &str) -> CoreResult<Counts> {
    match value {
        None | Some(Json::Null) => Ok(None),
        Some(u) => usage_counts(u, i, o),
    }
}

fn cloudflare_result<'a>(value: &'a Json) -> CoreResult<&'a Json> {
    let result = w::need(value, "result")?;
    match field(result, "state") {
        None => Ok(result),
        Some(Json::Str(s)) if s == "Completed" => w::need(result, "result"),
        Some(_) => fail(22, "Cloudflare decision not completed"),
    }
}

fn count_add(a: u64, b: u64) -> CoreResult<u64> {
    if a > w::NAT_MAX.saturating_sub(b) {
        fail(22, "usage overflow")
    } else {
        Ok(a + b)
    }
}

fn gemini_usage_of(u: Option<&Json>) -> CoreResult<(Counts, Json, Json)> {
    let Some(u) = u else {
        return Ok((None, Json::Null, Json::Null));
    };
    if matches!(u, Json::Null) {
        return Ok((None, Json::Null, Json::Null));
    }
    w::object(u)?;
    let raw_input = field(u, "total_input_tokens");
    let raw_output = field(u, "total_output_tokens");
    let i = opt_count(raw_input)?;
    let o_raw = opt_count(raw_output)?;
    let thought = opt_count(field(u, "total_thought_tokens"))?;
    let tool = opt_count(field(u, "total_tool_use_tokens"))?;
    let total = opt_count(field(u, "total_tokens"))?;
    if tool.is_some_and(|t| t != 0) {
        return fail(22, "indeterminate Gemini tool usage");
    }
    let inferred_zero = i.is_some()
        && o_raw.is_none()
        && thought.map_or(true, |t| t == 0)
        && total.map_or(true, |t| Some(t) == i);
    let base_out = if inferred_zero { Some(0) } else { o_raw };
    let o = match (base_out, thought) {
        (None, _) => None,
        (Some(b), None) => Some(b),
        (Some(b), Some(t)) => Some(count_add(b, t)?),
    };
    if let Some(t) = total {
        let (Some(iv), Some(ov)) = (i, o) else {
            return fail(22, "indeterminate Gemini usage total");
        };
        if count_add(iv, ov)? != t {
            return fail(22, "conflicting Gemini usage total");
        }
    }
    let output_json = if thought.is_some() && o.is_some() {
        Json::Num(o.unwrap().to_string())
    } else if inferred_zero {
        Json::Num("0".to_string())
    } else {
        raw_output.cloned().unwrap_or(Json::Null)
    };
    let counts = match (i, o) {
        (Some(a), Some(b)) => Some((a, b)),
        _ => None,
    };
    Ok((counts, raw_input.cloned().unwrap_or(Json::Null), output_json))
}

pub fn raw_usage(text: &str, api: &str) -> CoreResult<Counts> {
    let value = codec::read_with_limit(text, BYTES_MAX)?;
    w::object(&value)?;
    match api {
        "cloudflare" => maybe_usage(
            field(cloudflare_result(&value)?, "usage"),
            "input_tokens",
            "output_tokens",
        ),
        "vercel-evaluate" => maybe_usage(field(&value, "usage"), "inputTokens", "outputTokens"),
        "gemini-decisions" => Ok(gemini_usage_of(field(&value, "usage"))?.0),
        "google" | "anthropic" => {
            let u = generated::raw_usage(&value, api)?;
            usage_counts(&u, "input_tokens", "output_tokens")
        }
        "system-one" | "llama-system-one" | "openai-decisions" => {
            maybe_usage(field(&value, "usage"), "input_tokens", "output_tokens")
        }
        _ => fail(22, "unsupported decision API"),
    }
}

fn normalized_usage(value: Option<&Json>, i: &str, o: &str) -> CoreResult<Json> {
    let Some(u) = value else {
        return Ok(Json::Obj(vec![
            ("input_tokens".to_string(), Json::Null),
            ("output_tokens".to_string(), Json::Null),
        ]));
    };
    if matches!(u, Json::Null) {
        return Ok(Json::Obj(vec![
            ("input_tokens".to_string(), Json::Null),
            ("output_tokens".to_string(), Json::Null),
        ]));
    }
    usage_counts(u, i, o)?;
    Ok(Json::Obj(vec![
        (
            "input_tokens".to_string(),
            field(u, i).cloned().unwrap_or(Json::Null),
        ),
        (
            "output_tokens".to_string(),
            field(u, o).cloned().unwrap_or(Json::Null),
        ),
    ]))
}

fn response_usage(value: &Json, api: &str) -> CoreResult<Json> {
    if api == "vercel-evaluate" {
        return normalized_usage(field(value, "usage"), "inputTokens", "outputTokens");
    }
    if api == "gemini-decisions" {
        let (_, i_json, o_json) = gemini_usage_of(field(value, "usage"))?;
        return Ok(Json::Obj(vec![
            ("input_tokens".to_string(), i_json),
            ("output_tokens".to_string(), o_json),
        ]));
    }
    normalized_usage(field(value, "usage"), "input_tokens", "output_tokens")
}

// ---- Replies ----------------------------------------------------------------

fn unwrap_reply(value: &Json, api: &str) -> CoreResult<Json> {
    match api {
        "cloudflare" => {
            let s = w::need(value, "success")?;
            if !matches!(s, Json::Bool(true)) {
                return fail(22, "Cloudflare decision failed");
            }
            Ok(cloudflare_result(value)?.clone())
        }
        "anthropic" | "google" => generated::unwrap(value, api),
        "system-one"
        | "llama-system-one"
        | "openai-decisions"
        | "gemini-decisions"
        | "vercel-evaluate" => Ok(value.clone()),
        _ => fail(22, "unsupported decision API"),
    }
}

fn response_answers(value: &Json, api: &str) -> CoreResult<Json> {
    if api == "openai-decisions" {
        let items = w::array(value)?;
        let mut seen: Vec<&str> = Vec::with_capacity(items.len());
        let mut out = Vec::with_capacity(items.len());
        for a in items {
            let name = w::string(w::need(a, "name")?)?;
            if seen.contains(&name) {
                return fail(22, "duplicate answer name");
            }
            seen.push(name);
            out.push((name.to_string(), a.clone()));
        }
        Ok(Json::Obj(out))
    } else {
        Ok(Json::Obj(w::object(value)?.to_vec()))
    }
}

fn confidence_field(value: Option<&Json>) -> CoreResult<Vec<Member>> {
    let Some(v) = value else {
        return Ok(Vec::new());
    };
    w::probability(v)?;
    Ok(vec![("confidence".to_string(), v.clone())])
}

fn distribution_object(value: &Json, k: &str, api: &str) -> CoreResult<Json> {
    if api == "openai-decisions" {
        let items = w::array(value)?;
        let mut seen: Vec<String> = Vec::with_capacity(items.len());
        let mut out = Vec::with_capacity(items.len());
        for row in items {
            let val = w::need(row, "value")?;
            let key = if k == "score" {
                w::scalar(val, 0, 9)?.to_string()
            } else {
                w::string(val)?.to_string()
            };
            if seen.contains(&key) {
                return fail(22, "duplicate probability value");
            }
            let p = w::need(row, "probability")?.clone();
            seen.push(key.clone());
            out.push((key, p));
        }
        Ok(Json::Obj(out))
    } else {
        Ok(Json::Obj(w::object(value)?.to_vec()))
    }
}

fn probabilities_field(
    value: Option<&Json>,
    expected: &[Member],
    k: &str,
    api: &str,
) -> CoreResult<Vec<Member>> {
    let Some(v) = value else {
        return Ok(Vec::new());
    };
    let p = distribution_object(v, k, api)?;
    if w::object(&p)?.len() != expected.len() {
        return fail(22, "probability key count mismatch");
    }
    let sum = w::probability_sum(expected, &p)?;
    if !w::within_tolerance(&sum) {
        return fail(22, "probability mass outside tolerance");
    }
    Ok(vec![(
        "probabilities".to_string(),
        Json::Obj(w::ordered(expected, &p)?),
    )])
}

fn box_edges(value: &Json) -> CoreResult<Json> {
    let fields = w::object(value)?;
    if !w::only(fields, &["top", "bottom", "left", "right"]) {
        return fail(22, "unknown box edge");
    }
    let top = w::need(value, "top")?;
    let bottom = w::need(value, "bottom")?;
    let left = w::need(value, "left")?;
    let right = w::need(value, "right")?;
    let t = w::probability(top)?;
    let b = w::probability(bottom)?;
    let l = w::probability(left)?;
    let r = w::probability(right)?;
    if w::decimal_le(&b, &t) || w::decimal_le(&r, &l) {
        return fail(22, "empty or inverted box");
    }
    Ok(Json::Obj(vec![
        ("top".to_string(), top.clone()),
        ("bottom".to_string(), bottom.clone()),
        ("left".to_string(), left.clone()),
        ("right".to_string(), right.clone()),
    ]))
}

fn normalize_answer(q: &Json, a: &Json, api: &str) -> CoreResult<Json> {
    w::object(a)?;
    let actual = w::string(w::need(a, "type")?)?;
    if actual == "refusal" {
        return Ok(a.clone());
    }
    let k = kind(w::string(w::need(q, "type")?)?);
    if k != kind(actual) {
        return fail(22, "answer type mismatch");
    }
    match k {
        "boolean" => {
            let p = if actual == "noul" {
                w::need(a, "noul")?
            } else {
                w::need(a, "probability")?
            };
            w::probability(p)?;
            let mut m = vec![
                ("type".to_string(), Json::Str("boolean".to_string())),
                ("probability".to_string(), p.clone()),
            ];
            m.extend(confidence_field(field(a, "confidence"))?);
            Ok(Json::Obj(m))
        }
        "choice" => {
            let expected = w::object(w::need(q, "criteria")?)?;
            let selected = w::need(a, "choice")?;
            if !w::named(expected, w::string(selected)?) {
                return fail(22, "unknown selected choice");
            }
            let mut m = vec![
                ("type".to_string(), Json::Str("choice".to_string())),
                ("choice".to_string(), selected.clone()),
            ];
            m.extend(confidence_field(field(a, "confidence"))?);
            m.extend(probabilities_field(
                field(a, "probabilities"),
                expected,
                "choice",
                api,
            )?);
            Ok(Json::Obj(m))
        }
        "score" => {
            let levels = w::array(w::need(q, "criteria")?)?;
            let expected = w::indexed(levels);
            let score = w::need(a, "score")?;
            w::decimal(score, levels.len().saturating_sub(1) as u64)?;
            let mut m = vec![
                ("type".to_string(), Json::Str("score".to_string())),
                ("score".to_string(), score.clone()),
                ("legend".to_string(), Json::Obj(expected.clone())),
            ];
            m.extend(confidence_field(field(a, "confidence"))?);
            m.extend(probabilities_field(
                field(a, "probabilities"),
                &expected,
                "score",
                api,
            )?);
            Ok(Json::Obj(m))
        }
        "box" => {
            let edges = box_edges(w::need(a, "box")?)?;
            let mut m = vec![
                ("type".to_string(), Json::Str("box".to_string())),
                ("box".to_string(), edges),
            ];
            if let Some(c) = field(a, "confidence") {
                if !matches!(c, Json::Null) {
                    m.extend(confidence_field(Some(c))?);
                }
            }
            Ok(Json::Obj(m))
        }
        _ => fail(22, "unknown answer type"),
    }
}

fn gemini_feedback_refusal(value: &Json, qs: &[Member]) -> CoreResult<Option<Json>> {
    let Some(fb) = field(value, "prompt_feedback") else {
        return Ok(None);
    };
    if matches!(fb, Json::Null) {
        return Ok(None);
    }
    w::object(fb)?;
    let Some(reason) = field(fb, "block_reason") else {
        return Ok(None);
    };
    if matches!(reason, Json::Null) {
        return Ok(None);
    }
    if w::string(reason)?.is_empty() {
        return fail(22, "empty Gemini block reason");
    }
    let msg = match field(fb, "block_reason_message") {
        None | Some(Json::Null) => None,
        Some(m) => Some(w::string(m)?.to_string()),
    };
    if let Some(actual) = field(value, "answers") {
        if !w::object(actual)?.is_empty() {
            return fail(22, "ambiguous global refusal");
        }
    }
    let mut entries = Vec::with_capacity(qs.len());
    for (id, _) in qs {
        let mut r = vec![
            ("type".to_string(), Json::Str("refusal".to_string())),
            ("reason".to_string(), reason.clone()),
        ];
        if let Some(ref m) = msg {
            r.push(("message".to_string(), Json::Str(m.clone())));
        }
        entries.push((id.clone(), Json::Obj(r)));
    }
    Ok(Some(Json::Obj(entries)))
}

pub fn provenance(api: &str) -> &'static str {
    if api == "anthropic" || api == "google" {
        "generated"
    } else {
        "native"
    }
}

pub fn reply(
    text: &str,
    req: &Json,
    provider: &str,
    api: &str,
    model: &str,
) -> CoreResult<Json> {
    check_request(req)?;
    if !identifier(provider, 128) {
        return fail(22, "invalid resolved provider");
    }
    let raw = codec::read_with_limit(text, BYTES_MAX)?;
    let value = unwrap_reply(&raw, api)?;
    let usage = response_usage(&value, api)?;
    let returned_model = match field(&value, "model") {
        None => {
            let m = Json::Str(model.to_string());
            optional_model(Some(&m))?;
            m
        }
        Some(m) => {
            optional_model(Some(m))?;
            m.clone()
        }
    };
    let qfields = w::object(w::need(req, "questions")?)?;
    let actual = if api == "gemini-decisions" {
        match gemini_feedback_refusal(&value, qfields)? {
            Some(r) => r,
            None => response_answers(w::need(&value, "answers")?, api)?,
        }
    } else if let Some(refusal) = field(&value, "refusal") {
        if api != "anthropic" && api != "google" {
            return fail(22, "unexpected global refusal");
        }
        w::string(refusal)?;
        let raw_ans = w::need(&value, "answers")?;
        if !w::object(raw_ans)?.is_empty() {
            return fail(22, "ambiguous global refusal");
        }
        Json::Obj(
            qfields
                .iter()
                .map(|(id, _)| {
                    (
                        id.clone(),
                        Json::Obj(vec![
                            ("type".to_string(), Json::Str("refusal".to_string())),
                            ("reason".to_string(), refusal.clone()),
                        ]),
                    )
                })
                .collect(),
        )
    } else {
        response_answers(w::need(&value, "answers")?, api)?
    };
    let afields = w::object(&actual)?;
    if qfields.len() != afields.len() {
        return fail(22, "answer key count mismatch");
    }
    let mut safe = Vec::with_capacity(qfields.len());
    for (id, q) in qfields {
        safe.push((id.clone(), normalize_answer(q, w::need(&actual, id)?, api)?));
    }
    let result = Json::Obj(vec![
        ("provider".to_string(), Json::Str(provider.to_string())),
        ("api".to_string(), Json::Str(api.to_string())),
        ("model".to_string(), returned_model),
        ("answers".to_string(), Json::Obj(safe)),
        ("usage".to_string(), usage),
        (
            "provenance".to_string(),
            Json::Obj(vec![(
                "kind".to_string(),
                Json::Str(provenance(api).to_string()),
            )]),
        ),
        ("raw".to_string(), raw),
        ("rawJson".to_string(), Json::Str(text.to_string())),
    ]);
    codec::encode_with_limit(&result, BYTES_MAX)?;
    Ok(result)
}
