#include "jev_decision_core.h"

#include <stdlib.h>
#include <string.h>

static bool is_ascii_alnum(unsigned char b) {
    return (b >= '0' && b <= '9') ||
           (b >= 'A' && b <= 'Z') ||
           (b >= 'a' && b <= 'z');
}

static bool str_in_list(jev_str_t s, const char *const *list, size_t n) {
    for (size_t i = 0u; i < n; i++) {
        if (jev_str_eq_c(s, list[i])) return true;
    }
    return false;
}

static bool is_unicode_whitespace(uint32_t cp) {
    if ((cp >= 0x0009u && cp <= 0x000du) || cp == 0x0020u || cp == 0x0085u || cp == 0x00a0u) {
        return true;
    }
    if (cp == 0x1680u || (cp >= 0x2000u && cp <= 0x200au) ||
        cp == 0x2028u || cp == 0x2029u || cp == 0x202fu ||
        cp == 0x205fu || cp == 0x3000u) {
        return true;
    }
    return false;
}

jev_str_t jev_dec_wire_kind(jev_str_t value) {
    if (jev_str_eq_c(value, "bool") ||
        jev_str_eq_c(value, "noul") ||
        jev_str_eq_c(value, "predicate")) {
        return jev_str_c("boolean");
    }
    return value;
}

bool jev_dec_wire_clean(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b < 32u || b == 127u) return false;
    }
    return true;
}

bool jev_dec_wire_identifier(const char *s, size_t len, size_t limit) {
    return jev_dec_w_label(s, len, limit) && jev_dec_wire_clean(s, len);
}

bool jev_dec_wire_optional_model(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision model must be a string");
        return false;
    }
    if (value->u.s.len > 0u &&
        jev_text_cp_length(value->u.s.ptr, value->u.s.len) <= 256u &&
        jev_dec_wire_clean(value->u.s.ptr, value->u.s.len)) {
        return true;
    }
    jev_err_set(err, 22, "Invalid decision target model");
    return false;
}

bool jev_dec_wire_optional_string(const jev_json_t *value, size_t limit, jev_err_t *err) {
    if (!value) return true;
    jev_str_t s;
    if (!jev_dec_w_string(value, &s, err)) return false;
    if (!jev_dec_wire_identifier(s.ptr, s.len, limit)) {
        jev_err_set(err, 22, "invalid decision label");
        return false;
    }
    return true;
}

bool jev_dec_wire_profile_name(const char *text, size_t len) {
    static const char *const forbidden[] = { "__proto__", "prototype", "constructor" };
    if (len == 0u || jev_text_cp_length(text, len) > 128u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)text[i];
        if (!is_ascii_alnum(b) && b != '_' && b != '.' && b != '-') return false;
    }
    jev_str_t s = jev_str_make(text, len);
    return !str_in_list(s, forbidden, sizeof(forbidden) / sizeof(forbidden[0]));
}

static bool optional_profile(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "Decision profile must be a string");
        return false;
    }
    if (!jev_dec_wire_profile_name(value->u.s.ptr, value->u.s.len)) {
        jev_err_set(err, 22, "Invalid decision profile name");
        return false;
    }
    return true;
}

bool jev_dec_wire_optional_bool(const jev_json_t *value, jev_err_t *err) {
    if (!value || value->kind == JEV_JSON_BOOL) return true;
    jev_err_set(err, 22, "expected boolean option");
    return false;
}

bool jev_dec_wire_optional_temperature(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    jev_decimal_t d = {0};
    if (!jev_dec_w_decimal(value, 2u, &d, err)) return false;
    jev_decimal_free(&d);
    return true;
}

bool jev_dec_wire_check_options(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    return jev_dec_w_object(value, NULL, NULL, err);
}

static bool is_b64_wire(unsigned char c) {
    return is_ascii_alnum(c) || c == '+' || c == '/';
}

static bool in_bytes(unsigned char c, const char *set) {
    for (const char *p = set; *p != '\0'; p++) {
        if ((unsigned char)*p == c) return true;
    }
    return false;
}

bool jev_dec_wire_base64(const char *s, size_t len) {
    static const char tail2[] = "AQgw";
    static const char tail3[] = "AEIMQUYcgkosw048";
    size_t i = 0u;
    while (i < len) {
        size_t rest = len - i;
        if (rest < 4u) return false;
        unsigned char a = (unsigned char)s[i];
        unsigned char b = (unsigned char)s[i + 1u];
        unsigned char c = (unsigned char)s[i + 2u];
        unsigned char d = (unsigned char)s[i + 3u];
        if (rest == 4u && c == '=' && d == '=') {
            return is_b64_wire(a) && in_bytes(b, tail2);
        }
        if (rest == 4u && d == '=') {
            return is_b64_wire(a) && is_b64_wire(b) && in_bytes(c, tail3);
        }
        if (!(is_b64_wire(a) && is_b64_wire(b) && is_b64_wire(c) && is_b64_wire(d))) {
            return false;
        }
        i += 4u;
    }
    return true;
}

static bool is_blank(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b != ' ' && b != '\t' && b != '\n' && b != '\r') return false;
    }
    return true;
}

bool jev_dec_wire_string_cost(size_t len, size_t budget, size_t *out_left) {
    if (len > budget) return false;
    if (out_left) *out_left = budget - len;
    return true;
}

static bool image_ref(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind != JEV_JSON_STR) {
        jev_err_set(err, 22, "image ref must be a string");
        return false;
    }
    if (is_blank(value->u.s.ptr, value->u.s.len)) {
        jev_err_set(err, 22, "invalid image ref");
        return false;
    }
    if (!jev_dec_wire_string_cost(value->u.s.len, 1024u, NULL)) {
        jev_err_set(err, 22, "image ref exceeds 1024 bytes");
        return false;
    }
    return true;
}

static const char *const IMAGE_MIMES[] = {
    "image/png", "image/jpeg", "image/webp", "image/gif",
};
static const char *const GEMINI_IMAGE_MIMES[] = {
    "image/png", "image/jpeg", "image/webp", "image/gif",
    "image/heic", "image/heif", "image/bmp", "image/tiff",
};
static const char *const AUDIO_MIMES[] = {
    "audio/wav", "audio/mp3", "audio/mpeg", "audio/aiff", "audio/aac",
    "audio/ogg", "audio/flac", "audio/m4a", "audio/l16", "audio/opus",
    "audio/alaw", "audio/mulaw", "audio/webm",
};
static const char *const VIDEO_MIMES[] = {
    "video/mp4", "video/mpeg", "video/mpg", "video/mov", "video/avi",
    "video/x-flv", "video/webm", "video/wmv", "video/3gpp",
};
static const char *const DOCUMENT_MIMES[] = {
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
};
static const char *const IMAGE_DETAILS[] = { "low", "high", "auto", "original" };
static const char *const MEDIA_RESOLUTIONS[] = { "low", "medium", "high", "ultra_high" };

static bool optional_enum(const jev_json_t *value, const char *const *allowed, size_t n,
                          const char *message, jev_err_t *err) {
    if (!value) return true;
    if (value->kind == JEV_JSON_STR &&
        str_in_list(jev_str_make(value->u.s.ptr, value->u.s.len), allowed, n)) {
        return true;
    }
    jev_err_set(err, 22, message);
    return false;
}

static bool media_uri(const jev_json_t *value, jev_str_t *out, jev_err_t *err) {
    jev_str_t u;
    if (!jev_dec_w_string(value, &u, err)) return false;
    if (!jev_str_starts_with(u, "https://") || jev_text_cp_length(u.ptr, u.len) > 4096u) {
        jev_err_set(err, 22, "invalid media URI");
        return false;
    }
    for (size_t i = 0u; i < u.len; i++) {
        unsigned char b = (unsigned char)u.ptr[i];
        if (b < 33u || b > 126u || b == '\\') {
            jev_err_set(err, 22, "invalid media URI");
            return false;
        }
    }
    const char *rest = u.ptr + 8;
    size_t rlen = u.len - 8u;
    size_t alen = rlen;
    for (size_t i = 0u; i < rlen; i++) {
        if (rest[i] == '/' || rest[i] == '?' || rest[i] == '#') {
            alen = i;
            break;
        }
    }
    if (alen == 0u) {
        jev_err_set(err, 22, "invalid media URI");
        return false;
    }
    const char *colon = NULL;
    for (size_t i = 0u; i < alen; i++) {
        if (rest[i] == '@') {
            jev_err_set(err, 22, "invalid media URI");
            return false;
        }
        if (rest[i] == ':') {
            if (colon) {
                jev_err_set(err, 22, "invalid media URI");
                return false;
            }
            colon = rest + i;
        }
    }
    size_t hlen = colon ? (size_t)(colon - rest) : alen;
    bool ok = hlen > 0u && jev_dec_http_host_chars(rest, hlen);
    if (ok && colon) {
        size_t plen = alen - hlen - 1u;
        ok = plen > 0u && jev_text_is_ascii_digits(colon + 1, plen);
    }
    if (!ok) {
        jev_err_set(err, 22, "invalid media URI");
        return false;
    }
    if (out) *out = u;
    return true;
}

static bool positive_int(const jev_json_t *value, uint64_t max, const char *message,
                         jev_err_t *err) {
    uint64_t n = 0u;
    if (!jev_dec_w_scalar(value, 0u, max, &n, err)) return false;
    if (n < 1u) {
        jev_err_set(err, 22, message);
        return false;
    }
    return true;
}

static bool duration_string(const jev_json_t *value, const char *message, jev_err_t *err) {
    jev_str_t s;
    if (!jev_dec_w_string(value, &s, err)) return false;
    if (s.len == 0u || s.ptr[s.len - 1u] != 's') {
        jev_err_set(err, 22, message);
        return false;
    }
    size_t blen = s.len - 1u;
    const char *dot = NULL;
    for (size_t i = 0u; i < blen; i++) {
        if (s.ptr[i] == '.') {
            if (dot) {
                jev_err_set(err, 22, message);
                return false;
            }
            dot = s.ptr + i;
        }
    }
    bool ok = false;
    if (!dot) {
        ok = blen > 0u && jev_text_is_ascii_digits(s.ptr, blen);
    } else {
        size_t alen = (size_t)(dot - s.ptr);
        size_t clen = blen - alen - 1u;
        ok = alen > 0u && jev_text_is_ascii_digits(s.ptr, alen) &&
             clen > 0u && jev_text_is_ascii_digits(dot + 1, clen);
    }
    if (!ok) {
        jev_err_set(err, 22, message);
        return false;
    }
    return true;
}

static bool string_array_enum(const jev_json_t *value, const char *const *allowed, size_t n,
                              const char *message, jev_err_t *err) {
    jev_json_t *const *items = NULL;
    size_t len = 0u;
    if (!jev_dec_w_array(value, &items, &len, err)) return false;
    if (len == 0u || len > n) {
        jev_err_set(err, 22, message);
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        if (items[i]->kind != JEV_JSON_STR ||
            !str_in_list(jev_str_make(items[i]->u.s.ptr, items[i]->u.s.len), allowed, n)) {
            jev_err_set(err, 22, message);
            return false;
        }
    }
    return true;
}

static bool audio_processing(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind == JEV_JSON_STR) {
        if (jev_str_eq_c(jev_str_make(value->u.s.ptr, value->u.s.len), "static")) return true;
        jev_err_set(err, 22, "invalid audio processing mode");
        return false;
    }
    static const char *const allowed[] = { "type", "start_offset", "end_offset" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, allowed, sizeof(allowed) / sizeof(allowed[0]))) {
        jev_err_set(err, 22, "unknown audio processing field");
        return false;
    }
    const jev_json_t *tv = jev_dec_w_need(value, "type", err);
    if (!tv) return false;
    jev_str_t ts;
    if (!jev_dec_w_string(tv, &ts, err)) return false;
    if (!jev_str_eq_c(ts, "static")) {
        jev_err_set(err, 22, "invalid audio processing mode");
        return false;
    }
    const jev_json_t *so = jev_json_field(value, "start_offset");
    if (so && !duration_string(so, "invalid audio offset", err)) return false;
    const jev_json_t *eo = jev_json_field(value, "end_offset");
    if (eo && !duration_string(eo, "invalid audio offset", err)) return false;
    return true;
}

static bool decimal_is_zero(const jev_decimal_t *d) {
    jev_json_t *zj = jev_json_num_c("0");
    jev_decimal_t zero = {0};
    jev_err_t err;
    jev_err_init(&err);
    bool is_zero = jev_decimal_of(zj, 1u, &zero, &err) && jev_decimal_le(d, &zero);
    jev_decimal_free(&zero);
    jev_json_free(zj);
    jev_err_free(&err);
    return is_zero;
}

static bool video_processing(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind == JEV_JSON_STR) {
        jev_str_t s = jev_str_make(value->u.s.ptr, value->u.s.len);
        if (jev_str_eq_c(s, "static") || jev_str_eq_c(s, "agentic")) return true;
        jev_err_set(err, 22, "invalid video processing mode");
        return false;
    }
    static const char *const allowed[] = {
        "type", "start_offset", "end_offset", "fps", "content_layers"
    };
    static const char *const layers_allowed[] = { "frames", "audio", "transcript" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, allowed, sizeof(allowed) / sizeof(allowed[0]))) {
        jev_err_set(err, 22, "unknown video processing field");
        return false;
    }
    const jev_json_t *tv = jev_dec_w_need(value, "type", err);
    if (!tv) return false;
    jev_str_t ts;
    if (!jev_dec_w_string(tv, &ts, err)) return false;
    if (!jev_str_eq_c(ts, "static")) {
        jev_err_set(err, 22, "invalid video processing mode");
        return false;
    }
    const jev_json_t *so = jev_json_field(value, "start_offset");
    if (so && !duration_string(so, "invalid video offset", err)) return false;
    const jev_json_t *eo = jev_json_field(value, "end_offset");
    if (eo && !duration_string(eo, "invalid video offset", err)) return false;
    const jev_json_t *fps = jev_json_field(value, "fps");
    if (fps) {
        jev_decimal_t d = {0};
        if (!jev_dec_w_decimal(fps, 1000u, &d, err)) return false;
        bool zero = decimal_is_zero(&d);
        jev_decimal_free(&d);
        if (zero) {
            jev_err_set(err, 22, "invalid video fps");
            return false;
        }
    }
    const jev_json_t *layers = jev_json_field(value, "content_layers");
    if (layers && !string_array_enum(layers, layers_allowed, 3u,
                                     "invalid video content_layers", err)) {
        return false;
    }
    return true;
}

static bool page_options(const jev_json_t *value, jev_err_t *err) {
    static const char *const allowed[] = { "start_page", "end_page", "content_layers" };
    static const char *const layers_allowed[] = { "page_image", "page_text" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, allowed, 3u)) {
        jev_err_set(err, 22, "unknown document page_options field");
        return false;
    }
    const jev_json_t *sp = jev_json_field(value, "start_page");
    if (sp && !positive_int(sp, UINT64_C(2147483647), "invalid document start_page", err)) {
        return false;
    }
    const jev_json_t *ep = jev_json_field(value, "end_page");
    if (ep && !positive_int(ep, UINT64_C(2147483647), "invalid document end_page", err)) {
        return false;
    }
    const jev_json_t *l = jev_json_field(value, "content_layers");
    if (l && !string_array_enum(l, layers_allowed, 2u, "invalid document content_layers", err)) {
        return false;
    }
    return true;
}

