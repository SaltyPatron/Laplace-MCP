#include "api_internal.h"
#include <limits.h>
#include <omp.h>

const lp_tier0_record *T0;
lp_text *TX;
const char *ENGINE = LPM_ENGINE_DEFAULT;
static const lp_highway *VIEW_HIGHWAY;
const lp_highway *api_view_highway(void) { if (!VIEW_HIGHWAY) VIEW_HIGHWAY = lp_highway_map(NULL); return VIEW_HIGHWAY; }
static const lp_layout *VIEW_FLAGS;
const lp_layout *api_flags(void) { if (!VIEW_FLAGS) VIEW_FLAGS = lp_flags_map(NULL); return VIEW_FLAGS; }

typedef struct {
    PGconn *pg;
    char *conninfo;
    int in_use;
} DbPoolSlot;

static pthread_mutex_t db_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static DbPoolSlot *db_pool;
static int db_pool_count;
static _Thread_local int tl_pool_slot = -1;
static _Thread_local PGconn *tl_pool_pg = NULL;
static _Thread_local char tl_db_err[512];

static int db_pool_limit(void) {
    const os_config_t *c = os_config();
    if (c->db_pool_size) return c->db_pool_size;
    return c->threads > 0 ? c->threads : omp_get_max_threads();
}

const char *api_db_error(void) {
    return tl_db_err[0] ? tl_db_err : "database connection failed";
}

void api_db_release(void) {
    lpm_read_end();
    if (tl_pool_slot >= 0) {
        int slot = tl_pool_slot;
        tl_pool_slot = -1;
        tl_pool_pg = NULL;
        pthread_mutex_lock(&db_pool_mu);
        db_pool[slot].in_use = 0;
        pthread_mutex_unlock(&db_pool_mu);
    }
}

/* One Engine serves both transports. Start lazily so offline commands
 * remain usable and a failed database connection can be retried. */
static pthread_mutex_t engine_mu = PTHREAD_MUTEX_INITIALIZER;
static LpEngineHandle *process_engine;

static void close_engine(void) {
    lp_engine_free(process_engine);
    process_engine = NULL;
}

LpEngineHandle *api_engine(char *error, size_t capacity) {
    pthread_mutex_lock(&engine_mu);
    if (!process_engine) {
        const os_config_t *configuration = os_config();
        LpEngineConfig cfg = { .conninfo = laplace_db() };
        if (configuration->explicit_config) {
            cfg.config_path = configuration->config_path;
            cfg.profile = configuration->profile;
        }
        process_engine = lp_engine_init_config(&cfg, error, capacity);
        if (process_engine && atexit(close_engine)) {
            close_engine();
            snprintf(error, capacity, "Cannot register Engine shutdown");
        }
    }
    LpEngineHandle *h = process_engine;
    pthread_mutex_unlock(&engine_mu);
    return h;
}

void api_engine_resolve(void) {
    const os_config_t *c = os_config();
    if (c->engine[0]) ENGINE = c->engine;
}

void api_hex_id(const lp_id *id, char out[33]) {
    lp_id_hex(id, out);
}

int api_valid_id(const char *s) {
    lp_id tmp;
    return s && strlen(s) == 32 && lp_id_unhex(s, &tmp);
}

