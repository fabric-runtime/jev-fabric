#include "jev_jev_core.h"

#include <stdlib.h>
#include <string.h>

const jev_route_t JEV_ROUTE_TYPESAFE = {
    .endpoint = "https://api.typesafe.ai/v1/systemone",
    .key_env  = "TYPESAFE_API_KEY",
    .model    = "jev-latest",
};

const jev_route_t JEV_ROUTE_OPENROUTER = {
    .endpoint = "https://openrouter.ai/api/alpha/decisions",
    .key_env  = "OPENROUTER_API_KEY",
    .model    = "~typesafe/jev-latest",
};

const jev_route_t JEV_ROUTE_VERCEL = {
    .endpoint = "https://ai-gateway.vercel.sh/typesafe/v1/systemone",
    .key_env  = "AI_GATEWAY_API_KEY",
    .model    = "typesafe-ai/jev",
};

const jev_route_t JEV_ROUTE_SUBQ = {
    .endpoint = "https://api.subq.ai/v1/systemone",
    .key_env  = "SUBQ_API_KEY",
    .model    = "subq-snap-preview",
};

bool jev_client_route(const char *provider, size_t len, jev_route_t *out, jev_err_t *err) {
    jev_str_t p = jev_str_make(provider, len);
    if (p.len == 0u || jev_str_eq_c(p, "typesafe")) {
        if (out) *out = JEV_ROUTE_TYPESAFE;
        return true;
    }
    if (jev_str_eq_c(p, "openrouter")) {
        if (out) *out = JEV_ROUTE_OPENROUTER;
        return true;
    }
    if (jev_str_eq_c(p, "vercel")) {
        if (out) *out = JEV_ROUTE_VERCEL;
        return true;
    }
    if (jev_str_eq_c(p, "subq")) {
        if (out) *out = JEV_ROUTE_SUBQ;
        return true;
    }
    jev_err_set(err, 1, "JEV_PROVIDER must be typesafe, openrouter, vercel, or subq");
    return false;
}

jev_str_t jev_client_pick_model(jev_str_t override_model, jev_str_t fallback) {
    return (override_model.len == 0u) ? fallback : override_model;
}

void jev_settings_init(jev_settings_t *s) {
    if (!s) return;
    s->endpoint = NULL;
    s->model = NULL;
    s->command = NULL;
    s->timeout = 0u;
}

void jev_settings_set(jev_settings_t *s, const char *endpoint, const char *model,
                      const char *command, uint64_t timeout) {
    if (!s) return;
    char *ep = jev_xstrdup(endpoint ? endpoint : "");
    char *md = jev_xstrdup(model ? model : "");
    char *cm = jev_xstrdup(command ? command : "");
    free(s->endpoint);
    free(s->model);
    free(s->command);
    s->endpoint = ep;
    s->model = md;
    s->command = cm;
    s->timeout = timeout;
}

void jev_settings_clone(const jev_settings_t *src, jev_settings_t *dst) {
    if (!dst) return;
    jev_settings_init(dst);
    if (!src) return;
    jev_settings_set(dst, src->endpoint, src->model, src->command, src->timeout);
}

void jev_settings_free(jev_settings_t *s) {
    if (!s) return;
    free(s->endpoint);
    free(s->model);
    free(s->command);
    s->endpoint = NULL;
    s->model = NULL;
    s->command = NULL;
    s->timeout = 0u;
}

void jev_client_init(jev_client_t *c) {
    if (!c) return;
    jev_settings_init(&c->settings);
    c->budget = jev_budget_make(0u, 0u);
    c->key = NULL;
}

void jev_client_clone(const jev_client_t *src, jev_client_t *dst) {
    if (!dst) return;
    jev_client_init(dst);
    if (!src) return;
    jev_settings_clone(&src->settings, &dst->settings);
    dst->budget = src->budget;
    dst->key = jev_xstrdup(src->key ? src->key : "");
}

void jev_client_free(jev_client_t *c) {
    if (!c) return;
    jev_settings_free(&c->settings);
    free(c->key);
    c->key = NULL;
    c->budget = jev_budget_make(0u, 0u);
}

bool jev_client_make(const jev_settings_t *settings, const char *key, size_t key_len,
                     uint64_t calls, uint64_t tokens, bool valid,
                     jev_client_t *out, jev_err_t *err) {
    if (!valid) {
        jev_err_set(err, 1, "Invalid Jev timeout or model");
        return false;
    }
    if (out) {
        jev_settings_clone(settings, &out->settings);
        out->budget = jev_budget_make(calls, tokens);
        out->key = jev_xstrndup(key ? key : "", key ? key_len : 0u);
    }
    return true;
}

static uint64_t sat_add_u64(uint64_t a, uint64_t b) {
    return (b > UINT64_MAX - a) ? UINT64_MAX : (a + b);
}