static bool spreadsheet_options(const jev_json_t *value, jev_err_t *err) {
    static const char *const allowed[] = { "visible_cells", "sheet_index", "content_layers" };
    static const char *const layers_allowed[] = { "visual", "data", "formulas" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, allowed, 3u)) {
        jev_err_set(err, 22, "unknown document spreadsheet_options field");
        return false;
    }
    const jev_json_t *cells = jev_json_field(value, "visible_cells");
    if (cells) {
        jev_str_t cs;
        if (!jev_dec_w_string(cells, &cs, err)) return false;
        if (!jev_dec_wire_identifier(cs.ptr, cs.len, 128u)) {
            jev_err_set(err, 22, "invalid document visible_cells");
            return false;
        }
    }
    const jev_json_t *sheet = jev_json_field(value, "sheet_index");
    if (sheet && !positive_int(sheet, UINT64_C(2147483647), "invalid document sheet_index", err)) {
        return false;
    }
    const jev_json_t *layers = jev_json_field(value, "content_layers");
    if (layers && !string_array_enum(layers, layers_allowed, 3u,
                                     "invalid spreadsheet content_layers", err)) {
        return false;
    }
    return true;
}

static bool document_processing(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    if (value->kind == JEV_JSON_STR) {
        if (jev_str_eq_c(jev_str_make(value->u.s.ptr, value->u.s.len), "static")) return true;
        jev_err_set(err, 22, "invalid document processing mode");
        return false;
    }
    static const char *const allowed[] = { "type", "page_options", "spreadsheet_options" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, allowed, 3u)) {
        jev_err_set(err, 22, "unknown document processing field");
        return false;
    }
    const jev_json_t *tv = jev_dec_w_need(value, "type", err);
    if (!tv) return false;
    jev_str_t ts;
    if (!jev_dec_w_string(tv, &ts, err)) return false;
    if (!jev_str_eq_c(ts, "static")) {
        jev_err_set(err, 22, "invalid document processing mode");
        return false;
    }
    const jev_json_t *p = jev_json_field(value, "page_options");
    if (p && !page_options(p, err)) return false;
    const jev_json_t *s = jev_json_field(value, "spreadsheet_options");
    if (s && !spreadsheet_options(s, err)) return false;
    return true;
}

static bool check_images(jev_json_t *const *items, size_t len, jev_err_t *err) {
    static const char *const allowed[] = {
        "type", "data", "mimeType", "ref", "detail", "resolution"
    };
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *image = items[i];
        const jev_json_member_t *fields = NULL;
        size_t flen = 0u;
        if (!jev_dec_w_object(image, &fields, &flen, err)) return false;
        if (!jev_dec_w_only(fields, flen, allowed, 6u)) {
            jev_err_set(err, 22, "unknown image field");
            return false;
        }
        const jev_json_t *t = jev_json_field(image, "type");
        if (t && (t->kind != JEV_JSON_STR ||
                  !jev_str_eq_c(jev_str_make(t->u.s.ptr, t->u.s.len), "image"))) {
            jev_err_set(err, 22, "invalid image type");
            return false;
        }
        if (!image_ref(jev_json_field(image, "ref"), err)) return false;
        if (!optional_enum(jev_json_field(image, "detail"), IMAGE_DETAILS, 4u,
                           "invalid image detail", err)) return false;
        if (!optional_enum(jev_json_field(image, "resolution"), MEDIA_RESOLUTIONS, 4u,
                           "invalid media resolution", err)) return false;
        const jev_json_t *dv = jev_dec_w_need(image, "data", err);
        if (!dv) return false;
        jev_str_t data;
        if (!jev_dec_w_string(dv, &data, err)) return false;
        if (data.len == 0u || !jev_dec_wire_base64(data.ptr, data.len)) {
            jev_err_set(err, 22, "invalid image base64");
            return false;
        }
        const jev_json_t *mv = jev_dec_w_need(image, "mimeType", err);
        if (!mv) return false;
        jev_str_t mime;
        if (!jev_dec_w_string(mv, &mime, err)) return false;
        if (!str_in_list(mime, IMAGE_MIMES, sizeof(IMAGE_MIMES) / sizeof(IMAGE_MIMES[0]))) {
            jev_err_set(err, 22, "invalid image MIME type");
            return false;
        }
    }
    return true;
}

static bool optional_images(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    jev_json_t *const *items = NULL;
    size_t len = 0u;
    if (!jev_dec_w_array(value, &items, &len, err)) return false;
    if (len > 128u) {
        jev_err_set(err, 22, "too many images");
        return false;
    }
    return check_images(items, len, err);
}

static bool media_item(const jev_json_t *item, jev_err_t *err) {
    const jev_json_member_t *fields = NULL;
    size_t flen = 0u;
    if (!jev_dec_w_object(item, &fields, &flen, err)) return false;
    const jev_json_t *kv = jev_dec_w_need(item, "type", err);
    if (!kv) return false;
    jev_str_t kind_text;
    if (!jev_dec_w_string(kv, &kind_text, err)) return false;

    const jev_json_t *data = jev_json_field(item, "data");
    const jev_json_t *uri = jev_json_field(item, "uri");
    if ((data != NULL) == (uri != NULL)) {
        jev_err_set(err, 22, "media item requires exactly one of data or uri");
        return false;
    }
    if (data) {
        jev_str_t raw;
        if (!jev_dec_w_string(data, &raw, err)) return false;
        if (raw.len == 0u || !jev_dec_wire_base64(raw.ptr, raw.len)) {
            jev_err_set(err, 22, "invalid media base64");
            return false;
        }
    }
    if (uri) {
        if (!media_uri(uri, NULL, err)) return false;
    }
    const jev_json_t *mv = jev_dec_w_need(item, "mimeType", err);
    if (!mv) return false;
    jev_str_t mime;
    if (!jev_dec_w_string(mv, &mime, err)) return false;

    if (jev_str_eq_c(kind_text, "image")) {
        static const char *const allowed[] = {
            "type", "data", "uri", "mimeType", "ref", "detail", "resolution"
        };
        if (!jev_dec_w_only(fields, flen, allowed, 7u)) {
            jev_err_set(err, 22, "unknown media field");
            return false;
        }
        if (!str_in_list(mime, GEMINI_IMAGE_MIMES,
                         sizeof(GEMINI_IMAGE_MIMES) / sizeof(GEMINI_IMAGE_MIMES[0]))) {
            jev_err_set(err, 22, "invalid image MIME type");
            return false;
        }
        if (!image_ref(jev_json_field(item, "ref"), err)) return false;
        if (!optional_enum(jev_json_field(item, "detail"), IMAGE_DETAILS, 4u,
                           "invalid image detail", err)) return false;
        return optional_enum(jev_json_field(item, "resolution"), MEDIA_RESOLUTIONS, 4u,
                             "invalid media resolution", err);
    }
    if (jev_str_eq_c(kind_text, "audio")) {
        static const char *const allowed[] = {
            "type", "data", "uri", "mimeType", "channels", "sampleRate", "processing"
        };
        if (!jev_dec_w_only(fields, flen, allowed, 7u)) {
            jev_err_set(err, 22, "unknown media field");
            return false;
        }
        if (!str_in_list(mime, AUDIO_MIMES, sizeof(AUDIO_MIMES) / sizeof(AUDIO_MIMES[0]))) {
            jev_err_set(err, 22, "invalid audio MIME type");
            return false;
        }
        const jev_json_t *ch = jev_json_field(item, "channels");
        if (ch && !positive_int(ch, 256u, "invalid audio channels", err)) return false;
        const jev_json_t *sr = jev_json_field(item, "sampleRate");
        if (sr && !positive_int(sr, UINT64_C(1000000), "invalid audio sampleRate", err)) {
            return false;
        }
        return audio_processing(jev_json_field(item, "processing"), err);
    }
    if (jev_str_eq_c(kind_text, "video")) {
        static const char *const allowed[] = {
            "type", "data", "uri", "mimeType", "resolution", "processing", "name"
        };
        if (!jev_dec_w_only(fields, flen, allowed, 7u)) {
            jev_err_set(err, 22, "unknown media field");
            return false;
        }
        if (!str_in_list(mime, VIDEO_MIMES, sizeof(VIDEO_MIMES) / sizeof(VIDEO_MIMES[0]))) {
            jev_err_set(err, 22, "invalid video MIME type");
            return false;
        }
        if (!optional_enum(jev_json_field(item, "resolution"), MEDIA_RESOLUTIONS, 4u,
                           "invalid media resolution", err)) return false;
        if (!video_processing(jev_json_field(item, "processing"), err)) return false;
        return jev_dec_wire_optional_string(jev_json_field(item, "name"), 256u, err);
    }
    if (jev_str_eq_c(kind_text, "document")) {
        static const char *const allowed[] = {
            "type", "data", "uri", "mimeType", "resolution", "processing"
        };
        if (!jev_dec_w_only(fields, flen, allowed, 6u)) {
            jev_err_set(err, 22, "unknown media field");
            return false;
        }
        if (!str_in_list(mime, DOCUMENT_MIMES,
                         sizeof(DOCUMENT_MIMES) / sizeof(DOCUMENT_MIMES[0]))) {
            jev_err_set(err, 22, "invalid document MIME type");
            return false;
        }
        if (!optional_enum(jev_json_field(item, "resolution"), MEDIA_RESOLUTIONS, 4u,
                           "invalid media resolution", err)) return false;
        return document_processing(jev_json_field(item, "processing"), err);
    }
    jev_err_set(err, 22, "invalid media type");
    return false;
}

static bool optional_media(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    jev_json_t *const *items = NULL;
    size_t len = 0u;
    if (!jev_dec_w_array(value, &items, &len, err)) return false;
    if (len > 128u) {
        jev_err_set(err, 22, "too many media items");
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        if (!media_item(items[i], err)) return false;
    }
    return true;
}

static bool question_images(const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    jev_json_t *const *items = NULL;
    size_t len = 0u;
    if (!jev_dec_w_array(value, &items, &len, err)) return false;
    if (len > 128u) {
        jev_err_set(err, 22, "too many question images");
        return false;
    }
    static const char *const allowed[] = { "type", "data", "uri", "mimeType", "detail" };
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *image = items[i];
        const jev_json_member_t *fields = NULL;
        size_t flen = 0u;
        if (!jev_dec_w_object(image, &fields, &flen, err)) return false;
        if (!jev_dec_w_only(fields, flen, allowed, 5u)) {
            jev_err_set(err, 22, "unknown question image field");
            return false;
        }
        const jev_json_t *t = jev_json_field(image, "type");
        if (t && (t->kind != JEV_JSON_STR ||
                  !jev_str_eq_c(jev_str_make(t->u.s.ptr, t->u.s.len), "image"))) {
            jev_err_set(err, 22, "invalid image type");
            return false;
        }
        const jev_json_t *data = jev_json_field(image, "data");
        const jev_json_t *uri = jev_json_field(image, "uri");
        if ((data != NULL) == (uri != NULL)) {
            jev_err_set(err, 22, "question image requires exactly one of data or uri");
            return false;
        }
        if (data) {
            jev_str_t raw;
            if (!jev_dec_w_string(data, &raw, err)) return false;
            if (raw.len == 0u || !jev_dec_wire_base64(raw.ptr, raw.len)) {
                jev_err_set(err, 22, "invalid image base64");
                return false;
            }
            const jev_json_t *mv = jev_dec_w_need(image, "mimeType", err);
            if (!mv) return false;
            jev_str_t mime;
            if (!jev_dec_w_string(mv, &mime, err)) return false;
            if (!str_in_list(mime, IMAGE_MIMES, sizeof(IMAGE_MIMES) / sizeof(IMAGE_MIMES[0]))) {
                jev_err_set(err, 22, "invalid image MIME type");
                return false;
            }
        } else if (uri) {
            if (!media_uri(uri, NULL, err)) return false;
            const jev_json_t *m = jev_json_field(image, "mimeType");
            if (m) {
                jev_str_t ms;
                if (!jev_dec_w_string(m, &ms, err)) return false;
                if (!str_in_list(ms, IMAGE_MIMES, sizeof(IMAGE_MIMES) / sizeof(IMAGE_MIMES[0]))) {
                    jev_err_set(err, 22, "invalid image MIME type");
                    return false;
                }
            }
        }
        if (!optional_enum(jev_json_field(image, "detail"), IMAGE_DETAILS, 4u,
                           "invalid image detail", err)) return false;
    }
    return true;
}

static bool check_question_kind(jev_str_t k, const jev_json_t *q, jev_err_t *err) {
    if (jev_str_eq_c(k, "boolean")) {
        return jev_dec_w_noul_criteria(jev_json_field(q, "criteria"), err);
    }
    if (jev_str_eq_c(k, "box")) {
        if (jev_json_field(q, "criteria") != NULL) {
            jev_err_set(err, 22, "Box questions take no criteria");
            return false;
        }
        return true;
    }
    if (jev_str_eq_c(k, "score")) {
        const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
        if (!cv) return false;
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(cv, &items, &len, err)) return false;
        if (len < 2u || len > 255u) {
            jev_err_set(err, 22, "invalid Score criteria");
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            if (!jev_dec_w_description(items[i])) {
                jev_err_set(err, 22, "invalid Score criteria");
                return false;
            }
        }
        return true;
    }
    return jev_dec_w_question_kind(k.ptr, k.len, q, err);
}

static bool check_question(const jev_json_t *q, jev_err_t *err) {
    static const char *const allowed[] = { "type", "instructions", "criteria", "images" };
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(q, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, allowed, 4u)) {
        jev_err_set(err, 22, "unknown question field");
        return false;
    }
    const jev_json_t *instr = jev_dec_w_need(q, "instructions", err);
    if (!instr) return false;
    if (!jev_dec_w_description(instr)) {
        jev_err_set(err, 22, "invalid instructions");
        return false;
    }
    const jev_json_t *tv = jev_dec_w_need(q, "type", err);
    if (!tv) return false;
    jev_str_t raw_k;
    if (!jev_dec_w_string(tv, &raw_k, err)) return false;
    jev_str_t k = jev_dec_wire_kind(raw_k);
    if (!check_question_kind(k, q, err)) return false;
    return question_images(jev_json_field(q, "images"), err);
}

static bool check_request(const jev_json_t *value, jev_err_t *err) {
    static const char *const request_fields[] = {
        "state", "questions", "images", "media", "model", "provider", "profile",
        "api", "endpoint", "allowLocal", "allowGenerated", "providerOptions", "temperature",
    };
    if (!jev_codec_validate_with_limit(value, JEV_DEC_WIRE_BYTES_MAX, err)) return false;
    const jev_json_member_t *fields = NULL;
    size_t len = 0u;
    if (!jev_dec_w_object(value, &fields, &len, err)) return false;
    if (!jev_dec_w_only(fields, len, request_fields,
                        sizeof(request_fields) / sizeof(request_fields[0]))) {
        jev_err_set(err, 22, "unknown decision request field");
        return false;
    }
    const jev_json_t *st = jev_dec_w_need(value, "state", err);
    if (!st) return false;
    if (!jev_dec_w_description(st)) {
        jev_err_set(err, 22, "invalid decision state");
        return false;
    }
    const jev_json_t *qs = jev_dec_w_need(value, "questions", err);
    if (!qs) return false;
    const jev_json_member_t *qfields = NULL;
    size_t qlen = 0u;
    if (!jev_dec_w_object(qs, &qfields, &qlen, err)) return false;
    if (qlen == 0u || qlen > 128u) {
        jev_err_set(err, 22, "invalid question count");
        return false;
    }
    for (size_t i = 0u; i < qlen; i++) {
        if (!jev_dec_wire_identifier(qfields[i].key, qfields[i].key_len, 128u)) {
            jev_err_set(err, 22, "invalid question id");
            return false;
        }
        if (!check_question(qfields[i].val, err)) return false;
    }
    if (!jev_dec_wire_optional_model(jev_json_field(value, "model"), err)) return false;
    if (!jev_dec_wire_optional_string(jev_json_field(value, "provider"), 128u, err)) return false;
    if (!optional_profile(jev_json_field(value, "profile"), err)) return false;
    if (!jev_dec_wire_optional_string(jev_json_field(value, "api"), 128u, err)) return false;
    if (!jev_dec_wire_optional_string(jev_json_field(value, "endpoint"), 4096u, err)) return false;
    if (!jev_dec_wire_optional_bool(jev_json_field(value, "allowLocal"), err)) return false;
    if (!jev_dec_wire_optional_bool(jev_json_field(value, "allowGenerated"), err)) return false;
    if (!jev_dec_wire_optional_temperature(jev_json_field(value, "temperature"), err)) return false;
    if (!jev_dec_wire_check_options(jev_json_field(value, "providerOptions"), err)) return false;
    if (!optional_images(jev_json_field(value, "images"), err)) return false;
    return optional_media(jev_json_field(value, "media"), err);
}

