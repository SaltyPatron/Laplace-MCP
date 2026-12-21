#include "api_internal.h"

void on_ingest(int c, const char *body) {
    char path[4096];
    if (!api_jstr(body, "path", path, sizeof path) || !(path[0] == '/' || (isalpha((unsigned char)path[0]) && path[1] == ':'))) {
        api_http(c, 400, "{\"error\":\"path\"}");
        return;
    }
    if (!os_exists(path)) {
        api_http(c, 400, "{\"error\":\"path not found\"}");
        return;
    }
    char *av[] = { (char *)ENGINE, "ingest", path, NULL };
    char *log = NULL;
    int code = 127;
    if (!os_run_captured(av, 0, LP_CAPTURE_ALL, &log, &code)) {
        api_http(c, 500, "{\"error\":\"engine\"}");
        return;
    }
    lp_buf out = { 0 };
    lp_buf_fmt(&out, "{\"exit\":%d,\"engine\":\"laplace ingest\",\"log\":", code);
    lp_json_str(&out, log ? log : "", strlen(log ? log : ""));
    lp_buf_byte(&out, '}');
    free(log);
    api_reply_buf(c, code == 0 ? 200 : 500, &out);
}

int api_plain_arg(const char *s) {
    return s && s[0] && s[0] != '-' && strlen(s) < 4096;
}

void api_on_engine(int c, char **av) {
    char *log = NULL;
    int code = 127;
    if (!os_run_captured(av, 0, LP_CAPTURE_ALL, &log, &code)) {
        api_http(c, 500, "{\"error\":\"engine\"}");
        return;
    }
    lp_buf out = { 0 };
    lp_buf_fmt(&out, "{\"exit\":%d,\"log\":", code);
    lp_json_str(&out, log ? log : "", strlen(log ? log : ""));
    lp_buf_byte(&out, '}');
    free(log);
    api_reply_buf(c, code == 0 ? 200 : 500, &out);
}

void on_hop(int c, const char *body) {
    char text[8192];
    if (!api_jstr(body, "input", text, sizeof text) || !api_plain_arg(text)) {
        api_http(c, 400, "{\"error\":\"input\"}");
        return;
    }
    char *av[] = { (char *)ENGINE, "hop", text, NULL };
    api_on_engine(c, av);
}

void on_text(int c, const char *body) {
    char text[8192];
    if (!api_jstr(body, "input", text, sizeof text) || !api_plain_arg(text)) {
        api_http(c, 400, "{\"error\":\"input\"}");
        return;
    }
    char *av[] = { (char *)ENGINE, "text", text, NULL };
    api_on_engine(c, av);
}

void on_translate(int c, const char *body) {
    char word[512], from[32], to[32];
    if (!api_jstr(body, "input", word, sizeof word) || !api_jstr(body, "from", from, sizeof from) ||
        !api_jstr(body, "to", to, sizeof to) || !api_plain_arg(word) || !api_plain_arg(from) || !api_plain_arg(to)) {
        api_http(c, 400, "{\"error\":\"input, from, to\"}");
        return;
    }
    char *av[] = { (char *)ENGINE, "translate", "--", word, from, to, NULL };
    api_on_engine(c, av);
}

void on_pull(int c, const char *body) {
    char text[8192];
    if (!api_jstr(body, "input", text, sizeof text) || !api_plain_arg(text)) {
        api_http(c, 400, "{\"error\":\"input\"}");
        return;
    }
    char *av[] = { (char *)ENGINE, "pull", "--", text, NULL };
    api_on_engine(c, av);
}

/* History recovery and execution of the internal firmware precede resolve.
 * Preserve those events without letting a partial stream count as a turn. */