bool jev_client_account(jev_client_t *client, jev_json_t *response,
                        uint64_t input, uint64_t output,
                        jev_json_t **out_response, jev_err_t *err) {
    if (out_response) *out_response = NULL;
    jev_budget_t b = client->budget;
    if (input > b.limit || output > b.limit) {
        client->budget = jev_budget_overshot(b);
        jev_json_free(response);
        jev_err_set(err, 1, JEV_BUDGET_OVER_MSG);
        return false;
    }
    jev_budget_t next = jev_budget_account(b, sat_add_u64(input, output));
    client->budget = next;
    if (jev_budget_within(next)) {
        if (out_response) {
            *out_response = response;
        } else {
            jev_json_free(response);
        }
        return true;
    }
    jev_json_free(response);
    jev_err_set(err, 1, JEV_BUDGET_OVER_MSG);
    return false;
}

bool jev_client_response_ready(jev_client_t *client, bool reply_ok, jev_wire_reply_t *reply,
                               jev_json_t **out_response, jev_err_t *err) {
    if (out_response) *out_response = NULL;
    if (!reply_ok || !reply || !reply->value) {
        if (reply) jev_wire_reply_free(reply);
        jev_err_set(err, 1, "Invalid typed Jev response");
        return false;
    }
    jev_err_t tmp;
    jev_err_init(&tmp);
    bool valid_usage = jev_codec_validate(reply->value, &tmp);
    jev_err_free(&tmp);
    if (!valid_usage) {
        jev_wire_reply_free(reply);
        jev_err_set(err, 1, "Invalid Jev usage");
        return false;
    }
    jev_json_t *val = reply->value;
    uint64_t input = reply->input_tokens;
    uint64_t output = reply->output_tokens;
    reply->value = NULL;
    reply->input_tokens = 0u;
    reply->output_tokens = 0u;
    return jev_client_account(client, val, input, output, out_response, err);
}

bool jev_client_decoded(jev_client_t *client, const jev_json_t *request,
                        bool text_ok, const char *text, size_t text_len,
                        jev_json_t **out_response, jev_err_t *err) {
    if (out_response) *out_response = NULL;
    if (!text_ok) {
        jev_err_set(err, 1, "Invalid UTF-8 Jev response");
        return false;
    }
    jev_wire_reply_t reply = { .value = NULL, .input_tokens = 0u, .output_tokens = 0u };
    jev_err_t tmp;
    jev_err_init(&tmp);
    bool ok = jev_wire_reply(text ? text : "", text ? text_len : 0u, request, &reply, &tmp);
    jev_err_free(&tmp);
    return jev_client_response_ready(client, ok, &reply, out_response, err);
}

bool jev_client_received(jev_client_t *client, const jev_json_t *request,
                         bool raw_ok, const uint8_t *raw, size_t raw_len,
                         const jev_err_t *raw_err,
                         jev_json_t **out_response, jev_err_t *err) {
    if (out_response) *out_response = NULL;
    if (!raw_ok) {
        if (raw_err && raw_err->has_err) {
            jev_err_clone(err, raw_err);
        } else {
            jev_err_set(err, 1, "");
        }
        return false;
    }
    jev_buf_t decoded_buf;
    jev_buf_init(&decoded_buf);
    jev_err_t tmp;
    jev_err_init(&tmp);
    bool utf8_ok = jev_codec_decode_utf8(raw, raw_len, &decoded_buf, &tmp);
    jev_err_free(&tmp);
    bool res = jev_client_decoded(client, request, utf8_ok,
                                  jev_buf_cstr(&decoded_buf), decoded_buf.len,
                                  out_response, err);
    jev_buf_free(&decoded_buf);
    return res;
}

/* ---- Pure step-driven evaluation walk ----------------------------------- */

static void eval_zero(jev_eval_t *ev) {
    jev_client_init(&ev->client);
    ev->before = jev_budget_make(0u, 0u);
    ev->reservation = jev_budget_make(0u, 0u);
    ev->request = NULL;
    ev->result = NULL;
    ev->body = NULL;
    ev->body_len = 0u;
    ev->started = 0u;
    ev->post_timeout_ms = 0u;
    jev_err_init(&ev->err);
    ev->kind = JEV_EVAL_DONE;
    ev->ok = false;
    ev->_pad[0] = ev->_pad[1] = ev->_pad[2] = 0u;
}