bool jev_dec_wire_validate_request(const jev_json_t *value, jev_json_t **out, jev_err_t *err) {
    if (!check_request(value, err)) return false;
    if (out) *out = jev_json_clone(value);
    return true;
}

bool jev_dec_wire_request(const char *text, size_t len, jev_json_t **out, jev_err_t *err) {
    jev_json_t *val = NULL;
    if (!jev_codec_read_with_limit(text, len, JEV_DEC_WIRE_BYTES_MAX, &val, err)) return false;
    if (!check_request(val, err)) {
        jev_json_free(val);
        return false;
    }
    *out = val;
    return true;
}

static bool no_option(const jev_json_t *value, jev_err_t *err) {
    if (value != NULL) {
        jev_err_set(err, 22, "option unsupported by decision API");
        return false;
    }
    return true;
}

static bool text_of(const jev_json_t *value, jev_buf_t *out, jev_err_t *err) {
    if (value && value->kind == JEV_JSON_STR) {
        jev_buf_append(out, value->u.s.ptr, value->u.s.len);
        return true;
    }
    return jev_codec_encode_with_limit(value, JEV_DEC_WIRE_BYTES_MAX, out, err);
}

static const char *boolean_wire_kind(jev_str_t api) {
    if (jev_str_eq_c(api, "system-one") ||
        jev_str_eq_c(api, "llama-system-one") ||
        jev_str_eq_c(api, "cloudflare") ||
        jev_str_eq_c(api, "gemini-decisions")) {
        return "noul";
    }
    if (jev_str_eq_c(api, "openai-decisions")) return "predicate";
    return "boolean";
}

static jev_str_t wire_kind(jev_str_t k, jev_str_t api) {
    if (jev_str_eq_c(k, "boolean")) return jev_str_c(boolean_wire_kind(api));
    return k;
}

static bool no_question_images(const jev_json_member_t *fields, size_t len,
                               const char *message, jev_err_t *err) {
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *imgs = jev_json_field(fields[i].val, "images");
        if (imgs) {
            jev_json_t *const *items = NULL;
            size_t ilen = 0u;
            if (!jev_dec_w_array(imgs, &items, &ilen, err)) return false;
            if (ilen > 0u) {
                jev_err_set(err, 22, message);
                return false;
            }
        }
    }
    return true;
}

static jev_json_t *standard_questions(const jev_json_member_t *fields, size_t len,
                                      jev_str_t api, jev_err_t *err) {
    if (!no_question_images(fields, len,
                            "Per-question images are supported only by direct openai-decisions",
                            err)) {
        return NULL;
    }
    jev_json_t *out = jev_json_obj();
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *q = fields[i].val;
        const jev_json_t *tv = jev_dec_w_need(q, "type", err);
        if (!tv) {
            jev_json_free(out);
            return NULL;
        }
        jev_str_t raw_k;
        if (!jev_dec_w_string(tv, &raw_k, err)) {
            jev_json_free(out);
            return NULL;
        }
        jev_str_t k = jev_dec_wire_kind(raw_k);
        if (jev_str_eq_c(k, "score")) {
            const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
            size_t clen = 0u;
            if (!cv || !jev_dec_w_array(cv, NULL, &clen, err)) {
                jev_json_free(out);
                return NULL;
            }
            if (clen > 10u) {
                jev_json_free(out);
                jev_err_set(err, 22, "invalid Score criteria");
                return NULL;
            }
        }
        const jev_json_t *instr = jev_dec_w_need(q, "instructions", err);
        if (!instr) {
            jev_json_free(out);
            return NULL;
        }
        jev_str_t wk = wire_kind(k, api);
        jev_json_t *qm = jev_json_obj();
        jev_json_obj_push_c(qm, "type", jev_json_str(wk.ptr, wk.len));
        jev_json_obj_push_c(qm, "instructions", jev_json_clone(instr));
        const jev_json_t *crit = jev_json_field(q, "criteria");
        if (crit) jev_json_obj_push_c(qm, "criteria", jev_json_clone(crit));
        jev_json_obj_push(out, fields[i].key, fields[i].key_len, qm);
    }
    return out;
}

static bool openai_criteria(jev_str_t k, const jev_json_t *q, jev_json_t *target, jev_err_t *err) {
    if (jev_str_eq_c(k, "choice")) {
        const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
        if (!cv) return false;
        const jev_json_member_t *fields = NULL;
        size_t flen = 0u;
        if (!jev_dec_w_object(cv, &fields, &flen, err)) return false;
        if (flen < 2u || flen > 255u) {
            jev_err_set(err, 22, "OpenAI choice requires 2..255 options");
            return false;
        }
        jev_json_t *choices = jev_json_arr();
        jev_buf_t desc;
        jev_buf_init(&desc);
        for (size_t i = 0u; i < flen; i++) {
            jev_json_t *m = jev_json_obj();
            jev_json_obj_push_c(m, "value", jev_json_str(fields[i].key, fields[i].key_len));
            if (fields[i].val->kind != JEV_JSON_NULL) {
                jev_buf_clear(&desc);
                if (!text_of(fields[i].val, &desc, err)) {
                    jev_buf_free(&desc);
                    jev_json_free(m);
                    jev_json_free(choices);
                    return false;
                }
                jev_json_obj_push_c(m, "description", jev_json_str(jev_buf_cstr(&desc), desc.len));
            }
            jev_json_arr_push(choices, m);
        }
        jev_buf_free(&desc);
        jev_json_obj_push_c(target, "choices", choices);
        return true;
    }
    if (jev_str_eq_c(k, "score")) {
        const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
        if (!cv) return false;
        jev_json_t *const *items = NULL;
        size_t ilen = 0u;
        if (!jev_dec_w_array(cv, &items, &ilen, err)) return false;
        if (ilen < 2u || ilen > 10u) {
            jev_err_set(err, 22, "invalid Score criteria");
            return false;
        }
        jev_json_t *levels = jev_json_arr();
        jev_buf_t lbuf, dbuf;
        jev_buf_init(&lbuf);
        jev_buf_init(&dbuf);
        for (size_t i = 0u; i < ilen; i++) {
            jev_buf_clear(&lbuf);
            jev_buf_append_u64(&lbuf, (uint64_t)i);
            jev_buf_clear(&dbuf);
            if (!text_of(items[i], &dbuf, err)) {
                jev_buf_free(&lbuf);
                jev_buf_free(&dbuf);
                jev_json_free(levels);
                return false;
            }
            jev_json_t *lv = jev_json_obj();
            jev_json_obj_push_c(lv, "label", jev_json_str(jev_buf_cstr(&lbuf), lbuf.len));
            jev_json_obj_push_c(lv, "description", jev_json_str(jev_buf_cstr(&dbuf), dbuf.len));
            jev_json_arr_push(levels, lv);
        }
        jev_buf_free(&lbuf);
        jev_buf_free(&dbuf);
        jev_json_obj_push_c(target, "levels", levels);
        return true;
    }
    return true;
}

static bool openai_instruction(const jev_json_t *instruction, jev_str_t k,
                               const jev_json_t *criteria, jev_buf_t *out, jev_err_t *err) {
    if (jev_str_eq_c(k, "boolean") && criteria != NULL) {
        jev_json_t *obj = jev_json_obj();
        jev_json_obj_push_c(obj, "instructions", jev_json_clone(instruction));
        jev_json_obj_push_c(obj, "criteria", jev_json_clone(criteria));
        bool ok = text_of(obj, out, err);
        jev_json_free(obj);
        return ok;
    }
    return text_of(instruction, out, err);
}

static jev_json_t *openai_image_part(const jev_json_t *image, jev_err_t *err) {
    jev_buf_t url;
    jev_buf_init(&url);
    const jev_json_t *data = jev_json_field(image, "data");
    if (data) {
        const jev_json_t *mv = jev_dec_w_need(image, "mimeType", err);
        if (!mv) {
            jev_buf_free(&url);
            return NULL;
        }
        jev_str_t mime, dstr;
        if (!jev_dec_w_string(mv, &mime, err)) {
            jev_buf_free(&url);
            return NULL;
        }
        if (!str_in_list(mime, IMAGE_MIMES, sizeof(IMAGE_MIMES) / sizeof(IMAGE_MIMES[0]))) {
            jev_buf_free(&url);
            jev_err_set(err, 22, "unsupported OpenAI image MIME");
            return NULL;
        }
        if (!jev_dec_w_string(data, &dstr, err)) {
            jev_buf_free(&url);
            return NULL;
        }
        jev_buf_append_c(&url, "data:");
        jev_buf_append_str(&url, mime);
        jev_buf_append_c(&url, ";base64,");
        jev_buf_append_str(&url, dstr);
    } else {
        const jev_json_t *uv = jev_dec_w_need(image, "uri", err);
        if (!uv) {
            jev_buf_free(&url);
            return NULL;
        }
        jev_str_t ustr;
        if (!jev_dec_w_string(uv, &ustr, err)) {
            jev_buf_free(&url);
            return NULL;
        }
        jev_buf_append_str(&url, ustr);
    }
    jev_json_t *m = jev_json_obj();
    jev_json_obj_push_c(m, "type", jev_json_str_c("input_image"));
    jev_json_obj_push_c(m, "image_url", jev_json_str(jev_buf_cstr(&url), url.len));
    jev_buf_free(&url);
    const jev_json_t *detail = jev_json_field(image, "detail");
    if (detail) jev_json_obj_push_c(m, "detail", jev_json_clone(detail));
    return m;
}

static jev_json_t *openai_questions(const jev_json_member_t *fields, size_t len,
                                    bool allow_question_images, jev_err_t *err) {
    jev_json_t *out = jev_json_arr();
    jev_buf_t instr_buf;
    jev_buf_init(&instr_buf);
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *q = fields[i].val;
        const jev_json_t *tv = jev_dec_w_need(q, "type", err);
        if (!tv) {
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            return NULL;
        }
        jev_str_t raw_k;
        if (!jev_dec_w_string(tv, &raw_k, err)) {
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            return NULL;
        }
        jev_str_t k = jev_dec_wire_kind(raw_k);
        const jev_json_t *instruction = jev_dec_w_need(q, "instructions", err);
        if (!instruction) {
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            return NULL;
        }
        jev_buf_clear(&instr_buf);
        if (!openai_instruction(instruction, k, jev_json_field(q, "criteria"), &instr_buf, err)) {
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            return NULL;
        }
        jev_json_t *const *q_imgs = NULL;
        size_t q_imgs_len = 0u;
        const jev_json_t *q_imgs_val = jev_json_field(q, "images");
        if (q_imgs_val && !jev_dec_w_array(q_imgs_val, &q_imgs, &q_imgs_len, err)) {
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            return NULL;
        }
        if (q_imgs_len > 0u && !allow_question_images) {
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            jev_err_set(err, 22,
                        "Per-question images are supported only by direct openai-decisions");
            return NULL;
        }
        jev_json_t *instructions_value = NULL;
        if (q_imgs_len == 0u) {
            instructions_value = jev_json_str(jev_buf_cstr(&instr_buf), instr_buf.len);
        } else {
            jev_json_t *parts = jev_json_arr();
            jev_json_t *tp = jev_json_obj();
            jev_json_obj_push_c(tp, "type", jev_json_str_c("input_text"));
            jev_json_obj_push_c(tp, "text", jev_json_str(jev_buf_cstr(&instr_buf), instr_buf.len));
            jev_json_arr_push(parts, tp);
            for (size_t j = 0u; j < q_imgs_len; j++) {
                jev_json_t *ip = openai_image_part(q_imgs[j], err);
                if (!ip) {
                    jev_json_free(parts);
                    jev_buf_free(&instr_buf);
                    jev_json_free(out);
                    return NULL;
                }
                jev_json_arr_push(parts, ip);
            }
            instructions_value = parts;
        }
        jev_str_t wk = wire_kind(k, jev_str_c("openai-decisions"));
        jev_json_t *m = jev_json_obj();
        jev_json_obj_push_c(m, "name", jev_json_str(fields[i].key, fields[i].key_len));
        jev_json_obj_push_c(m, "type", jev_json_str(wk.ptr, wk.len));
        jev_json_obj_push_c(m, "instructions", instructions_value);
        if (!openai_criteria(k, q, m, err)) {
            jev_json_free(m);
            jev_buf_free(&instr_buf);
            jev_json_free(out);
            return NULL;
        }
        jev_json_arr_push(out, m);
    }
    jev_buf_free(&instr_buf);
    return out;
}

static jev_json_t *openai_input(const jev_json_t *state, const jev_json_t *imgs,
                                const jev_json_t *media, bool use_input_json, jev_err_t *err) {
    jev_json_t *parts = jev_json_arr();
    if (imgs) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(imgs, &items, &len, err)) {
            jev_json_free(parts);
            return NULL;
        }
        for (size_t i = 0u; i < len; i++) {
            jev_json_t *ip = openai_image_part(items[i], err);
            if (!ip) {
                jev_json_free(parts);
                return NULL;
            }
            jev_json_arr_push(parts, ip);
        }
    }
    bool has_media_parts = false;
    if (media) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(media, &items, &len, err)) {
            jev_json_free(parts);
            return NULL;
        }
        for (size_t i = 0u; i < len; i++) {
            const jev_json_t *tv = jev_dec_w_need(items[i], "type", err);
            if (!tv) {
                jev_json_free(parts);
                return NULL;
            }
            jev_str_t ts;
            if (!jev_dec_w_string(tv, &ts, err)) {
                jev_json_free(parts);
                return NULL;
            }
            if (!jev_str_eq_c(ts, "image")) {
                jev_json_free(parts);
                jev_err_set(err, 22, "non-image media unsupported by decision API");
                return NULL;
            }
            jev_json_t *ip = openai_image_part(items[i], err);
            if (!ip) {
                jev_json_free(parts);
                return NULL;
            }
            jev_json_arr_push(parts, ip);
            has_media_parts = true;
        }
    }

    if (use_input_json) {
        bool valid_json_input = false;
        if (state->kind == JEV_JSON_OBJ) {
            valid_json_input = true;
        } else if (state->kind == JEV_JSON_ARR) {
            valid_json_input = true;
            for (size_t i = 0u; i < state->u.arr.len; i++) {
                if (state->u.arr.items[i]->kind != JEV_JSON_OBJ) {
                    valid_json_input = false;
                    break;
                }
            }
        }
        if (!valid_json_input) {
            jev_json_free(parts);
            jev_err_set(err, 22,
                        "OpenAI inputJson requires state to be an object or array of objects");
            return NULL;
        }
        jev_buf_t check_buf;
        jev_buf_init(&check_buf);
        bool ok = jev_codec_encode_with_limit(state, 262144u, &check_buf, err);
        jev_buf_free(&check_buf);
        if (!ok) {
            jev_json_free(parts);
            return NULL;
        }
        jev_json_t *content = jev_json_arr();
        jev_json_t *ij = jev_json_obj();
        jev_json_obj_push_c(ij, "type", jev_json_str_c("input_json"));
        jev_json_obj_push_c(ij, "data", jev_json_clone(state));
        jev_json_arr_push(content, ij);
        for (size_t i = 0u; i < parts->u.arr.len; i++) {
            jev_json_arr_push(content, jev_json_clone(parts->u.arr.items[i]));
        }
        jev_json_free(parts);
        jev_json_t *msg = jev_json_obj();
        jev_json_obj_push_c(msg, "role", jev_json_str_c("user"));
        jev_json_obj_push_c(msg, "content", content);
        jev_json_t *arr = jev_json_arr();
        jev_json_arr_push(arr, msg);
        return arr;
    }

    jev_buf_t state_text;
    jev_buf_init(&state_text);
    if (!text_of(state, &state_text, err)) {
        jev_buf_free(&state_text);
        jev_json_free(parts);
        return NULL;
    }
    if (!imgs && !has_media_parts) {
        jev_json_free(parts);
        jev_json_t *res = jev_json_str(jev_buf_cstr(&state_text), state_text.len);
        jev_buf_free(&state_text);
        return res;
    }
    jev_json_t *content = jev_json_arr();
    jev_json_t *tp = jev_json_obj();
    jev_json_obj_push_c(tp, "type", jev_json_str_c("input_text"));
    jev_json_obj_push_c(tp, "text", jev_json_str(jev_buf_cstr(&state_text), state_text.len));
    jev_buf_free(&state_text);
    jev_json_arr_push(content, tp);
    for (size_t i = 0u; i < parts->u.arr.len; i++) {
        jev_json_arr_push(content, jev_json_clone(parts->u.arr.items[i]));
    }
    jev_json_free(parts);
    jev_json_t *msg = jev_json_obj();
    jev_json_obj_push_c(msg, "role", jev_json_str_c("user"));
    jev_json_obj_push_c(msg, "content", content);
    jev_json_t *arr = jev_json_arr();
    jev_json_arr_push(arr, msg);
    return arr;
}