PGconn *api_db(void) {
    const char *ci = laplace_db();
    tl_db_err[0] = 0;
    if (tl_pool_pg) {
        if (PQstatus(tl_pool_pg) == CONNECTION_OK &&
            (db_read_snapshot(tl_pool_pg) || db_read_begin(tl_pool_pg, NULL))) {
            lpm_read_scope(tl_pool_pg, ci);
            return tl_pool_pg;
        }
        api_db_release();
    }

    int cap = db_pool_limit();
    int slot = -1;
    PGconn *pg = NULL;
    int need_connect = 0;

    pthread_mutex_lock(&db_pool_mu);
    for (int i = 0; i < db_pool_count && i < cap; i++) {
        if (!db_pool[i].in_use && db_pool[i].pg && db_pool[i].conninfo && !strcmp(db_pool[i].conninfo, ci)) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < db_pool_count && i < cap; i++) {
            if (!db_pool[i].in_use) {
                slot = i;
                break;
            }
        }
    }
    /* Keep indices stable while growing on demand under the same mutex
     * used by release. No slot pointer escapes this critical section. */
    if (slot < 0 && db_pool_count < cap) {
        DbPoolSlot *expanded = realloc(db_pool, ((size_t)db_pool_count + 1) * sizeof *expanded);
        if (!expanded) {
            pthread_mutex_unlock(&db_pool_mu);
            snprintf(tl_db_err, sizeof tl_db_err, "database pool allocation failed");
            return NULL;
        }
        db_pool = expanded;
        slot = db_pool_count++;
        db_pool[slot] = (DbPoolSlot){0};
    }
    if (slot >= 0) {
        db_pool[slot].in_use = 1;
        pg = db_pool[slot].pg;
        need_connect = !pg || PQstatus(pg) != CONNECTION_OK || !db_pool[slot].conninfo || strcmp(db_pool[slot].conninfo, ci) != 0;
        if (need_connect) {
            db_pool[slot].pg = NULL;
            free(db_pool[slot].conninfo);
            db_pool[slot].conninfo = NULL;
        }
    }
    pthread_mutex_unlock(&db_pool_mu);

    if (slot < 0) {
        snprintf(tl_db_err, sizeof tl_db_err, "database connection pool busy");
        return NULL;
    }

    if (need_connect) {
        if (pg) PQfinish(pg);
        pg = db_try_err(ci, tl_db_err, sizeof tl_db_err);
        if (!pg) {
            if (!tl_db_err[0]) snprintf(tl_db_err, sizeof tl_db_err, "database connection failed");
            pthread_mutex_lock(&db_pool_mu);
            db_pool[slot].in_use = 0;
            pthread_mutex_unlock(&db_pool_mu);
            return NULL;
        }
        char *ci_copy = strdup(ci);
        pthread_mutex_lock(&db_pool_mu);
        db_pool[slot].pg = pg;
        db_pool[slot].conninfo = ci_copy;
        pthread_mutex_unlock(&db_pool_mu);
    }

    if (!db_read_snapshot(pg) && !db_read_begin(pg, NULL)) {
        snprintf(tl_db_err, sizeof tl_db_err, "%s", PQerrorMessage(pg));
        PQfinish(pg);
        pthread_mutex_lock(&db_pool_mu);
        db_pool[slot].pg = NULL;
        free(db_pool[slot].conninfo);
        db_pool[slot].conninfo = NULL;
        db_pool[slot].in_use = 0;
        pthread_mutex_unlock(&db_pool_mu);
        return NULL;
    }

    tl_pool_slot = slot;
    tl_pool_pg = pg;
    lpm_read_scope(pg, ci);
    return pg;
}

/* Request-scoped single-parse JSON cache (laplace/json.h): avoids re-parsing the same
 * request body 65+ times across api_jstr / api_jint / api_jbool calls. */
static _Thread_local const char *tl_jbody_ptr;
static _Thread_local size_t      tl_jbody_len;
static _Thread_local uint64_t    tl_jbody_hash;
static _Thread_local lp_json    *tl_jdoc;

static void api_jcache_clear(void) {
    if (tl_jdoc) { lp_json_free(tl_jdoc); tl_jdoc = NULL; }
    tl_jbody_ptr = NULL;
    tl_jbody_len = 0;
    tl_jbody_hash = 0;
}