void jev_eval_start(jev_eval_t *ev, jev_client_t *client,
                    const char *request_json, size_t request_len) {
    eval_zero(ev);
    if (client) {
        ev->client = *client;
        jev_client_init(client);
    }
    if (!ev->client.key) {
        ev->client.key = jev_xstrdup("");
    }
    jev_budget_t b = ev->client.budget;
    ev->before = b;

    jev_json_t *req = NULL;
    jev_err_t tmp;
    jev_err_init(&tmp);
    if (!jev_wire_request(request_json ? request_json : "",
                          request_json ? request_len : 0u,
                          &req, &tmp)) {
        jev_err_free(&tmp);
        jev_err_set(&ev->err, 1, "Invalid Jev request");
        ev->kind = JEV_EVAL_DONE;
        ev->ok = false;
        return;
    }

    jev_buf_t body_buf;
    jev_buf_init(&body_buf);
    const char *default_model = ev->client.settings.model ? ev->client.settings.model : "";
    if (!jev_wire_body(req, default_model, &body_buf, &tmp)) {
        jev_err_free(&tmp);
        jev_buf_free(&body_buf);
        jev_json_free(req);
        jev_err_set(&ev->err, 1, "Invalid Jev request model");
        ev->kind = JEV_EVAL_DONE;
        ev->ok = false;
        return;
    }
    jev_err_free(&tmp);

    jev_budget_t reservation;
    if (!jev_budget_reserve(b, &reservation)) {
        jev_buf_free(&body_buf);
        jev_json_free(req);
        jev_err_set(&ev->err, 1, "Jev budget exhausted");
        ev->kind = JEV_EVAL_DONE;
        ev->ok = false;
        return;
    }

    ev->before = b;
    ev->reservation = reservation;
    ev->request = req;
    ev->body = jev_buf_take(&body_buf, &ev->body_len);
    ev->kind = JEV_EVAL_NEED_START_NOW;
}

void jev_eval_resume_start_now(jev_eval_t *ev, uint64_t started) {
    if (!ev || ev->kind != JEV_EVAL_NEED_START_NOW) return;
    ev->started = started;
    ev->kind = JEV_EVAL_NEED_CREDENTIAL;
}

void jev_eval_resume_credential(jev_eval_t *ev, bool ok,
                                const char *resolved_key, size_t key_len,
                                const jev_err_t *cred_err) {
    if (!ev || ev->kind != JEV_EVAL_NEED_CREDENTIAL) return;
    if (!ok) {
        ev->client.budget = ev->before;
        free(ev->client.key);
        ev->client.key = jev_xstrdup("");
        if (cred_err && cred_err->has_err) {
            jev_err_clone(&ev->err, cred_err);
        } else {
            jev_err_set(&ev->err, 1, "");
        }
        ev->ok = false;
        ev->kind = JEV_EVAL_DONE;
        return;
    }
    char *next_key = jev_xstrndup(resolved_key ? resolved_key : "",
                                  resolved_key ? key_len : 0u);
    free(ev->client.key);
    ev->client.key = next_key;
    ev->kind = JEV_EVAL_NEED_POST_NOW;
}

void jev_eval_resume_post_now(jev_eval_t *ev, uint64_t now) {
    if (!ev || ev->kind != JEV_EVAL_NEED_POST_NOW) return;
    uint64_t elapsed = (now > ev->started) ? (now - ev->started) : 0u;
    if (elapsed >= ev->client.settings.timeout) {
        ev->client.budget = ev->before;
        jev_err_set(&ev->err, 1, "Jev request timed out before dispatch");
        ev->ok = false;
        ev->kind = JEV_EVAL_DONE;
        return;
    }
    ev->post_timeout_ms = ev->client.settings.timeout - elapsed;
    ev->kind = JEV_EVAL_NEED_POST;
}

void jev_eval_resume_post(jev_eval_t *ev, bool ok,
                          const uint8_t *raw, size_t raw_len,
                          const jev_err_t *post_err) {
    if (!ev || ev->kind != JEV_EVAL_NEED_POST) return;
    ev->client.budget = ev->reservation;
    ev->ok = jev_client_received(&ev->client, ev->request,
                                 ok, raw, raw_len, post_err,
                                 &ev->result, &ev->err);
    ev->kind = JEV_EVAL_DONE;
}

bool jev_eval_take_done(jev_eval_t *ev, jev_client_t *out_client,
                        jev_json_t **out_result, jev_err_t *out_err) {
    if (!ev || ev->kind != JEV_EVAL_DONE) return false;
    if (out_client) {
        *out_client = ev->client;
        jev_client_init(&ev->client);
    }
    if (out_result) {
        *out_result = ev->result;
        ev->result = NULL;
    }
    if (out_err) {
        jev_err_move(out_err, &ev->err);
    }
    return ev->ok;
}

void jev_eval_free(jev_eval_t *ev) {
    if (!ev) return;
    jev_client_free(&ev->client);
    jev_json_free(ev->request);
    ev->request = NULL;
    jev_json_free(ev->result);
    ev->result = NULL;
    free(ev->body);
    ev->body = NULL;
    ev->body_len = 0u;
    jev_err_free(&ev->err);
    ev->started = 0u;
    ev->post_timeout_ms = 0u;
    ev->ok = false;
    ev->kind = JEV_EVAL_DONE;
}