static bool combined_inline_images(const jev_json_t *req, bool allow_wide_mimes,
                                   bool *has_combined, jev_json_t **out_arr, jev_err_t *err) {
    *has_combined = false;
    *out_arr = NULL;
    const jev_json_t *imgs = jev_json_field(req, "images");
    const jev_json_t *media = jev_json_field(req, "media");
    jev_json_t *from_media = jev_json_arr();
    if (media) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(media, &items, &len, err)) {
            jev_json_free(from_media);
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            const jev_json_t *tv = jev_dec_w_need(items[i], "type", err);
            if (!tv) {
                jev_json_free(from_media);
                return false;
            }
            jev_str_t ts;
            if (!jev_dec_w_string(tv, &ts, err)) {
                jev_json_free(from_media);
                return false;
            }
            if (!jev_str_eq_c(ts, "image")) {
                jev_json_free(from_media);
                jev_err_set(err, 22, "non-image media unsupported by decision API");
                return false;
            }
            if (jev_json_field(items[i], "uri") != NULL) {
                jev_json_free(from_media);
                jev_err_set(err, 22, "media URI unsupported by decision API");
                return false;
            }
            if (!allow_wide_mimes) {
                const jev_json_t *mv = jev_dec_w_need(items[i], "mimeType", err);
                if (!mv) {
                    jev_json_free(from_media);
                    return false;
                }
                jev_str_t ms;
                if (!jev_dec_w_string(mv, &ms, err)) {
                    jev_json_free(from_media);
                    return false;
                }
                if (!str_in_list(ms, IMAGE_MIMES, sizeof(IMAGE_MIMES) / sizeof(IMAGE_MIMES[0]))) {
                    jev_json_free(from_media);
                    jev_err_set(err, 22, "invalid image MIME type");
                    return false;
                }
            }
            jev_json_arr_push(from_media, jev_json_clone(items[i]));
        }
    }
    if (!imgs && from_media->u.arr.len == 0u) {
        jev_json_free(from_media);
        return true;
    }
    jev_json_t *all = jev_json_arr();
    if (imgs) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(imgs, &items, &len, err)) {
            jev_json_free(from_media);
            jev_json_free(all);
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            jev_json_arr_push(all, jev_json_clone(items[i]));
        }
    }
    for (size_t i = 0u; i < from_media->u.arr.len; i++) {
        jev_json_arr_push(all, jev_json_clone(from_media->u.arr.items[i]));
    }
    jev_json_free(from_media);
    if (all->u.arr.len > 128u) {
        jev_json_free(all);
        jev_err_set(err, 22, "too many images");
        return false;
    }
    *has_combined = true;
    *out_arr = all;
    return true;
}

static bool no_images_check(bool has_combined, const jev_json_t *arr, jev_err_t *err) {
    if (!has_combined || !arr || arr->u.arr.len == 0u) return true;
    jev_err_set(err, 22, "images unsupported by decision API");
    return false;
}

static const char *cloudflare_model(jev_str_t model, jev_err_t *err) {
    if (jev_str_eq_c(model, "@cf/cloudflare/clef") || jev_str_eq_c(model, "clef")) {
        return "clef";
    }
    if (jev_str_eq_c(model, "@cf/cloudflare/clef-flash") || jev_str_eq_c(model, "clef-flash")) {
        return "clef-flash";
    }
    jev_err_set(err, 22, "unsupported Cloudflare decision model");
    return NULL;
}

static bool cloudflare_id(const char *s, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)s[i];
        if (!is_ascii_alnum(b) && b != '_' && b != '.' && b != '-') return false;
    }
    return true;
}

static bool cloudflare_questions(const jev_json_member_t *fields, size_t len, jev_err_t *err) {
    for (size_t i = 0u; i < len; i++) {
        if (!(jev_dec_w_label(fields[i].key, fields[i].key_len, 100u) &&
              cloudflare_id(fields[i].key, fields[i].key_len))) {
            jev_err_set(err, 22, "invalid Cloudflare question id");
            return false;
        }
        const jev_json_t *q = fields[i].val;
        const jev_json_t *instr = jev_dec_w_need(q, "instructions", err);
        if (!instr) return false;
        bool instr_ok = (instr->kind == JEV_JSON_STR)
                            ? (instr->u.s.len > 0u)
                            : jev_dec_w_description(instr);
        if (!instr_ok) {
            jev_err_set(err, 22, "invalid Cloudflare instructions");
            return false;
        }
        const jev_json_t *tv = jev_dec_w_need(q, "type", err);
        if (!tv) return false;
        jev_str_t ts;
        if (!jev_dec_w_string(tv, &ts, err)) return false;
        if (jev_str_eq_c(ts, "choice")) {
            const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
            size_t clen = 0u;
            if (!cv || !jev_dec_w_object(cv, NULL, &clen, err)) return false;
            if (clen < 2u) {
                jev_err_set(err, 22, "Cloudflare choice requires two options");
                return false;
            }
        }
    }
    return true;
}

size_t jev_dec_wire_decoded_bytes(const char *data, size_t len) {
    jev_str_t d = jev_str_make(data, len);
    size_t pad = 0u;
    if (jev_str_ends_with(d, "==")) pad = 2u;
    else if (jev_str_ends_with(d, "=")) pad = 1u;
    size_t raw = (jev_text_cp_length(data, len) / 4u) * 3u;
    return raw >= pad ? (raw - pad) : 0u;
}

static jev_json_t *flat_image_rows(jev_json_t *const *items, size_t len, size_t remaining,
                                   const char *type_key, const char *label, jev_err_t *err) {
    jev_json_t *rows = jev_json_arr();
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *dv = jev_dec_w_need(items[i], "data", err);
        if (!dv) {
            jev_json_free(rows);
            return NULL;
        }
        jev_str_t data;
        if (!jev_dec_w_string(dv, &data, err)) {
            jev_json_free(rows);
            return NULL;
        }
        const jev_json_t *mv = jev_dec_w_need(items[i], "mimeType", err);
        if (!mv) {
            jev_json_free(rows);
            return NULL;
        }
        jev_str_t mime;
        if (!jev_dec_w_string(mv, &mime, err)) {
            jev_json_free(rows);
            return NULL;
        }
        if (!jev_str_eq_c(mime, "image/png") &&
            !jev_str_eq_c(mime, "image/jpeg") &&
            !jev_str_eq_c(mime, "image/webp")) {
            jev_json_free(rows);
            jev_err_setf(err, 22, "unsupported %s image MIME", label);
            return NULL;
        }
        size_t n = jev_dec_wire_decoded_bytes(data.ptr, data.len);
        if (n > 4194304u || n > remaining) {
            jev_json_free(rows);
            jev_err_setf(err, 22, "%s decoded image byte limit", label);
            return NULL;
        }
        remaining -= n;
        jev_json_t *row = jev_json_obj();
        jev_json_obj_push_c(row, type_key, jev_json_str(mime.ptr, mime.len));
        jev_json_obj_push_c(row, "base64", jev_json_str(data.ptr, data.len));
        jev_json_arr_push(rows, row);
    }
    return rows;
}

static bool flat_images_push(jev_json_t *target, bool has_combined, const jev_json_t *arr,
                             const char *type_key, const char *label, jev_err_t *err) {
    if (!has_combined) return true;
    if (arr->u.arr.len > 4u) {
        jev_err_setf(err, 22, "%s image count limit", label);
        return false;
    }
    jev_json_t *rows = flat_image_rows(arr->u.arr.items, arr->u.arr.len, 8388608u,
                                       type_key, label, err);
    if (!rows) return false;
    jev_json_obj_push_c(target, "images", rows);
    return true;
}

static bool cloudflare_body(const jev_json_t *state, const jev_json_member_t *qs, size_t qlen,
                            const jev_json_t *req, jev_str_t model, jev_buf_t *out,
                            jev_err_t *err) {
    static const char *const clef_models[] = {
        "clef", "clef-flash", "@cf/cloudflare/clef", "@cf/cloudflare/clef-flash"
    };
    if (!no_option(jev_json_field(req, "providerOptions"), err)) return false;
    bool has_combined = false;
    jev_json_t *combined = NULL;
    if (!combined_inline_images(req, false, &has_combined, &combined, err)) return false;

    if (str_in_list(model, clef_models, 4u)) {
        const char *selector = cloudflare_model(model, err);
        if (!selector) {
            jev_json_free(combined);
            return false;
        }
        if (qlen > 64u) {
            jev_json_free(combined);
            jev_err_set(err, 22, "Cloudflare question count limit");
            return false;
        }
        if (!cloudflare_questions(qs, qlen, err)) {
            jev_json_free(combined);
            return false;
        }
        jev_json_t *questions = standard_questions(qs, qlen, jev_str_c("cloudflare"), err);
        if (!questions) {
            jev_json_free(combined);
            return false;
        }
        jev_json_t *root = jev_json_obj();
        jev_json_obj_push_c(root, "model", jev_json_str_c(selector));
        jev_json_obj_push_c(root, "state", jev_json_clone(state));
        jev_json_obj_push_c(root, "questions", questions);
        bool ok = flat_images_push(root, has_combined, combined, "content_type", "Cloudflare", err);
        jev_json_free(combined);
        if (!ok) {
            jev_json_free(root);
            return false;
        }
        ok = jev_codec_encode_with_limit(root, 13631488u, out, err);
        jev_json_free(root);
        return ok;
    }

    if (!no_images_check(has_combined, combined, err)) {
        jev_json_free(combined);
        return false;
    }
    jev_json_free(combined);
    jev_json_t *questions = standard_questions(qs, qlen, jev_str_c("cloudflare"), err);
    if (!questions) return false;
    jev_json_t *input = jev_json_obj();
    jev_json_obj_push_c(input, "state", jev_json_clone(state));
    jev_json_obj_push_c(input, "questions", questions);
    jev_json_t *root = jev_json_obj();
    jev_json_obj_push_c(root, "model", jev_json_str(model.ptr, model.len));
    jev_json_obj_push_c(root, "input", input);
    bool ok = jev_codec_encode_with_limit(root, JEV_DEC_WIRE_BYTES_MAX, out, err);
    jev_json_free(root);
    return ok;
}

static bool llama_body(const jev_json_t *state, const jev_json_member_t *qs, size_t qlen,
                       const jev_json_t *req, jev_str_t model, jev_buf_t *out, jev_err_t *err) {
    if (!no_option(jev_json_field(req, "providerOptions"), err)) return false;
    jev_json_t *questions = standard_questions(qs, qlen, jev_str_c("llama-system-one"), err);
    if (!questions) return false;
    jev_json_t *root = jev_json_obj();
    jev_json_obj_push_c(root, "model", jev_json_str(model.ptr, model.len));
    jev_json_obj_push_c(root, "state", jev_json_clone(state));
    jev_json_obj_push_c(root, "questions", questions);

    bool has_combined = false;
    jev_json_t *combined = NULL;
    if (!combined_inline_images(req, false, &has_combined, &combined, err)) {
        jev_json_free(root);
        return false;
    }
    if (has_combined) {
        jev_json_t *urls = jev_json_arr();
        jev_buf_t ubuf;
        jev_buf_init(&ubuf);
        for (size_t i = 0u; i < combined->u.arr.len; i++) {
            const jev_json_t *img = combined->u.arr.items[i];
            const jev_json_t *dv = jev_dec_w_need(img, "data", err);
            const jev_json_t *mv = dv ? jev_dec_w_need(img, "mimeType", err) : NULL;
            jev_str_t data, mime;
            if (!mv || !jev_dec_w_string(dv, &data, err) || !jev_dec_w_string(mv, &mime, err)) {
                jev_buf_free(&ubuf);
                jev_json_free(urls);
                jev_json_free(combined);
                jev_json_free(root);
                return false;
            }
            jev_buf_clear(&ubuf);
            jev_buf_append_c(&ubuf, "data:");
            jev_buf_append_str(&ubuf, mime);
            jev_buf_append_c(&ubuf, ";base64,");
            jev_buf_append_str(&ubuf, data);
            jev_json_arr_push(urls, jev_json_str(jev_buf_cstr(&ubuf), ubuf.len));
        }
        jev_buf_free(&ubuf);
        jev_json_obj_push_c(root, "images", urls);
    }
    jev_json_free(combined);
    bool ok = jev_codec_encode_with_limit(root, JEV_DEC_WIRE_BYTES_MAX, out, err);
    jev_json_free(root);
    return ok;
}

static jev_str_t provider_name(const jev_json_t *value) {
    if (value && value->kind == JEV_JSON_STR) {
        return jev_str_make(value->u.s.ptr, value->u.s.len);
    }
    return jev_str_make("", 0u);
}

bool jev_dec_wire_typesafe_route(jev_str_t provider, jev_str_t api) {
    return jev_str_eq_c(provider, "typesafe") && jev_str_eq_c(api, "system-one");
}

