/* The installed CLI describes the arguments it consumes. A caller chooses
 * data operands, never an executable, a path, a connection or command text. */
#include "api_internal.h"

static const char *string_at(const lp_json *j, uint32_t node) {
    size_t n = 0;
    const char *s = lp_json_string(j, node, &n);
    return s && strlen(s) == n ? s : NULL;
}

static bool enabled(const lp_json *catalog, uint32_t operation) {
    static const char *const readers[] = {
        "held", "text", "firmware", "pull", "hop", "translate", "degrees",
        "fills", "status", "pgn", "sources", "bench"
    };
    const char *name = lp_json_get_str(catalog, operation, "name", NULL);
    uint32_t effects = lp_json_get(catalog, operation, "effects");
    if (!name || lp_json_kind(catalog, effects) != LP_JSON_ARRAY) return false;
    for (uint32_t i = 0; i < lp_json_count(catalog, effects); ++i) {
        const char *effect = string_at(catalog, lp_json_item(catalog, effects, i));
        if (!effect || (strcmp(effect, "reads_database") && strcmp(effect, "reads_files"))) return false;
    }
    for (size_t i = 0; i < sizeof readers / sizeof *readers; ++i)
        if (!strcmp(name, readers[i])) return true;
    return false;
}

static lp_json *describe(int c, char **raw) {
    char *av[] = {(char *)ENGINE, "describe", NULL};
    int code = -1;
    lp_json *j = NULL;
    if (os_run_captured(av, 0, (size_t)1 << 22, raw, &code) && !code && *raw)
        j = lp_json_parse(*raw, strlen(*raw));
    if (j && lp_json_kind(j, lp_json_get(j, 0, "operations")) == LP_JSON_ARRAY) return j;
    if (j) lp_json_free(j);
    free(*raw);
    api_reply_error(c, 503, "Engine operation catalog unavailable", NULL);
    return NULL;
}

void on_describe(int c, const char *body) {
    (void)body;
    char *raw = NULL;
    lp_json *catalog = describe(c, &raw);
    if (!catalog) return;
    uint32_t ops = lp_json_get(catalog, 0, "operations");
    lp_buf out = {0};
    lp_buf_cstr(&out, "{\"operations\":[");
    for (uint32_t i = 0; i < lp_json_count(catalog, ops); ++i) {
        uint32_t op = lp_json_item(catalog, ops, i);
        size_t n = 0;
        const char *text = lp_json_text(catalog, op, &n);
        if (lp_json_kind(catalog, op) != LP_JSON_OBJECT || n < 2) {
            api_reply_error(c, 503, "invalid Engine operation", NULL);
            lp_buf_free(&out);
            goto done;
        }
        lp_buf_fmt(&out, "%s{\"callable\":%s,", i ? "," : "", enabled(catalog, op) ? "true" : "false");
        lp_buf_put(&out, text + 1, n - 1);
    }
    lp_buf_cstr(&out, "]}");
    api_reply_buf(c, 200, &out);
done:
    lp_json_free(catalog);
    free(raw);
}

static char *as_argument(const lp_json *req, uint32_t node, const char *type) {
    if (!strcmp(type, "text")) {
        const char *value = string_at(req, node);
        return api_plain_arg(value) ? strdup(value) : NULL;
    }
    int64_t integer;
    double number;
    if ((!strcmp(type, "integer") && lp_json_integer(req, node, &integer)) ||
        (!strcmp(type, "number") && lp_json_number(req, node, &number) && isfinite(number))) {
        size_t n = 0;
        const char *value = lp_json_text(req, node, &n);
        char *copy = malloc(n + 1);
        if (copy) { memcpy(copy, value, n); copy[n] = 0; }
        return copy;
    }
    return NULL;
}

static bool bind_read(int c, const lp_json *catalog, uint32_t op, const lp_json *req) {
    uint32_t params = lp_json_get(catalog, op, "parameters");
    uint32_t options = lp_json_get(req, 0, "options"), operands = lp_json_get(req, 0, "operands");
    if ((options != LP_JSON_NONE && lp_json_kind(req, options) != LP_JSON_OBJECT) ||
        (operands != LP_JSON_NONE && lp_json_kind(req, operands) != LP_JSON_ARRAY)) return false;
    uint32_t n = lp_json_count(req, operands), used = 0, minimum = 0, maximum = 0;
    bool repeated = false, ok = false;
    char **av = calloc(3u + 2u * lp_json_count(req, options) + n, sizeof *av);
    if (!av) return false;
    av[0] = (char *)ENGINE;
    av[1] = (char *)lp_json_get_str(catalog, op, "name", NULL);
    size_t argc = 2;
    for (uint32_t i = 0; i < lp_json_count(catalog, params); ++i) {
        uint32_t p = lp_json_item(catalog, params, i);
        const char *name = lp_json_get_str(catalog, p, "name", NULL);
        const char *flag = lp_json_get_str(catalog, p, "flag", NULL);
        const char *type = lp_json_get_str(catalog, p, "type", NULL);
        if (!name || !type) goto done;
        if (!flag) {
            if (strcmp(type, "text")) goto done;
            minimum += lp_json_get_flag(catalog, p, "required", false);
            maximum++;
            repeated |= lp_json_get_flag(catalog, p, "many", false);
            continue;
        }
        uint32_t node = lp_json_get(req, options, name);
        if (node == LP_JSON_NONE) {
            if (lp_json_get_flag(catalog, p, "required", false)) goto done;
            continue;
        }
        if (++used > lp_json_count(req, options)) goto done;
        if (!strcmp(type, "flag")) {
            bool set;
            if (!lp_json_bool(req, node, &set)) goto done;
            if (!set) continue;
        }
        if (!(av[argc++] = strdup(flag))) goto done;
        if (strcmp(type, "flag") && !(av[argc++] = as_argument(req, node, type))) goto done;
    }
    if (used != lp_json_count(req, options) || n < minimum || (!repeated && n > maximum)) goto done;
    for (uint32_t i = 0; i < n; ++i)
        if (!(av[argc++] = as_argument(req, lp_json_item(req, operands, i), "text"))) goto done;
    api_on_engine(c, av);
    ok = true;
done:
    for (size_t i = 2; i < argc; ++i) free(av[i]);
    free(av);
    return ok;
}

void on_engine(int c, const char *body) {
    lp_json *req = lp_json_parse(body, strlen(body));
    const char *name = req ? string_at(req, lp_json_get(req, 0, "operation")) : NULL;
    for (uint32_t i = 0; name && i < lp_json_count(req, 0); ++i) {
        const char *key = lp_json_key(req, 0, i);
        if ((strcmp(key, "operation") && strcmp(key, "options") && strcmp(key, "operands") && strcmp(key, "op")) ||
            lp_json_get(req, 0, key) != lp_json_item(req, 0, i)) name = NULL;
    }
    bool handled = false;
    if (name) {
        char *raw = NULL;
        lp_json *catalog = describe(c, &raw);
        if (!catalog) { lp_json_free(req); return; }
        uint32_t ops = lp_json_get(catalog, 0, "operations");
        for (uint32_t i = 0; i < lp_json_count(catalog, ops); ++i) {
            uint32_t op = lp_json_item(catalog, ops, i);
            if (enabled(catalog, op) && !strcmp(name, lp_json_get_str(catalog, op, "name", NULL))) {
                handled = bind_read(c, catalog, op, req);
                break;
            }
        }
        lp_json_free(catalog);
        free(raw);
    }
    if (req) lp_json_free(req);
    if (!handled) api_reply_error(c, 400, "unavailable Engine operation or invalid arguments", NULL);
}