static int turn_events(lp_buf *out, const char *stream, bool read_only) {
    size_t left = strlen(stream);
    bool history = false, internal = false, resolved = false, realized = false, witnessed = false, finished = false;
    bool first = true;
    while (left) {
        size_t used = 0, n = 0;
        lp_json *doc = lp_json_parse_prefix(stream, left, &used);
        if (!doc) return 0;
        const char *event = api_input_field(doc, "event");
        const char *raw = lp_json_text(doc, LP_JSON_ROOT, &n);
        bool ok = event && used && !finished;
        if (ok && !resolved) {
            if (!strcmp(event, "resolve")) resolved = true;
            else if (!strcmp(event, "history") && !history && !internal) history = true;
            else if (!strcmp(event, "internal") && !internal) internal = true;
            else ok = internal && (!strcmp(event, "instruction") || !strcmp(event, "packed_spans") ||
                !strcmp(event, "binding") || !strcmp(event, "reply") || !strcmp(event, "operation") ||
                !strcmp(event, "operation_error") || !strcmp(event, "watch"));
        }
        else if (ok && witnessed) ok = finished = !strcmp(event, "work");
        else if (ok && realized) {
            bool wrote;
            ok = witnessed = !strcmp(event, "witness") &&
                lp_json_get_bool(doc, LP_JSON_ROOT, "witnessed", &wrote) && (!read_only || !wrote);
        } else if (ok && !strcmp(event, "realize")) realized = true;
        else if (ok && (!strcmp(event, "resolve") || !strcmp(event, "witness") || !strcmp(event, "work") ||
                        !strcmp(event, "internal") || !strcmp(event, "history"))) ok = false;
        if (ok) {
            if (!first) lp_buf_byte(out, ',');
            first = false;
            lp_buf_put(out, raw, n);
        }
        lp_json_free(doc);
        if (!ok) return 0;
        stream += used;
        left -= used;
    }
    return finished;
}

static void turn_receipt(int c, char **av, bool read_only) {
    lp_buf out = {0};
    lp_buf_fmt(&out, "{\"exit\":0,\"events\":[");
    char *stream = NULL;
    int code = 127;
    bool ok = os_run_captured(av, 0, LP_CAPTURE_ALL, &stream, &code) &&
              !code && stream && turn_events(&out, stream, read_only);
    free(stream);
    if (!ok) {
        lp_buf_free(&out);
        api_http(c, 502, "{\"error\":\"missing or incomplete engine turn receipt\"}");
        return;
    }
    lp_buf_fmt(&out, "]}");
    api_reply_buf(c, 200, &out);
}

void on_turn(int c, const char *body) {
    char seed_text[32];
    lp_json *args = lp_json_parse(body, strlen(body));
    if (!args) { api_http(c, 400, "{\"error\":\"turn arguments\"}"); return; }
    bool has_session = lp_json_get(args, 0, "session") != LP_JSON_NONE;
    bool has_user = lp_json_get(args, 0, "user") != LP_JSON_NONE;
    bool has_seed = lp_json_get(args, 0, "seed") != LP_JSON_NONE;
    bool read_only = !has_session, receipt = false;
    int64_t seed = 0;
    const char *text = api_input_field(args, "input");
    const char *session = api_input_field(args, "session");
    const char *user = api_input_field(args, "user");
    bool valid = text && (!has_session || (session && session[0] != '-')) &&
        (!has_user || (user && user[0] != '-')) &&
        (!has_seed || (lp_json_get_i64(args, 0, "seed", &seed) && seed >= 0)) &&
        (lp_json_get(args, 0, "read") == LP_JSON_NONE || lp_json_get_bool(args, 0, "read", &read_only)) &&
        (lp_json_get(args, 0, "receipt") == LP_JSON_NONE || lp_json_get_bool(args, 0, "receipt", &receipt));
    if (!valid) { lp_json_free(args); api_http(c, 400, "{\"error\":\"invalid turn arguments\"}"); return; }
    char *av[14];
    int k = 0;
    av[k++] = (char *)ENGINE;
    av[k++] = "turn";
    if (read_only) av[k++] = "--read";
    if (has_session) { av[k++] = "--session"; av[k++] = (char *)session; }
    if (has_user) { av[k++] = "--as"; av[k++] = (char *)user; }
    if (has_seed) {
        snprintf(seed_text, sizeof seed_text, "%" PRId64, seed);
        av[k++] = "--seed"; av[k++] = seed_text;
    }
    if (receipt) av[k++] = "--receipt-stdout";
    av[k++] = "--";
    av[k++] = (char *)text;
    av[k] = NULL;
    if (receipt) turn_receipt(c, av, read_only);
    else api_on_engine(c, av);
    lp_json_free(args);
}

void on_degrees(int c, const char *body) {
    char a[8192], b[8192];
    if (!api_jstr(body, "input", a, sizeof a) || !api_jstr(body, "other", b, sizeof b) || !api_plain_arg(a) || !api_plain_arg(b)) {
        api_http(c, 400, "{\"error\":\"input and other\"}");
        return;
    }
    char *av[] = { (char *)ENGINE, "degrees", a, b, NULL };
    api_on_engine(c, av);
}

int api_serve_with_token(const char *host, int port, const char *token_file) {
    lp_http_shell shell = *api_lpm_shell();
    if (token_file && *token_file) shell.token_file = token_file;
    return lp_http_serve(host, port, &shell);
}

int api_serve(const char *host, int port) {
    return api_serve_with_token(host, port, NULL);
}