static bool standard_options_push(jev_json_t *target, const jev_json_t *value,
                                  jev_str_t provider, jev_str_t api, jev_err_t *err) {
    if (!value) return true;
    if (jev_dec_wire_typesafe_route(provider, api)) {
        static const char *const allowed[] = { "longContext" };
        const jev_json_member_t *fields = NULL;
        size_t flen = 0u;
        if (!jev_dec_w_object(value, &fields, &flen, err)) return false;
        if (!jev_dec_w_only(fields, flen, allowed, 1u)) {
            jev_err_set(err, 22, "unsupported TypeSafe option");
            return false;
        }
        return jev_dec_wire_optional_bool(jev_json_field(value, "longContext"), err);
    }
    const char *key = NULL;
    if (jev_str_eq_c(api, "vercel-evaluate")) {
        key = "providerOptions";
    } else if (jev_str_eq_c(provider, "openrouter")) {
        key = "provider";
    } else if (jev_str_eq_c(provider, "vercel") ||
               jev_str_eq_c(provider, "vercel-evaluate") ||
               jev_str_eq_c(provider, "vercel-decisions")) {
        key = "providerOptions";
    } else {
        jev_err_set(err, 22, "providerOptions unsupported by decision provider");
        return false;
    }
    jev_json_obj_push_c(target, key, jev_json_clone(value));
    return true;
}

static bool openai_cache_options(const jev_json_t *value, jev_err_t *err) {
    if (!value || value->kind == JEV_JSON_NULL) return true;
    static const char *const allowed[] = { "mode", "ttl" };
    static const char *const modes[] = { "implicit", "explicit" };
    static const char *const ttls[] = { "30m" };
    const jev_json_member_t *fields = NULL;
    size_t flen = 0u;
    if (!jev_dec_w_object(value, &fields, &flen, err)) return false;
    if (!jev_dec_w_only(fields, flen, allowed, 2u)) {
        jev_err_set(err, 22, "unsupported OpenAI prompt_cache_options field");
        return false;
    }
    const jev_json_t *m = jev_json_field(value, "mode");
    if (m && m->kind != JEV_JSON_NULL) {
        if (!optional_enum(m, modes, 2u, "invalid OpenAI prompt_cache_options mode", err)) {
            return false;
        }
    }
    return optional_enum(jev_json_field(value, "ttl"), ttls, 1u,
                         "invalid OpenAI prompt_cache_options ttl", err);
}

static bool openai_options(const jev_json_t *value, jev_str_t provider,
                           jev_json_t **out_extras, bool *out_input_json, jev_err_t *err) {
    *out_input_json = false;
    jev_json_t *extras = jev_json_obj();
    if (jev_str_eq_c(provider, "vercel-decisions")) {
        if (value) jev_json_obj_push_c(extras, "providerOptions", jev_json_clone(value));
        *out_extras = extras;
        return true;
    }
    if (!value) {
        *out_extras = extras;
        return true;
    }
    static const char *const allowed[] = {
        "safety_identifier", "prompt_cache_key", "prompt_cache_options", "inputJson"
    };
    const jev_json_member_t *fields = NULL;
    size_t flen = 0u;
    if (!jev_dec_w_object(value, &fields, &flen, err)) {
        jev_json_free(extras);
        return false;
    }
    if (!jev_dec_w_only(fields, flen, allowed, 4u)) {
        jev_json_free(extras);
        jev_err_set(err, 22, "unsupported OpenAI decision option");
        return false;
    }
    const jev_json_t *sid = jev_json_field(value, "safety_identifier");
    if (sid && sid->kind != JEV_JSON_NULL && !jev_dec_wire_optional_string(sid, 128u, err)) {
        jev_json_free(extras);
        return false;
    }
    const jev_json_t *pck = jev_json_field(value, "prompt_cache_key");
    if (pck && pck->kind != JEV_JSON_NULL && !jev_dec_wire_optional_string(pck, 64u, err)) {
        jev_json_free(extras);
        return false;
    }
    if (!openai_cache_options(jev_json_field(value, "prompt_cache_options"), err)) {
        jev_json_free(extras);
        return false;
    }
    const jev_json_t *ij = jev_json_field(value, "inputJson");
    if (!jev_dec_wire_optional_bool(ij, err)) {
        jev_json_free(extras);
        return false;
    }
    *out_input_json = (ij && ij->kind == JEV_JSON_BOOL && ij->u.b);
    for (size_t i = 0u; i < flen; i++) {
        if (fields[i].key_len == 9u && memcmp(fields[i].key, "inputJson", 9u) == 0) continue;
        jev_json_obj_push(extras, fields[i].key, fields[i].key_len, jev_json_clone(fields[i].val));
    }
    *out_extras = extras;
    return true;
}

static bool gemini_question_id(const char *id, size_t len) {
    if (len < 1u || len > 64u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = (unsigned char)id[i];
        if (!is_ascii_alnum(b) && b != '_' && b != '-') return false;
    }
    return true;
}

static bool gemini_choice_key(const char *key, size_t len) {
    if (len == 0u || jev_text_cp_length(key, len) > 128u ||
        !jev_dec_wire_string_cost(len, 512u, NULL) ||
        !jev_dec_wire_clean(key, len)) {
        return false;
    }
    if (key[0] == ' ' || key[len - 1u] == ' ') return false;
    size_t i = 0u;
    while (i < len) {
        uint32_t cp = 0u;
        size_t w = jev_text_utf8_next((const uint8_t *)(key + i), len - i, &cp);
        if (w == 0u) return false;
        if (cp != 0x20u && is_unicode_whitespace(cp)) return false;
        i += w;
    }
    return true;
}

static bool gemini_noul_criteria(const jev_json_t *value, jev_json_t *target, jev_err_t *err) {
    if (!value) return true;
    const jev_json_member_t *fields = NULL;
    size_t flen = 0u;
    if (!jev_dec_w_object(value, &fields, &flen, err)) return false;
    jev_json_t *mapped = jev_json_obj();
    jev_buf_t tbuf;
    jev_buf_init(&tbuf);
    for (size_t i = 0u; i < flen; i++) {
        jev_str_t k = jev_str_make(fields[i].key, fields[i].key_len);
        if (jev_str_eq_c(k, "true") || jev_str_eq_c(k, "false")) {
            jev_buf_clear(&tbuf);
            if (!text_of(fields[i].val, &tbuf, err)) {
                jev_buf_free(&tbuf);
                jev_json_free(mapped);
                return false;
            }
            jev_json_obj_push_c(mapped,
                                jev_str_eq_c(k, "true") ? "true_description" : "false_description",
                                jev_json_str(jev_buf_cstr(&tbuf), tbuf.len));
        }
    }
    jev_buf_free(&tbuf);
    if (mapped->u.obj.len == 0u) {
        jev_json_free(mapped);
    } else {
        jev_json_obj_push_c(target, "criteria", mapped);
    }
    return true;
}

static jev_json_t *gemini_questions(const jev_json_member_t *qs, size_t qlen, jev_err_t *err) {
    if (!no_question_images(qs, qlen, "Gemini question instructions are text-only", err)) {
        return NULL;
    }
    jev_json_t *out = jev_json_obj();
    jev_buf_t ibuf, tbuf;
    jev_buf_init(&ibuf);
    jev_buf_init(&tbuf);
    for (size_t i = 0u; i < qlen; i++) {
        if (!gemini_question_id(qs[i].key, qs[i].key_len)) {
            jev_buf_free(&ibuf);
            jev_buf_free(&tbuf);
            jev_json_free(out);
            jev_err_set(err, 22, "invalid Gemini question id");
            return NULL;
        }
        const jev_json_t *q = qs[i].val;
        const jev_json_t *tv = jev_dec_w_need(q, "type", err);
        jev_str_t raw_k;
        if (!tv || !jev_dec_w_string(tv, &raw_k, err)) {
            jev_buf_free(&ibuf);
            jev_buf_free(&tbuf);
            jev_json_free(out);
            return NULL;
        }
        jev_str_t k = jev_dec_wire_kind(raw_k);
        const jev_json_t *iv = jev_dec_w_need(q, "instructions", err);
        jev_buf_clear(&ibuf);
        if (!iv || !text_of(iv, &ibuf, err)) {
            jev_buf_free(&ibuf);
            jev_buf_free(&tbuf);
            jev_json_free(out);
            return NULL;
        }
        if (ibuf.len == 0u) {
            jev_buf_free(&ibuf);
            jev_buf_free(&tbuf);
            jev_json_free(out);
            jev_err_set(err, 22, "invalid Gemini instructions");
            return NULL;
        }

        if (jev_str_eq_c(k, "boolean")) {
            jev_json_t *m = jev_json_obj();
            jev_json_obj_push_c(m, "type", jev_json_str_c("noul"));
            jev_json_obj_push_c(m, "instructions", jev_json_str(jev_buf_cstr(&ibuf), ibuf.len));
            if (!gemini_noul_criteria(jev_json_field(q, "criteria"), m, err)) {
                jev_json_free(m);
                jev_buf_free(&ibuf);
                jev_buf_free(&tbuf);
                jev_json_free(out);
                return NULL;
            }
            jev_json_obj_push(out, qs[i].key, qs[i].key_len, m);
        } else if (jev_str_eq_c(k, "choice")) {
            const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
            const jev_json_member_t *cfields = NULL;
            size_t clen = 0u;
            if (!cv || !jev_dec_w_object(cv, &cfields, &clen, err)) {
                jev_buf_free(&ibuf);
                jev_buf_free(&tbuf);
                jev_json_free(out);
                return NULL;
            }
            if (clen < 2u || clen > 255u) {
                jev_buf_free(&ibuf);
                jev_buf_free(&tbuf);
                jev_json_free(out);
                jev_err_set(err, 22, "Gemini choice requires 2..255 options");
                return NULL;
            }
            jev_json_t *mapped = jev_json_obj();
            for (size_t j = 0u; j < clen; j++) {
                if (!gemini_choice_key(cfields[j].key, cfields[j].key_len)) {
                    jev_json_free(mapped);
                    jev_buf_free(&ibuf);
                    jev_buf_free(&tbuf);
                    jev_json_free(out);
                    jev_err_set(err, 22, "invalid Gemini choice key");
                    return NULL;
                }
                if (cfields[j].val->kind == JEV_JSON_NULL) {
                    jev_json_obj_push(mapped, cfields[j].key, cfields[j].key_len, jev_json_str_c(""));
                } else {
                    jev_buf_clear(&tbuf);
                    if (!text_of(cfields[j].val, &tbuf, err)) {
                        jev_json_free(mapped);
                        jev_buf_free(&ibuf);
                        jev_buf_free(&tbuf);
                        jev_json_free(out);
                        return NULL;
                    }
                    jev_json_obj_push(mapped, cfields[j].key, cfields[j].key_len,
                                      jev_json_str(jev_buf_cstr(&tbuf), tbuf.len));
                }
            }
            jev_json_t *m = jev_json_obj();
            jev_json_obj_push_c(m, "type", jev_json_str_c("choice"));
            jev_json_obj_push_c(m, "instructions", jev_json_str(jev_buf_cstr(&ibuf), ibuf.len));
            jev_json_obj_push_c(m, "criteria", mapped);
            jev_json_obj_push(out, qs[i].key, qs[i].key_len, m);
        } else if (jev_str_eq_c(k, "score")) {
            const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
            jev_json_t *const *items = NULL;
            size_t ilen = 0u;
            if (!cv || !jev_dec_w_array(cv, &items, &ilen, err)) {
                jev_buf_free(&ibuf);
                jev_buf_free(&tbuf);
                jev_json_free(out);
                return NULL;
            }
            if (ilen < 2u || ilen > 255u) {
                jev_buf_free(&ibuf);
                jev_buf_free(&tbuf);
                jev_json_free(out);
                jev_err_set(err, 22, "Gemini score requires 2..255 levels");
                return NULL;
            }
            jev_json_t *mapped = jev_json_arr();
            for (size_t j = 0u; j < ilen; j++) {
                jev_buf_clear(&tbuf);
                if (!text_of(items[j], &tbuf, err)) {
                    jev_json_free(mapped);
                    jev_buf_free(&ibuf);
                    jev_buf_free(&tbuf);
                    jev_json_free(out);
                    return NULL;
                }
                if (tbuf.len == 0u) {
                    jev_json_free(mapped);
                    jev_buf_free(&ibuf);
                    jev_buf_free(&tbuf);
                    jev_json_free(out);
                    jev_err_set(err, 22, "Gemini score level must not be empty");
                    return NULL;
                }
                jev_json_arr_push(mapped, jev_json_str(jev_buf_cstr(&tbuf), tbuf.len));
            }
            jev_json_t *m = jev_json_obj();
            jev_json_obj_push_c(m, "type", jev_json_str_c("score"));
            jev_json_obj_push_c(m, "instructions", jev_json_str(jev_buf_cstr(&ibuf), ibuf.len));
            jev_json_obj_push_c(m, "criteria", mapped);
            jev_json_obj_push(out, qs[i].key, qs[i].key_len, m);
        } else {
            jev_buf_free(&ibuf);
            jev_buf_free(&tbuf);
            jev_json_free(out);
            jev_err_set(err, 22, "unsupported Gemini question type");
            return NULL;
        }
    }
    jev_buf_free(&ibuf);
    jev_buf_free(&tbuf);
    return out;
}

static jev_json_t *gemini_media_block(const jev_json_t *item, jev_err_t *err) {
    const jev_json_t *tv = jev_json_field(item, "type");
    jev_str_t kind_text = jev_str_c("image");
    if (tv && !jev_dec_w_string(tv, &kind_text, err)) return NULL;

    const jev_json_t *mv = jev_dec_w_need(item, "mimeType", err);
    if (!mv) return NULL;

    jev_json_t *base = jev_json_obj();
    jev_json_obj_push_c(base, "type", jev_json_str(kind_text.ptr, kind_text.len));
    const jev_json_t *d = jev_json_field(item, "data");
    if (d) jev_json_obj_push_c(base, "data", jev_json_clone(d));
    const jev_json_t *u = jev_json_field(item, "uri");
    if (u) jev_json_obj_push_c(base, "uri", jev_json_clone(u));
    jev_json_obj_push_c(base, "mime_type", jev_json_clone(mv));

    if (jev_str_eq_c(kind_text, "image")) {
        const jev_json_t *r = jev_json_field(item, "resolution");
        if (r) jev_json_obj_push_c(base, "resolution", jev_json_clone(r));
    } else if (jev_str_eq_c(kind_text, "audio")) {
        const jev_json_t *ch = jev_json_field(item, "channels");
        const jev_json_t *sr = jev_json_field(item, "sampleRate");
        const jev_json_t *pr = jev_json_field(item, "processing");
        if (ch) jev_json_obj_push_c(base, "channels", jev_json_clone(ch));
        if (sr) jev_json_obj_push_c(base, "sample_rate", jev_json_clone(sr));
        if (pr) jev_json_obj_push_c(base, "processing", jev_json_clone(pr));
    } else if (jev_str_eq_c(kind_text, "video")) {
        const jev_json_t *r = jev_json_field(item, "resolution");
        const jev_json_t *pr = jev_json_field(item, "processing");
        const jev_json_t *nm = jev_json_field(item, "name");
        if (r) jev_json_obj_push_c(base, "resolution", jev_json_clone(r));
        if (pr) jev_json_obj_push_c(base, "processing", jev_json_clone(pr));
        if (nm) jev_json_obj_push_c(base, "name", jev_json_clone(nm));
    } else {
        const jev_json_t *r = jev_json_field(item, "resolution");
        const jev_json_t *pr = jev_json_field(item, "processing");
        if (r) jev_json_obj_push_c(base, "resolution", jev_json_clone(r));
        if (pr) jev_json_obj_push_c(base, "processing", jev_json_clone(pr));
    }
    return base;
}