static const lp_json *api_jdoc(const char *body) {
    if (!body) return NULL;
    size_t len = strlen(body);
    uint64_t h = lp_hash_bytes(body, len);
    if (tl_jdoc && tl_jbody_ptr == body && tl_jbody_len == len && tl_jbody_hash == h)
        return tl_jdoc;
    api_jcache_clear();
    tl_jdoc = lp_json_parse_prefix(body, len, NULL);
    if (tl_jdoc) {
        tl_jbody_ptr = body;
        tl_jbody_len = len;
        tl_jbody_hash = h;
    }
    return tl_jdoc;
}

void api_http(int c, int code, const char *body) {
    api_jcache_clear();
    api_db_release();
    lp_http_reply(c, code, body);
}

void api_capture_begin(int stdio_mode) {
    lp_http_capture_begin(stdio_mode);
}

const char *api_capture_end(int stdio_mode, int *code_out) {
    return lp_http_capture_end(stdio_mode, code_out);
}

const char *api_jvalue(const char *body, const char *key) {
    const lp_json *j = api_jdoc(body);
    return lp_json_text(j, lp_json_get(j, LP_JSON_ROOT, key), NULL);
}

int api_jstr(const char *body, const char *key, char *out, size_t cap) {
    const lp_json *j = api_jdoc(body);
    size_t n = 0;
    const char *s = lp_json_string(j, lp_json_get(j, LP_JSON_ROOT, key), &n);
    int ok = s && n < cap && !memchr(s, 0, n);
    if (ok) { memcpy(out, s, n); out[n] = 0; }
    return ok;
}

int api_jbool(const char *body, const char *key, int dflt) {
    const lp_json *j = api_jdoc(body);
    uint32_t v = lp_json_get(j, LP_JSON_ROOT, key);
    bool b; const char *s = lp_json_string(j, v, NULL);
    return lp_json_bool(j, v, &b) ? b : s && !strcmp(s, "true") ? 1 : s && !strcmp(s, "false") ? 0 : dflt;
}

int api_jint(const char *body, const char *key, int *out) {
    const lp_json *j = api_jdoc(body);
    int64_t v;
    int ok = lp_json_integer(j, lp_json_get(j, LP_JSON_ROOT, key), &v) && v >= INT_MIN && v <= INT_MAX;
    if (ok) *out = (int)v;
    return ok;
}

/* Borrow decoded JSON strings until api_http clears the request. Validate
 * the entire list first to preserve the caller's array ordinals. */
const char *api_input_field(const lp_json *j, const char *key) {
    size_t n = 0;
    const char *s = lp_json_string(j, lp_json_get(j, LP_JSON_ROOT, key), &n);
    return s && n && !memchr(s, 0, n) ? s : NULL;
}

const char *api_input_text(const char *body, const char *key) {
    return api_input_field(api_jdoc(body), key);
}

/* Borrow until the request ends. Losing a long path filter would broaden a
 * scoped code query to every file, so distinguish omission from invalid input. */
const char *api_optional_text(int c, const char *body, const char *field) {
    const lp_json *doc=api_jdoc(body);
    uint32_t key=lp_json_get(doc,LP_JSON_ROOT,field);
    if (key==LP_JSON_NONE) return "";
    size_t n=0;
    const char *path=lp_json_string(doc,key,&n);
    if (path && !memchr(path,0,n)) return path;
    api_reply_error(c,400,"expected a string without embedded NUL",field);
    return NULL;
}

size_t api_parse_str_array(const char *body, const char *key, const char ***items) {
    const lp_json *j = api_jdoc(body);
    uint32_t list = lp_json_get(j, LP_JSON_ROOT, key);
    *items = NULL;
    if (lp_json_kind(j, list) != LP_JSON_ARRAY) return 0;
    uint32_t count = lp_json_count(j, list);
    if (!count || count > INT_MAX) return 0; /* downstream ordinals are signed int */
    const char **values = lp_alloc(sizeof *values * count);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t item = lp_json_item(j, list, i);
        if (lp_json_kind(j, item) == LP_JSON_OBJECT) item = lp_json_get(j, item, "text");
        size_t n = 0;
        const char *s = lp_json_string(j, item, &n);
        if (!s || memchr(s, 0, n)) { lp_free(values); return 0; }
        values[i] = s;
    }
    *items = values;
    return count;
}

