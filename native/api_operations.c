/* Discovery and dispatch share this query, on the request's read-only snapshot.
 * Only the installed extension supplies identifiers. No client SQL, role,
 * connection string, type name, function name or search path enters a statement. */
#include "api_internal.h"

#define OP_CATALOG_CACHE_MAX 128

typedef struct {
    char *sig;
    PGresult *catalog;
} OpCatalogEntry;

static pthread_mutex_t op_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static OpCatalogEntry op_cache[OP_CATALOG_CACHE_MAX];
static int op_cache_n;

static const PGresult *op_cache_find(const char *sig) {
    const PGresult *hit = NULL;
    pthread_mutex_lock(&op_cache_mu);
    for (int i = 0; i < op_cache_n; i++) {
        if (strcmp(op_cache[i].sig, sig) == 0) {
            hit = op_cache[i].catalog;
            break;
        }
    }
    pthread_mutex_unlock(&op_cache_mu);
    return hit;
}

/* Stores a 1-row immutable PGresult for sig if room remains; returns 1 if
 * ownership of catalog transferred to the cache, 0 if caller must PQclear it. */
static int op_cache_put(const char *sig, PGresult *catalog) {
    int stored = 0;
    pthread_mutex_lock(&op_cache_mu);
    int exists = 0;
    for (int i = 0; i < op_cache_n; i++) {
        if (strcmp(op_cache[i].sig, sig) == 0) { exists = 1; break; }
    }
    if (!exists && op_cache_n < OP_CATALOG_CACHE_MAX) {
        char *copy = strdup(sig);
        if (copy) {
            op_cache[op_cache_n].sig = copy;
            op_cache[op_cache_n].catalog = catalog;
            op_cache_n++;
            stored = 1;
        }
    }
    pthread_mutex_unlock(&op_cache_mu);
    return stored;
}

static void db_failure(int c, PGresult *r) {
    const char *state = r ? PQresultErrorField(r, PG_DIAG_SQLSTATE) : NULL;
    /* Returning arbitrary PostgreSQL detail could echo private argument data. */
    api_reply_error(c, state && !strncmp(state, "22", 2) ? 400 : 500,
                    "installed operation failed", state);
}

/* Convert the positional JSON values in one typed record, so arrays and nulls
 * pass through PostgreSQL's type input functions. Never reparse SQL literals. */
static void invoke(int c, PGconn *pg, const PGresult *catalog, lp_json *doc, uint32_t args, int64_t max_rows) {
    int count = atoi(PQgetvalue(catalog, 0, 1));
    if ((int)lp_json_count(doc, args) != count) {
        api_reply_error(c, 400, "supply every input in signature order", PQgetvalue(catalog, 0, 0));
        return;
    }
    lp_buf input = {0}, out = {0};
    lp_buf_byte(&input, '{');
    for (int i = 0; i < count; ++i) {
        size_t n = 0;
        const char *raw = lp_json_text(doc, lp_json_item(doc, args, i), &n);
        lp_buf_fmt(&input, "%s\"a%d\":", i ? "," : "", i + 1);
        lp_buf_put(&input, raw, n);
    }
    lp_buf_byte(&input, '}');
    lp_buf_byte(&input, 0);
    PGresult *r = db_invoke_read_operation(pg, catalog, (char *)input.b, max_rows);
    lp_buf_free(&input);
    if (!r || PQresultStatus(r) != PGRES_TUPLES_OK) {
        db_failure(c, r);
    } else {
        int rows = PQntuples(r);
        bool truncated = max_rows && rows > max_rows;
        if (truncated) --rows;
        lp_buf_cstr(&out, "{\"signature\":");
        lp_json_cstr(&out, PQgetvalue(catalog, 0, 0));
        lp_buf_fmt(&out, ",\"row_count\":%d,\"truncated\":%s,\"rows\":[", rows, truncated ? "true" : "false");
        for (int i = 0; i < rows; ++i) {
            if (i) lp_buf_byte(&out, ',');
            lp_buf_cstr(&out, PQgetvalue(r, i, 0));
        }
        lp_buf_cstr(&out, "]}");
        api_reply_buf(c, 200, &out);
    }
    PQclear(r);
}

static void operations(int c, const char *body, bool call) {
    lp_json *doc = lp_json_parse(body, strlen(body));
    if (!doc || lp_json_kind(doc, 0) != LP_JSON_OBJECT) {
        api_reply_error(c, 400, "expected operation arguments", NULL);
        if (doc) lp_json_free(doc);
        return;
    }
    const char *key = call ? "signature" : "filter";
    uint32_t selector = lp_json_get(doc, 0, key);
    size_t len = 0;
    const char *name = lp_json_string(doc, selector, &len);
    uint32_t args = lp_json_get(doc, 0, "args");
    int64_t max_rows = 0;
    const char *op = lp_json_get_str(doc, 0, "op", NULL);
    bool ok = (selector == LP_JSON_NONE && !call) || (name && strlen(name) == len && (!call || len));
    for (uint32_t i = 0; ok && i < lp_json_count(doc, 0); ++i) {
        const char *field = lp_json_key(doc, 0, i);
        ok = lp_json_get(doc, 0, field) == lp_json_item(doc, 0, i) &&
            (!strcmp(field, key) || (call && (!strcmp(field, "args") || !strcmp(field, "max_rows"))) ||
             (!strcmp(field, "op") && op && !strcmp(call ? "op" : "api", op)));
    }
    if (call) ok = ok && lp_json_kind(doc, args) == LP_JSON_ARRAY &&
        (lp_json_get(doc, 0, "max_rows") == LP_JSON_NONE ||
         (lp_json_get_i64(doc, 0, "max_rows", &max_rows) && max_rows > 0 && max_rows < INT64_MAX));
    if (!ok) {
        api_reply_error(c, 400, "invalid or duplicate operation arguments", NULL);
        lp_json_free(doc);
        return;
    }
    PGconn *pg = api_cc_db(c);
    if (pg) {
        if (call) {
            const PGresult *cached = op_cache_find(name);
            if (cached) {
                invoke(c, pg, cached, doc, args, max_rows);
                lp_json_free(doc);
                return;
            }
        }
        Args params = {0};
        if (call) arg_text(&params, name); else arg_null(&params);
        if (!call && name) arg_text(&params, name); else arg_null(&params);
        PGresult *r = lpm_read_try(pg, LP_SQL_READ_OPERATIONS, &params, NULL, 0);
        args_free(&params);
        int keep_cached = 0;
        if (!r || PQresultStatus(r) != PGRES_TUPLES_OK) db_failure(c, r);
        else if (call) {
            if (PQntuples(r) == 1) {
                invoke(c, pg, r, doc, args, max_rows);
                keep_cached = op_cache_put(name, r);
            } else {
                api_reply_error(c, 400, "unknown or unavailable read signature", NULL);
            }
        } else {
            lp_buf out = {0};
            lp_buf_fmt(&out, "{\"read_only\":true,\"count\":%d,\"operations\":[", PQntuples(r));
            for (int i = 0; i < PQntuples(r); ++i) {
                if (i) lp_buf_byte(&out, ',');
                lp_buf_cstr(&out, PQgetvalue(r, i, 2));
            }
            lp_buf_cstr(&out, "]}");
            api_reply_buf(c, 200, &out);
        }
        if (!keep_cached) PQclear(r);
    }
    lp_json_free(doc);
}

void on_api(int c, const char *body) { operations(c, body, false); }
void on_op(int c, const char *body) { operations(c, body, true); }