static bool gemini_body(const jev_json_t *state, const jev_json_member_t *qs, size_t qlen,
                        const jev_json_t *req, jev_str_t model, jev_buf_t *out, jev_err_t *err) {
    if (!no_option(jev_json_field(req, "providerOptions"), err)) return false;
    jev_json_t *blocks = jev_json_arr();
    const jev_json_t *imgs = jev_json_field(req, "images");
    if (imgs) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(imgs, &items, &len, err)) {
            jev_json_free(blocks);
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            jev_json_t *b = gemini_media_block(items[i], err);
            if (!b) {
                jev_json_free(blocks);
                return false;
            }
            jev_json_arr_push(blocks, b);
        }
    }
    const jev_json_t *media = jev_json_field(req, "media");
    if (media) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(media, &items, &len, err)) {
            jev_json_free(blocks);
            return false;
        }
        for (size_t i = 0u; i < len; i++) {
            jev_json_t *b = gemini_media_block(items[i], err);
            if (!b) {
                jev_json_free(blocks);
                return false;
            }
            jev_json_arr_push(blocks, b);
        }
    }
    jev_buf_t state_text;
    jev_buf_init(&state_text);
    if (!text_of(state, &state_text, err)) {
        jev_buf_free(&state_text);
        jev_json_free(blocks);
        return false;
    }
    jev_json_t *input = NULL;
    if (blocks->u.arr.len == 0u) {
        jev_json_free(blocks);
        if (state_text.len == 0u) {
            jev_buf_free(&state_text);
            jev_err_set(err, 22, "Gemini input must not be empty");
            return false;
        }
        input = jev_json_str(jev_buf_cstr(&state_text), state_text.len);
    } else {
        jev_json_t *all = jev_json_arr();
        if (state_text.len > 0u) {
            jev_json_t *tp = jev_json_obj();
            jev_json_obj_push_c(tp, "type", jev_json_str_c("text"));
            jev_json_obj_push_c(tp, "text", jev_json_str(jev_buf_cstr(&state_text), state_text.len));
            jev_json_arr_push(all, tp);
        }
        for (size_t i = 0u; i < blocks->u.arr.len; i++) {
            jev_json_arr_push(all, jev_json_clone(blocks->u.arr.items[i]));
        }
        jev_json_free(blocks);
        input = all;
    }
    jev_buf_free(&state_text);

    jev_json_t *questions = gemini_questions(qs, qlen, err);
    if (!questions) {
        jev_json_free(input);
        return false;
    }
    jev_json_t *root = jev_json_obj();
    jev_json_obj_push_c(root, "model", jev_json_str(model.ptr, model.len));
    jev_json_obj_push_c(root, "input", input);
    jev_json_obj_push_c(root, "questions", questions);
    bool ok = jev_codec_encode_with_limit(root, JEV_DEC_WIRE_BYTES_MAX, out, err);
    jev_json_free(root);
    return ok;
}

static bool has_box(const jev_json_member_t *qs, size_t qlen) {
    for (size_t i = 0u; i < qlen; i++) {
        jev_str_t k = jev_dec_wire_kind(provider_name(jev_json_field(qs[i].val, "type")));
        if (jev_str_eq_c(k, "box")) return true;
    }
    return false;
}

static bool typesafe_assets_push(jev_json_t *target, bool has_combined, const jev_json_t *arr,
                                 const jev_json_member_t *qs, size_t qlen, jev_err_t *err) {
    size_t len = (has_combined && arr) ? arr->u.arr.len : 0u;
    if (has_box(qs, qlen) && len == 0u) {
        jev_err_set(err, 22, "Box questions need an image");
        return false;
    }
    if (len == 0u) return true;

    jev_strvec_t seen;
    jev_strvec_init(&seen);
    size_t budget = 65536u;
    jev_json_t *rows = jev_json_obj();
    for (size_t i = 0u; i < len; i++) {
        const jev_json_t *image = arr->u.arr.items[i];
        const jev_json_t *rv = jev_json_field(image, "ref");
        if (!rv || rv->kind != JEV_JSON_STR) {
            jev_strvec_free(&seen);
            jev_json_free(rows);
            jev_err_set(
                err, 22,
                "TypeSafe images need a ref that appears in the state, instructions or criteria");
            return false;
        }
        if (jev_strvec_contains(&seen, rv->u.s.ptr, rv->u.s.len)) {
            jev_strvec_free(&seen);
            jev_json_free(rows);
            jev_err_set(err, 22, "duplicate TypeSafe image ref");
            return false;
        }
        size_t left = 0u;
        if (!jev_dec_wire_string_cost(rv->u.s.len, budget, &left)) {
            jev_strvec_free(&seen);
            jev_json_free(rows);
            jev_err_set(err, 22, "TypeSafe image refs exceed 65536 bytes");
            return false;
        }
        const jev_json_t *dv = jev_dec_w_need(image, "data", err);
        const jev_json_t *mv = dv ? jev_dec_w_need(image, "mimeType", err) : NULL;
        jev_str_t data, mime;
        if (!mv || !jev_dec_w_string(dv, &data, err) || !jev_dec_w_string(mv, &mime, err)) {
            jev_strvec_free(&seen);
            jev_json_free(rows);
            return false;
        }
        const char *fmt = NULL;
        if (jev_str_eq_c(mime, "image/png")) fmt = "png";
        else if (jev_str_eq_c(mime, "image/jpeg")) fmt = "jpg";
        else {
            jev_strvec_free(&seen);
            jev_json_free(rows);
            jev_err_set(err, 22, "unsupported TypeSafe image MIME");
            return false;
        }
        jev_strvec_push_n(&seen, rv->u.s.ptr, rv->u.s.len);
        budget = left;
        jev_json_t *asset = jev_json_obj();
        jev_json_obj_push_c(asset, "type", jev_json_str_c("image"));
        jev_json_obj_push_c(asset, "format", jev_json_str_c(fmt));
        jev_json_obj_push_c(asset, "data_base64", jev_json_str(data.ptr, data.len));
        jev_json_obj_push(rows, rv->u.s.ptr, rv->u.s.len, asset);
    }
    jev_strvec_free(&seen);
    jev_json_obj_push_c(target, "assets", rows);
    return true;
}

static bool native_body(const jev_json_t *req, jev_str_t api, jev_str_t model,
                        jev_buf_t *out, jev_err_t *err) {
    if (!no_option(jev_json_field(req, "temperature"), err)) return false;
    const jev_json_t *state = jev_dec_w_need(req, "state", err);
    if (!state) return false;
    const jev_json_t *qval = jev_dec_w_need(req, "questions", err);
    if (!qval) return false;
    const jev_json_member_t *qs = NULL;
    size_t qlen = 0u;
    if (!jev_dec_w_object(qval, &qs, &qlen, err)) return false;

    if (jev_str_eq_c(api, "cloudflare")) {
        return cloudflare_body(state, qs, qlen, req, model, out, err);
    }
    if (jev_str_eq_c(api, "llama-system-one")) {
        return llama_body(state, qs, qlen, req, model, out, err);
    }
    if (jev_str_eq_c(api, "gemini-decisions")) {
        return gemini_body(state, qs, qlen, req, model, out, err);
    }
    if (jev_str_eq_c(api, "openai-decisions")) {
        jev_str_t provider = provider_name(jev_json_field(req, "provider"));
        jev_json_t *extras = NULL;
        bool input_json = false;
        if (!openai_options(jev_json_field(req, "providerOptions"), provider,
                            &extras, &input_json, err)) {
            return false;
        }
        jev_json_t *input = openai_input(state, jev_json_field(req, "images"),
                                         jev_json_field(req, "media"), input_json, err);
        if (!input) {
            jev_json_free(extras);
            return false;
        }
        jev_json_t *questions = openai_questions(qs, qlen, !jev_str_eq_c(provider, "vercel-decisions"),
                                                 err);
        if (!questions) {
            jev_json_free(input);
            jev_json_free(extras);
            return false;
        }
        jev_json_t *root = jev_json_obj();
        jev_json_obj_push_c(root, "model", jev_json_str(model.ptr, model.len));
        jev_json_obj_push_c(root, "input", input);
        jev_json_obj_push_c(root, "questions", questions);
        for (size_t i = 0u; i < extras->u.obj.len; i++) {
            const jev_json_member_t *m = &extras->u.obj.fields[i];
            jev_json_obj_push(root, m->key, m->key_len, jev_json_clone(m->val));
        }
        jev_json_free(extras);
        bool ok = jev_codec_encode_with_limit(root, JEV_DEC_WIRE_BYTES_MAX, out, err);
        jev_json_free(root);
        return ok;
    }
    if (jev_str_eq_c(api, "system-one") || jev_str_eq_c(api, "vercel-evaluate")) {
        jev_str_t raw_provider = provider_name(jev_json_field(req, "provider"));
        jev_str_t provider = jev_str_eq_c(api, "system-one") ? raw_provider : jev_str_make("", 0u);
        bool subq = jev_str_eq_c(provider, "subq");

        bool has_combined = false;
        jev_json_t *combined = NULL;
        if (!combined_inline_images(req, false, &has_combined, &combined, err)) return false;

        jev_json_t *img_fields = jev_json_obj();
        bool img_ok = true;
        if (jev_str_eq_c(provider, "subq")) {
            img_ok = flat_images_push(img_fields, has_combined, combined, "mediaType", "SubQ", err);
        } else if (jev_str_eq_c(provider, "typesafe")) {
            img_ok = typesafe_assets_push(img_fields, has_combined, combined, qs, qlen, err);
        } else {
            img_ok = no_images_check(has_combined, combined, err);
        }
        jev_json_free(combined);
        if (!img_ok) {
            jev_json_free(img_fields);
            return false;
        }

        jev_json_t *questions = standard_questions(qs, qlen, api, err);
        if (!questions) {
            jev_json_free(img_fields);
            return false;
        }
        jev_json_t *root = jev_json_obj();
        jev_json_obj_push_c(root, "state", jev_json_clone(state));
        jev_json_obj_push_c(root, "questions", questions);
        jev_json_obj_push_c(root, "model", jev_json_str(model.ptr, model.len));
        if (!standard_options_push(root, jev_json_field(req, "providerOptions"),
                                   raw_provider, api, err)) {
            jev_json_free(img_fields);
            jev_json_free(root);
            return false;
        }
        for (size_t i = 0u; i < img_fields->u.obj.len; i++) {
            const jev_json_member_t *m = &img_fields->u.obj.fields[i];
            jev_json_obj_push(root, m->key, m->key_len, jev_json_clone(m->val));
        }
        jev_json_free(img_fields);
        bool ok = jev_codec_encode_with_limit(root, subq ? 13631488u : JEV_DEC_WIRE_BYTES_MAX,
                                              out, err);
        jev_json_free(root);
        return ok;
    }

    jev_err_set(err, 22, "unsupported decision API");
    return false;
}

static bool generated_body(const jev_json_t *req, jev_str_t api, jev_str_t model,
                           jev_buf_t *out, jev_err_t *err) {
    const jev_json_t *state = jev_dec_w_need(req, "state", err);
    if (!state) return false;
    const jev_json_t *qs = jev_dec_w_need(req, "questions", err);
    if (!qs) return false;
    const jev_json_member_t *qfields = NULL;
    size_t qlen = 0u;
    if (!jev_dec_w_object(qs, &qfields, &qlen, err)) return false;
    if (!no_question_images(qfields, qlen,
                            "Per-question images are supported only by direct openai-decisions",
                            err)) {
        return false;
    }

    const jev_json_t *po = jev_json_field(req, "providerOptions");
    const jev_json_member_t *po_fields = NULL;
    size_t po_len = 0u;
    if (po && !jev_dec_w_object(po, &po_fields, &po_len, err)) return false;

    jev_json_t *opt_obj = jev_json_obj();
    const jev_json_t *temp = jev_json_field(req, "temperature");
    if (temp) {
        if (!jev_str_eq_c(api, "google")) {
            jev_json_free(opt_obj);
            jev_err_set(err, 22, "temperature unsupported by decision API");
            return false;
        }
        if (jev_dec_w_named(po_fields, po_len, "temperature")) {
            jev_json_free(opt_obj);
            jev_err_set(err, 22, "duplicate temperature option");
            return false;
        }
        jev_json_obj_push_c(opt_obj, "temperature", jev_json_clone(temp));
    }
    for (size_t i = 0u; i < po_len; i++) {
        jev_json_obj_push(opt_obj, po_fields[i].key, po_fields[i].key_len,
                          jev_json_clone(po_fields[i].val));
    }

    bool has_combined = false;
    jev_json_t *combined = NULL;
    if (!combined_inline_images(req, jev_str_eq_c(api, "google"),
                                &has_combined, &combined, err)) {
        jev_json_free(opt_obj);
        return false;
    }

    jev_json_t *projected = jev_json_obj();
    jev_json_obj_push_c(projected, "state", jev_json_clone(state));
    jev_json_obj_push_c(projected, "questions", jev_json_clone(qs));
    jev_json_obj_push_c(projected, "model", jev_json_str(model.ptr, model.len));
    jev_json_obj_push_c(projected, "providerOptions", opt_obj);

    if (has_combined) {
        jev_json_t *stripped = jev_json_arr();
        for (size_t i = 0u; i < combined->u.arr.len; i++) {
            const jev_json_t *img = combined->u.arr.items[i];
            const jev_json_t *dv = jev_dec_w_need(img, "data", err);
            const jev_json_t *mv = dv ? jev_dec_w_need(img, "mimeType", err) : NULL;
            if (!mv) {
                jev_json_free(stripped);
                jev_json_free(combined);
                jev_json_free(projected);
                return false;
            }
            jev_json_t *m = jev_json_obj();
            const jev_json_t *tv = jev_json_field(img, "type");
            if (tv) jev_json_obj_push_c(m, "type", jev_json_clone(tv));
            jev_json_obj_push_c(m, "data", jev_json_clone(dv));
            jev_json_obj_push_c(m, "mimeType", jev_json_clone(mv));
            jev_json_arr_push(stripped, m);
        }
        jev_json_obj_push_c(projected, "images", stripped);
    }
    jev_json_free(combined);
    bool ok = jev_dec_gen_body(projected, api, model, out, err);
    jev_json_free(projected);
    return ok;
}

bool jev_dec_wire_body(const jev_json_t *value, jev_str_t api, jev_str_t model,
                       jev_buf_t *out, jev_err_t *err) {
    if (!check_request(value, err)) return false;
    jev_json_t *mjson = jev_json_str(model.ptr, model.len);
    bool mok = jev_dec_wire_optional_model(mjson, err);
    jev_json_free(mjson);
    if (!mok) return false;

    const jev_json_t *qval = jev_dec_w_need(value, "questions", err);
    const jev_json_member_t *qfields = NULL;
    size_t qlen = 0u;
    if (!qval || !jev_dec_w_object(qval, &qfields, &qlen, err)) return false;
    if (has_box(qfields, qlen) &&
        !jev_dec_wire_typesafe_route(provider_name(jev_json_field(value, "provider")), api)) {
        jev_err_set(err, 22, "Box questions are supported only by TypeSafe");
        return false;
    }
    if (jev_str_eq_c(api, "anthropic") || jev_str_eq_c(api, "google")) {
        return generated_body(value, api, model, out, err);
    }
    return native_body(value, api, model, out, err);
}

void jev_dec_wire_headers(const jev_json_t *req, jev_str_t provider, jev_str_t api,
                          jev_strvec_t *out) {
    jev_strvec_init(out);
    if (!jev_dec_wire_typesafe_route(provider, api)) return;
    const jev_json_t *imgs = jev_json_field(req, "images");
    const jev_json_t *media = jev_json_field(req, "media");
    bool has_imgs = (imgs && imgs->kind == JEV_JSON_ARR && imgs->u.arr.len > 0u) ||
                    (media && media->kind == JEV_JSON_ARR && media->u.arr.len > 0u);
    if (has_imgs) {
        jev_strvec_push(out, JEV_DEC_WIRE_TYPESAFE_IMAGES);
    }
    const jev_json_t *opts = jev_json_field(req, "providerOptions");
    if (opts) {
        const jev_json_t *lc = jev_json_field(opts, "longContext");
        if (lc && lc->kind == JEV_JSON_BOOL && lc->u.b) {
            jev_strvec_push(out, JEV_DEC_WIRE_TYPESAFE_LONG_CONTEXT);
        }
    }
}