int api_name_entity(const char *text, lp_ref *trunk, lp_ref *parts, size_t cap, size_t *nparts) {
    if (!TX) return 0;
    size_t ignored;
    if (!nparts) nparts = &ignored;
    *trunk = lp_text_parts(TX, (const uint8_t *)text, strlen(text), parts, cap, nparts);
    return 1;
}

void api_parts_json(const lp_ref *parts, size_t n, lp_buf *out) {
    for (size_t i = 0; i < n; i++) {
        char id[33];
        api_hex_id(&parts[i].id, id);
        lp_buf_fmt(out, "%s\"%s\"", i ? "," : "", id);
    }
}

void api_emit_path_mask(lp_buf *out, const lp_mask256 *mask) {
    lp_buf_byte(out, '"');
    for (size_t i = LP_MASK256_WORDS; i; --i)
        lp_buf_fmt(out, "%016" PRIx64, (uint64_t)mask->w[i-1]);
    lp_buf_byte(out, '"');
}

void api_emit_mask_values(lp_buf *out, const lp_mask256 *mask) {
    const lp_highway *highway = api_view_highway();
    lp_buf_byte(out, '[');
    if (highway) {
        int shown = 0;
        for (size_t i = 0; i < highway->nbanks; i++) {
            const lp_bank *bank = highway->bank + i;
            if (lp_mask256_get(mask, bank) == -1) continue;
            lp_buf_fmt(out, "%s{\"bank\":\"%s\",\"carrier\":\"%s\",\"encoding\":\"%s\",\"values\":[",
                       shown++ ? "," : "", bank->name, bank->carrier, bank->flags ? "flags" : "enum");
            unsigned values = 0;
            for (uint32_t slot = 0; slot < bank->list->count; slot++) {
                if (!lp_mask256_has(mask, bank, slot)) continue;
                const lp_tier0_record *record = lp_highway_at(highway, bank->list, slot);
                if (!record) continue;
                char id[33];
                api_hex_id(&record->id, id);
                const char *label = lp_highway_identifier(highway, bank->list, slot);
                lp_buf_fmt(out, "%s{\"slot\":%u,\"id\":\"%s\",\"label\":", values++ ? "," : "", slot, id);
                lp_json_str(out, label ? label : "", strlen(label ? label : ""));
                lp_buf_byte(out, '}');
            }
            lp_buf_cstr(out, "]}");
        }
    }
    lp_buf_byte(out, ']');
}

void api_coord_json(const lp_ref *r, lp_buf *out) {
    lp_buf_fmt(out, "[%.17g,%.17g,%.17g,%.17g]",
               (double)r->c.m[0] / LP_FIXED_ONE, (double)r->c.m[1] / LP_FIXED_ONE,
               (double)r->c.m[2] / LP_FIXED_ONE, (double)r->c.m[3] / LP_FIXED_ONE);
}

void api_unit_coord_json(const lp_ref *r, lp_buf *out) {
    double v[4] = {
        (double)r->c.m[0] / LP_FIXED_ONE,
        (double)r->c.m[1] / LP_FIXED_ONE,
        (double)r->c.m[2] / LP_FIXED_ONE,
        (double)r->c.m[3] / LP_FIXED_ONE,
    };
    double s2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3];
    if (s2 > 1e-30) {
        double inv = 1.0 / sqrt(s2);
        for (int d = 0; d < 4; d++) v[d] *= inv;
    } else {
        v[0] = 1.0; v[1] = 0.0; v[2] = 0.0; v[3] = 0.0;
    }
    lp_buf_fmt(out, "[%.17g,%.17g,%.17g,%.17g]", v[0], v[1], v[2], v[3]);
}