/* ---- Usage -------------------------------------------------------------- */

static bool opt_count(const jev_json_t *value, bool *has_val, uint64_t *out, jev_err_t *err) {
    if (!value || value->kind == JEV_JSON_NULL) {
        *has_val = false;
        *out = 0u;
        return true;
    }
    if (!jev_dec_w_scalar(value, 0u, JEV_DEC_W_NAT_MAX, out, err)) return false;
    *has_val = true;
    return true;
}

static bool usage_counts(const jev_json_t *u, const char *input_key, const char *output_key,
                         jev_dec_counts_t *out, jev_err_t *err) {
    if (!jev_dec_w_object(u, NULL, NULL, err)) return false;
    bool hi = false, ho = false;
    uint64_t iv = 0u, ov = 0u;
    if (!opt_count(jev_json_field(u, input_key), &hi, &iv, err)) return false;
    if (!opt_count(jev_json_field(u, output_key), &ho, &ov, err)) return false;
    out->present = hi && ho;
    out->input = out->present ? iv : 0u;
    out->output = out->present ? ov : 0u;
    memset(out->_pad, 0, sizeof(out->_pad));
    return true;
}

bool jev_dec_wire_maybe_usage(const jev_json_t *value, const char *in_key, const char *out_key,
                              jev_dec_counts_t *out, jev_err_t *err) {
    if (!value || value->kind == JEV_JSON_NULL) {
        out->input = 0u;
        out->output = 0u;
        out->present = false;
        memset(out->_pad, 0, sizeof(out->_pad));
        return true;
    }
    return usage_counts(value, in_key, out_key, out, err);
}

static const jev_json_t *cloudflare_result(const jev_json_t *value, jev_err_t *err) {
    const jev_json_t *result = jev_dec_w_need(value, "result", err);
    if (!result) return NULL;
    const jev_json_t *st = jev_json_field(result, "state");
    if (!st) return result;
    if (st->kind == JEV_JSON_STR &&
        jev_str_eq_c(jev_str_make(st->u.s.ptr, st->u.s.len), "Completed")) {
        return jev_dec_w_need(result, "result", err);
    }
    jev_err_set(err, 22, "Cloudflare decision not completed");
    return NULL;
}

static bool count_add(uint64_t a, uint64_t b, uint64_t *out, jev_err_t *err) {
    uint64_t room = (JEV_DEC_W_NAT_MAX >= b) ? (JEV_DEC_W_NAT_MAX - b) : UINT64_C(0);
    if (a > room) {
        jev_err_set(err, 22, "usage overflow");
        return false;
    }
    *out = a + b;
    return true;
}

static bool gemini_usage_of(const jev_json_t *u, jev_dec_counts_t *out_counts,
                            jev_json_t **out_in_json, jev_json_t **out_out_json, jev_err_t *err) {
    if (!u || u->kind == JEV_JSON_NULL) {
        if (out_counts) {
            out_counts->input = 0u;
            out_counts->output = 0u;
            out_counts->present = false;
            memset(out_counts->_pad, 0, sizeof(out_counts->_pad));
        }
        if (out_in_json) *out_in_json = jev_json_null();
        if (out_out_json) *out_out_json = jev_json_null();
        return true;
    }
    if (!jev_dec_w_object(u, NULL, NULL, err)) return false;
    const jev_json_t *raw_input = jev_json_field(u, "total_input_tokens");
    const jev_json_t *raw_output = jev_json_field(u, "total_output_tokens");
    bool hi = false, ho_raw = false, hth = false, htool = false, htot = false;
    uint64_t iv = 0u, ov_raw = 0u, th = 0u, tool = 0u, tot = 0u;
    if (!opt_count(raw_input, &hi, &iv, err)) return false;
    if (!opt_count(raw_output, &ho_raw, &ov_raw, err)) return false;
    if (!opt_count(jev_json_field(u, "total_thought_tokens"), &hth, &th, err)) return false;
    if (!opt_count(jev_json_field(u, "total_tool_use_tokens"), &htool, &tool, err)) return false;
    if (!opt_count(jev_json_field(u, "total_tokens"), &htot, &tot, err)) return false;

    if (htool && tool != 0u) {
        jev_err_set(err, 22, "indeterminate Gemini tool usage");
        return false;
    }
    bool inferred_zero = hi && !ho_raw && (!hth || th == 0u) && (!htot || tot == iv);
    bool has_base_out = inferred_zero || ho_raw;
    uint64_t base_out = inferred_zero ? UINT64_C(0) : ov_raw;

    bool ho = false;
    uint64_t ov = 0u;
    if (has_base_out) {
        if (hth) {
            if (!count_add(base_out, th, &ov, err)) return false;
        } else {
            ov = base_out;
        }
        ho = true;
    }
    if (htot) {
        if (!hi || !ho) {
            jev_err_set(err, 22, "indeterminate Gemini usage total");
            return false;
        }
        uint64_t sum = 0u;
        if (!count_add(iv, ov, &sum, err)) return false;
        if (sum != tot) {
            jev_err_set(err, 22, "conflicting Gemini usage total");
            return false;
        }
    }
    if (out_counts) {
        out_counts->present = hi && ho;
        out_counts->input = out_counts->present ? iv : 0u;
        out_counts->output = out_counts->present ? ov : 0u;
        memset(out_counts->_pad, 0, sizeof(out_counts->_pad));
    }
    if (out_in_json) {
        *out_in_json = raw_input ? jev_json_clone(raw_input) : jev_json_null();
    }
    if (out_out_json) {
        if (hth && ho) {
            *out_out_json = jev_json_num_u64(ov);
        } else if (inferred_zero) {
            *out_out_json = jev_json_num_c("0");
        } else {
            *out_out_json = raw_output ? jev_json_clone(raw_output) : jev_json_null();
        }
    }
    return true;
}

bool jev_dec_wire_raw_usage(const char *text, size_t len, jev_str_t api,
                            jev_dec_counts_t *out, jev_err_t *err) {
    jev_json_t *value = NULL;
    if (!jev_codec_read_with_limit(text, len, JEV_DEC_WIRE_BYTES_MAX, &value, err)) return false;
    if (!jev_dec_w_object(value, NULL, NULL, err)) {
        jev_json_free(value);
        return false;
    }
    bool ok = false;
    if (jev_str_eq_c(api, "cloudflare")) {
        const jev_json_t *cr = cloudflare_result(value, err);
        ok = cr && jev_dec_wire_maybe_usage(jev_json_field(cr, "usage"),
                                            "input_tokens", "output_tokens", out, err);
    } else if (jev_str_eq_c(api, "vercel-evaluate")) {
        ok = jev_dec_wire_maybe_usage(jev_json_field(value, "usage"),
                                      "inputTokens", "outputTokens", out, err);
    } else if (jev_str_eq_c(api, "gemini-decisions")) {
        ok = gemini_usage_of(jev_json_field(value, "usage"), out, NULL, NULL, err);
    } else if (jev_str_eq_c(api, "google") || jev_str_eq_c(api, "anthropic")) {
        jev_json_t *u = NULL;
        if (jev_dec_gen_raw_usage(value, api, &u, err)) {
            ok = usage_counts(u, "input_tokens", "output_tokens", out, err);
            jev_json_free(u);
        }
    } else if (jev_str_eq_c(api, "system-one") ||
               jev_str_eq_c(api, "llama-system-one") ||
               jev_str_eq_c(api, "openai-decisions")) {
        ok = jev_dec_wire_maybe_usage(jev_json_field(value, "usage"),
                                      "input_tokens", "output_tokens", out, err);
    } else {
        jev_err_set(err, 22, "unsupported decision API");
    }
    jev_json_free(value);
    return ok;
}

static jev_json_t *normalized_usage(const jev_json_t *value, const char *i_key,
                                    const char *o_key, jev_err_t *err) {
    if (!value || value->kind == JEV_JSON_NULL) {
        jev_json_t *obj = jev_json_obj();
        jev_json_obj_push_c(obj, "input_tokens", jev_json_null());
        jev_json_obj_push_c(obj, "output_tokens", jev_json_null());
        return obj;
    }
    jev_dec_counts_t dummy;
    if (!usage_counts(value, i_key, o_key, &dummy, err)) return NULL;
    const jev_json_t *iv = jev_json_field(value, i_key);
    const jev_json_t *ov = jev_json_field(value, o_key);
    jev_json_t *obj = jev_json_obj();
    jev_json_obj_push_c(obj, "input_tokens", iv ? jev_json_clone(iv) : jev_json_null());
    jev_json_obj_push_c(obj, "output_tokens", ov ? jev_json_clone(ov) : jev_json_null());
    return obj;
}

static jev_json_t *response_usage(const jev_json_t *value, jev_str_t api, jev_err_t *err) {
    if (jev_str_eq_c(api, "vercel-evaluate")) {
        return normalized_usage(jev_json_field(value, "usage"), "inputTokens", "outputTokens", err);
    }
    if (jev_str_eq_c(api, "gemini-decisions")) {
        jev_json_t *ij = NULL, *oj = NULL;
        if (!gemini_usage_of(jev_json_field(value, "usage"), NULL, &ij, &oj, err)) return NULL;
        jev_json_t *obj = jev_json_obj();
        jev_json_obj_push_c(obj, "input_tokens", ij);
        jev_json_obj_push_c(obj, "output_tokens", oj);
        return obj;
    }
    return normalized_usage(jev_json_field(value, "usage"), "input_tokens", "output_tokens", err);
}

/* ---- Replies ------------------------------------------------------------ */

static jev_json_t *unwrap_reply(const jev_json_t *value, jev_str_t api, jev_err_t *err) {
    if (jev_str_eq_c(api, "cloudflare")) {
        const jev_json_t *s = jev_dec_w_need(value, "success", err);
        if (!s) return NULL;
        if (s->kind != JEV_JSON_BOOL || !s->u.b) {
            jev_err_set(err, 22, "Cloudflare decision failed");
            return NULL;
        }
        const jev_json_t *cr = cloudflare_result(value, err);
        return cr ? jev_json_clone(cr) : NULL;
    }
    if (jev_str_eq_c(api, "anthropic") || jev_str_eq_c(api, "google")) {
        jev_json_t *out = NULL;
        return jev_dec_gen_unwrap(value, api, &out, err) ? out : NULL;
    }
    if (jev_str_eq_c(api, "system-one") ||
        jev_str_eq_c(api, "llama-system-one") ||
        jev_str_eq_c(api, "openai-decisions") ||
        jev_str_eq_c(api, "gemini-decisions") ||
        jev_str_eq_c(api, "vercel-evaluate")) {
        return jev_json_clone(value);
    }
    jev_err_set(err, 22, "unsupported decision API");
    return NULL;
}

static jev_json_t *response_answers(const jev_json_t *value, jev_str_t api, jev_err_t *err) {
    if (jev_str_eq_c(api, "openai-decisions")) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(value, &items, &len, err)) return NULL;
        jev_strvec_t seen;
        jev_strvec_init(&seen);
        jev_json_t *out = jev_json_obj();
        for (size_t i = 0u; i < len; i++) {
            const jev_json_t *nv = jev_dec_w_need(items[i], "name", err);
            jev_str_t name;
            if (!nv || !jev_dec_w_string(nv, &name, err)) {
                jev_strvec_free(&seen);
                jev_json_free(out);
                return NULL;
            }
            if (jev_strvec_contains(&seen, name.ptr, name.len)) {
                jev_strvec_free(&seen);
                jev_json_free(out);
                jev_err_set(err, 22, "duplicate answer name");
                return NULL;
            }
            jev_strvec_push_n(&seen, name.ptr, name.len);
            jev_json_obj_push(out, name.ptr, name.len, jev_json_clone(items[i]));
        }
        jev_strvec_free(&seen);
        return out;
    }
    if (!jev_dec_w_object(value, NULL, NULL, err)) return NULL;
    return jev_json_clone(value);
}

static bool confidence_push(jev_json_t *target, const jev_json_t *value, jev_err_t *err) {
    if (!value) return true;
    jev_decimal_t d = {0};
    if (!jev_dec_w_probability(value, &d, err)) return false;
    jev_decimal_free(&d);
    jev_json_obj_push_c(target, "confidence", jev_json_clone(value));
    return true;
}

static jev_json_t *distribution_object(const jev_json_t *value, jev_str_t k,
                                       jev_str_t api, jev_err_t *err) {
    if (jev_str_eq_c(api, "openai-decisions")) {
        jev_json_t *const *items = NULL;
        size_t len = 0u;
        if (!jev_dec_w_array(value, &items, &len, err)) return NULL;
        jev_strvec_t seen;
        jev_strvec_init(&seen);
        jev_json_t *out = jev_json_obj();
        jev_buf_t kbuf;
        jev_buf_init(&kbuf);
        for (size_t i = 0u; i < len; i++) {
            const jev_json_t *val = jev_dec_w_need(items[i], "value", err);
            if (!val) {
                jev_buf_free(&kbuf);
                jev_strvec_free(&seen);
                jev_json_free(out);
                return NULL;
            }
            jev_buf_clear(&kbuf);
            if (jev_str_eq_c(k, "score")) {
                uint64_t sc = 0u;
                if (!jev_dec_w_scalar(val, 0u, 9u, &sc, err)) {
                    jev_buf_free(&kbuf);
                    jev_strvec_free(&seen);
                    jev_json_free(out);
                    return NULL;
                }
                jev_buf_append_u64(&kbuf, sc);
            } else {
                jev_str_t s;
                if (!jev_dec_w_string(val, &s, err)) {
                    jev_buf_free(&kbuf);
                    jev_strvec_free(&seen);
                    jev_json_free(out);
                    return NULL;
                }
                jev_buf_append_str(&kbuf, s);
            }
            if (jev_strvec_contains(&seen, jev_buf_cstr(&kbuf), kbuf.len)) {
                jev_buf_free(&kbuf);
                jev_strvec_free(&seen);
                jev_json_free(out);
                jev_err_set(err, 22, "duplicate probability value");
                return NULL;
            }
            const jev_json_t *p = jev_dec_w_need(items[i], "probability", err);
            if (!p) {
                jev_buf_free(&kbuf);
                jev_strvec_free(&seen);
                jev_json_free(out);
                return NULL;
            }
            jev_strvec_push_n(&seen, jev_buf_cstr(&kbuf), kbuf.len);
            jev_json_obj_push(out, jev_buf_cstr(&kbuf), kbuf.len, jev_json_clone(p));
        }
        jev_buf_free(&kbuf);
        jev_strvec_free(&seen);
        return out;
    }
    if (!jev_dec_w_object(value, NULL, NULL, err)) return NULL;
    return jev_json_clone(value);
}

static bool probabilities_push(jev_json_t *target, const jev_json_t *value,
                               const jev_json_member_t *expected, size_t expected_len,
                               jev_str_t k, jev_str_t api, jev_err_t *err) {
    if (!value) return true;
    jev_json_t *p = distribution_object(value, k, api, err);
    if (!p) return false;
    size_t plen = 0u;
    if (!jev_dec_w_object(p, NULL, &plen, err)) {
        jev_json_free(p);
        return false;
    }
    if (plen != expected_len) {
        jev_json_free(p);
        jev_err_set(err, 22, "probability key count mismatch");
        return false;
    }
    jev_decimal_t sum = {0};
    if (!jev_dec_w_probability_sum(expected, expected_len, p, &sum, err)) {
        jev_json_free(p);
        return false;
    }
    bool tol = jev_dec_w_within_tolerance(&sum);
    jev_decimal_free(&sum);
    if (!tol) {
        jev_json_free(p);
        jev_err_set(err, 22, "probability mass outside tolerance");
        return false;
    }
    jev_json_t *ord = NULL;
    bool ok = jev_dec_w_ordered(expected, expected_len, p, &ord, err);
    jev_json_free(p);
    if (!ok) return false;
    jev_json_obj_push_c(target, "probabilities", ord);
    return true;
}

static jev_json_t *box_edges(const jev_json_t *value, jev_err_t *err) {
    static const char *const allowed[] = { "top", "bottom", "left", "right" };
    const jev_json_member_t *fields = NULL;
    size_t flen = 0u;
    if (!jev_dec_w_object(value, &fields, &flen, err)) return NULL;
    if (!jev_dec_w_only(fields, flen, allowed, 4u)) {
        jev_err_set(err, 22, "unknown box edge");
        return NULL;
    }
    const jev_json_t *top = jev_dec_w_need(value, "top", err);
    const jev_json_t *bottom = top ? jev_dec_w_need(value, "bottom", err) : NULL;
    const jev_json_t *left = bottom ? jev_dec_w_need(value, "left", err) : NULL;
    const jev_json_t *right = left ? jev_dec_w_need(value, "right", err) : NULL;
    if (!right) return NULL;

    jev_decimal_t t = {0}, b = {0}, l = {0}, r = {0};
    bool ok = jev_dec_w_probability(top, &t, err) &&
              jev_dec_w_probability(bottom, &b, err) &&
              jev_dec_w_probability(left, &l, err) &&
              jev_dec_w_probability(right, &r, err);
    if (!ok) {
        jev_decimal_free(&t);
        jev_decimal_free(&b);
        jev_decimal_free(&l);
        jev_decimal_free(&r);
        return NULL;
    }
    bool inv = jev_dec_w_decimal_le(&b, &t) || jev_dec_w_decimal_le(&r, &l);
    jev_decimal_free(&t);
    jev_decimal_free(&b);
    jev_decimal_free(&l);
    jev_decimal_free(&r);
    if (inv) {
        jev_err_set(err, 22, "empty or inverted box");
        return NULL;
    }
    jev_json_t *obj = jev_json_obj();
    jev_json_obj_push_c(obj, "top", jev_json_clone(top));
    jev_json_obj_push_c(obj, "bottom", jev_json_clone(bottom));
    jev_json_obj_push_c(obj, "left", jev_json_clone(left));
    jev_json_obj_push_c(obj, "right", jev_json_clone(right));
    return obj;
}

static jev_json_t *normalize_answer(const jev_json_t *q, const jev_json_t *a,
                                    jev_str_t api, jev_err_t *err) {
    if (!jev_dec_w_object(a, NULL, NULL, err)) return NULL;
    const jev_json_t *av = jev_dec_w_need(a, "type", err);
    jev_str_t actual;
    if (!av || !jev_dec_w_string(av, &actual, err)) return NULL;
    if (jev_str_eq_c(actual, "refusal")) {
        return jev_json_clone(a);
    }
    const jev_json_t *qv = jev_dec_w_need(q, "type", err);
    jev_str_t qtype;
    if (!qv || !jev_dec_w_string(qv, &qtype, err)) return NULL;
    jev_str_t k = jev_dec_wire_kind(qtype);
    if (!jev_str_eq(k, jev_dec_wire_kind(actual))) {
        jev_err_set(err, 22, "answer type mismatch");
        return NULL;
    }
    if (jev_str_eq_c(k, "boolean")) {
        const jev_json_t *p = jev_str_eq_c(actual, "noul")
                                  ? jev_dec_w_need(a, "noul", err)
                                  : jev_dec_w_need(a, "probability", err);
        if (!p) return NULL;
        jev_decimal_t d = {0};
        if (!jev_dec_w_probability(p, &d, err)) return NULL;
        jev_decimal_free(&d);
        jev_json_t *m = jev_json_obj();
        jev_json_obj_push_c(m, "type", jev_json_str_c("boolean"));
        jev_json_obj_push_c(m, "probability", jev_json_clone(p));
        if (!confidence_push(m, jev_json_field(a, "confidence"), err)) {
            jev_json_free(m);
            return NULL;
        }
        return m;
    }
    if (jev_str_eq_c(k, "choice")) {
        const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
        const jev_json_member_t *expected = NULL;
        size_t elen = 0u;
        if (!cv || !jev_dec_w_object(cv, &expected, &elen, err)) return NULL;
        const jev_json_t *selected = jev_dec_w_need(a, "choice", err);
        jev_str_t sel_s;
        if (!selected || !jev_dec_w_string(selected, &sel_s, err)) return NULL;
        if (!jev_dec_w_named_n(expected, elen, sel_s.ptr, sel_s.len)) {
            jev_err_set(err, 22, "unknown selected choice");
            return NULL;
        }
        jev_json_t *m = jev_json_obj();
        jev_json_obj_push_c(m, "type", jev_json_str_c("choice"));
        jev_json_obj_push_c(m, "choice", jev_json_clone(selected));
        if (!confidence_push(m, jev_json_field(a, "confidence"), err) ||
            !probabilities_push(m, jev_json_field(a, "probabilities"), expected, elen,
                                jev_str_c("choice"), api, err)) {
            jev_json_free(m);
            return NULL;
        }
        return m;
    }
    if (jev_str_eq_c(k, "score")) {
        const jev_json_t *cv = jev_dec_w_need(q, "criteria", err);
        jev_json_t *const *levels = NULL;
        size_t llen = 0u;
        if (!cv || !jev_dec_w_array(cv, &levels, &llen, err)) return NULL;
        jev_json_t *expected_obj = jev_dec_w_indexed(levels, llen);
        const jev_json_t *score = jev_dec_w_need(a, "score", err);
        if (!score) {
            jev_json_free(expected_obj);
            return NULL;
        }
        jev_decimal_t d = {0};
        uint64_t max_score = llen > 0u ? (uint64_t)(llen - 1u) : UINT64_C(0);
        if (!jev_dec_w_decimal(score, max_score, &d, err)) {
            jev_json_free(expected_obj);
            return NULL;
        }
        jev_decimal_free(&d);

        jev_json_t *m = jev_json_obj();
        jev_json_obj_push_c(m, "type", jev_json_str_c("score"));
        jev_json_obj_push_c(m, "score", jev_json_clone(score));
        jev_json_obj_push_c(m, "legend", jev_json_clone(expected_obj));
        if (!confidence_push(m, jev_json_field(a, "confidence"), err) ||
            !probabilities_push(m, jev_json_field(a, "probabilities"),
                                expected_obj->u.obj.fields, expected_obj->u.obj.len,
                                jev_str_c("score"), api, err)) {
            jev_json_free(expected_obj);
            jev_json_free(m);
            return NULL;
        }
        jev_json_free(expected_obj);
        return m;
    }
    if (jev_str_eq_c(k, "box")) {
        const jev_json_t *bv = jev_dec_w_need(a, "box", err);
        if (!bv) return NULL;
        jev_json_t *edges = box_edges(bv, err);
        if (!edges) return NULL;
        jev_json_t *m = jev_json_obj();
        jev_json_obj_push_c(m, "type", jev_json_str_c("box"));
        jev_json_obj_push_c(m, "box", edges);
        const jev_json_t *c = jev_json_field(a, "confidence");
        if (c && c->kind != JEV_JSON_NULL) {
            if (!confidence_push(m, c, err)) {
                jev_json_free(m);
                return NULL;
            }
        }
        return m;
    }
    jev_err_set(err, 22, "unknown answer type");
    return NULL;
}

static bool gemini_feedback_refusal(const jev_json_t *value, const jev_json_member_t *qs,
                                    size_t qlen, jev_json_t **out_opt, jev_err_t *err) {
    *out_opt = NULL;
    const jev_json_t *fb = jev_json_field(value, "prompt_feedback");
    if (!fb || fb->kind == JEV_JSON_NULL) return true;
    if (!jev_dec_w_object(fb, NULL, NULL, err)) return false;
    const jev_json_t *reason = jev_json_field(fb, "block_reason");
    if (!reason || reason->kind == JEV_JSON_NULL) return true;
    jev_str_t rs;
    if (!jev_dec_w_string(reason, &rs, err)) return false;
    if (rs.len == 0u) {
        jev_err_set(err, 22, "empty Gemini block reason");
        return false;
    }
    bool has_msg = false;
    jev_str_t msg = jev_str_make("", 0u);
    const jev_json_t *mv = jev_json_field(fb, "block_reason_message");
    if (mv && mv->kind != JEV_JSON_NULL) {
        if (!jev_dec_w_string(mv, &msg, err)) return false;
        has_msg = true;
    }
    const jev_json_t *actual = jev_json_field(value, "answers");
    if (actual) {
        size_t alen = 0u;
        if (!jev_dec_w_object(actual, NULL, &alen, err)) return false;
        if (alen > 0u) {
            jev_err_set(err, 22, "ambiguous global refusal");
            return false;
        }
    }
    jev_json_t *entries = jev_json_obj();
    for (size_t i = 0u; i < qlen; i++) {
        jev_json_t *r = jev_json_obj();
        jev_json_obj_push_c(r, "type", jev_json_str_c("refusal"));
        jev_json_obj_push_c(r, "reason", jev_json_clone(reason));
        if (has_msg) {
            jev_json_obj_push_c(r, "message", jev_json_str(msg.ptr, msg.len));
        }
        jev_json_obj_push(entries, qs[i].key, qs[i].key_len, r);
    }
    *out_opt = entries;
    return true;
}

const char *jev_dec_wire_provenance(jev_str_t api) {
    if (jev_str_eq_c(api, "anthropic") || jev_str_eq_c(api, "google")) {
        return "generated";
    }
    return "native";
}

bool jev_dec_wire_reply(const char *text, size_t len, const jev_json_t *req,
                        jev_str_t provider, jev_str_t api, jev_str_t model,
                        jev_json_t **out, jev_err_t *err) {
    if (!check_request(req, err)) return false;
    if (!jev_dec_wire_identifier(provider.ptr, provider.len, 128u)) {
        jev_err_set(err, 22, "invalid resolved provider");
        return false;
    }
    jev_json_t *raw = NULL;
    if (!jev_codec_read_with_limit(text, len, JEV_DEC_WIRE_BYTES_MAX, &raw, err)) return false;

    jev_json_t *value = unwrap_reply(raw, api, err);
    if (!value) {
        jev_json_free(raw);
        return false;
    }
    jev_json_t *usage = response_usage(value, api, err);
    if (!usage) {
        jev_json_free(value);
        jev_json_free(raw);
        return false;
    }
    jev_json_t *returned_model = NULL;
    const jev_json_t *vm = jev_json_field(value, "model");
    if (!vm) {
        returned_model = jev_json_str(model.ptr, model.len);
        if (!jev_dec_wire_optional_model(returned_model, err)) {
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            return false;
        }
    } else {
        if (!jev_dec_wire_optional_model(vm, err)) {
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            return false;
        }
        returned_model = jev_json_clone(vm);
    }

    const jev_json_t *qval = jev_dec_w_need(req, "questions", err);
    const jev_json_member_t *qfields = NULL;
    size_t qlen = 0u;
    if (!qval || !jev_dec_w_object(qval, &qfields, &qlen, err)) {
        jev_json_free(returned_model);
        jev_json_free(usage);
        jev_json_free(value);
        jev_json_free(raw);
        return false;
    }

    jev_json_t *actual = NULL;
    if (jev_str_eq_c(api, "gemini-decisions")) {
        if (!gemini_feedback_refusal(value, qfields, qlen, &actual, err)) {
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            return false;
        }
        if (!actual) {
            const jev_json_t *ans = jev_dec_w_need(value, "answers", err);
            actual = ans ? response_answers(ans, api, err) : NULL;
        }
    } else if (jev_json_field(value, "refusal") != NULL) {
        const jev_json_t *refusal = jev_json_field(value, "refusal");
        if (!jev_str_eq_c(api, "anthropic") && !jev_str_eq_c(api, "google")) {
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            jev_err_set(err, 22, "unexpected global refusal");
            return false;
        }
        jev_str_t rs;
        if (!jev_dec_w_string(refusal, &rs, err)) {
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            return false;
        }
        const jev_json_t *raw_ans = jev_dec_w_need(value, "answers", err);
        size_t ralen = 0u;
        if (!raw_ans || !jev_dec_w_object(raw_ans, NULL, &ralen, err)) {
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            return false;
        }
        if (ralen > 0u) {
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(value);
            jev_json_free(raw);
            jev_err_set(err, 22, "ambiguous global refusal");
            return false;
        }
        actual = jev_json_obj();
        for (size_t i = 0u; i < qlen; i++) {
            jev_json_t *r = jev_json_obj();
            jev_json_obj_push_c(r, "type", jev_json_str_c("refusal"));
            jev_json_obj_push_c(r, "reason", jev_json_clone(refusal));
            jev_json_obj_push(actual, qfields[i].key, qfields[i].key_len, r);
        }
    } else {
        const jev_json_t *ans = jev_dec_w_need(value, "answers", err);
        actual = ans ? response_answers(ans, api, err) : NULL;
    }

    jev_json_free(value);
    if (!actual) {
        jev_json_free(returned_model);
        jev_json_free(usage);
        jev_json_free(raw);
        return false;
    }

    size_t alen = 0u;
    if (!jev_dec_w_object(actual, NULL, &alen, err)) {
        jev_json_free(actual);
        jev_json_free(returned_model);
        jev_json_free(usage);
        jev_json_free(raw);
        return false;
    }
    if (qlen != alen) {
        jev_json_free(actual);
        jev_json_free(returned_model);
        jev_json_free(usage);
        jev_json_free(raw);
        jev_err_set(err, 22, "answer key count mismatch");
        return false;
    }

    jev_json_t *safe = jev_json_obj();
    for (size_t i = 0u; i < qlen; i++) {
        const jev_json_t *a = jev_dec_w_need_n(actual, qfields[i].key, qfields[i].key_len, err);
        jev_json_t *na = a ? normalize_answer(qfields[i].val, a, api, err) : NULL;
        if (!na) {
            jev_json_free(safe);
            jev_json_free(actual);
            jev_json_free(returned_model);
            jev_json_free(usage);
            jev_json_free(raw);
            return false;
        }
        jev_json_obj_push(safe, qfields[i].key, qfields[i].key_len, na);
    }
    jev_json_free(actual);

    jev_json_t *prov = jev_json_obj();
    jev_json_obj_push_c(prov, "kind", jev_json_str_c(jev_dec_wire_provenance(api)));

    jev_json_t *result = jev_json_obj();
    jev_json_obj_push_c(result, "provider", jev_json_str(provider.ptr, provider.len));
    jev_json_obj_push_c(result, "api", jev_json_str(api.ptr, api.len));
    jev_json_obj_push_c(result, "model", returned_model);
    jev_json_obj_push_c(result, "answers", safe);
    jev_json_obj_push_c(result, "usage", usage);
    jev_json_obj_push_c(result, "provenance", prov);
    jev_json_obj_push_c(result, "raw", raw);
    jev_json_obj_push_c(result, "rawJson", jev_json_str(text, len));

    jev_buf_t check_buf;
    jev_buf_init(&check_buf);
    bool ok = jev_codec_encode_with_limit(result, JEV_DEC_WIRE_BYTES_MAX, &check_buf, err);
    jev_buf_free(&check_buf);
    if (!ok) {
        jev_json_free(result);
        return false;
    }
    *out = result;
    return true;
}
