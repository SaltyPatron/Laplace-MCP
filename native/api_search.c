#define _GNU_SOURCE
#include "api_internal.h"
#include <unicode/uchar.h>
#include <errno.h>

/* ---- code_search over the substrate: what an ingested source's files hold, read off the containment index. Nothing is
 * indexed here and nothing is read from a working tree.
 *
 * The query is decomposed as everything is (Native UAX #29): its word segments, and each run of segments with no space
 * between them (an identifier such as lp_ref_compose, a dotted or hyphenated name), are its terms, each the same entity
 * wherever that content was recorded. From the terms the Engine's reader walks up the container index to the files that
 * hold them (held_in: laplace_held_files, one call inside PostgreSQL), each file with the terms below it. A term held directly by more than LAPLACE_CODE_HUB
 * paths of a kind is a hub and is not walked. Files are those of the source's witness (LAPLACE_CODE_SOURCE, the witness's
 * name, default "Laplace Workspace"); each scores the inverse document frequency, over those files, of the terms it
 * holds. The retrieval unit of a file is the lowest node of its content that holds every term the file holds (their
 * common ancestor), else the lowest that holds the most of them; its lines are where its recorded text stands in the
 * file's recorded text. */

/* Scope is a file-format filter, independent of which repository holds it.
 * A directory of documentation can contain actual code and generated data. */
static const char *file_scope(const char *path) {
    static const char *const prose[] = {".md", ".markdown", ".txt", ".rst", ".adoc", ".org", ".tex", ".html", ".htm"};
    static const char *const data[] = {".json", ".jsonl", ".tsv", ".csv", ".lmf", ".ttl", ".yml", ".yaml", ".xml", ".pgn"};
    size_t n = strlen(path);
    if (n > 3 && !strcasecmp(path+n-3, ".gz")) n -= 3;
    for (size_t i = 0; i < sizeof prose / sizeof *prose; ++i) {
        size_t m = strlen(prose[i]);
        if (n >= m && !strncasecmp(path+n-m, prose[i], m)) return "docs";
    }
    for (size_t i = 0; i < sizeof data / sizeof *data; ++i) {
        size_t m = strlen(data[i]);
        if (n >= m && !strncasecmp(path+n-m, data[i], m)) return "data";
    }
    return "code";
}

/* ---- the terms of a text: its word segments that hold a letter or digit, and its runs of segments with no space
 * between them, each once, at most 64, in the order they first stand. */
typedef struct { lp_id id[64]; char text[64][128]; int n, overflow; } Terms;
typedef struct { size_t at, len; } Seg;
typedef lp_vec(Seg) Segs;
static void seg_put(void *sink, size_t offset, size_t length, const lp_ref *value) {
    (void)value;
    lp_push((Segs *)sink, ((Seg){ offset, length }));
}
static int seg_word(const char *s, const Seg *g) {
    const lp_layout *fl = api_flags();
    if (fl) return lp_flags_is_word(fl, s + g->at, g->len) ? 1 : 0;
    for (size_t i = 0; i < g->len; i++) {
        unsigned char ch = (unsigned char)s[g->at + i];
        if (ch >= 0x80 || isalnum(ch)) return 1;
    }
    return 0;
}
static int seg_space(const char *s, const Seg *g) {
    size_t pos = 0;
    while (pos < g->len) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)(s + g->at), g->len, &pos, &cp)) return 0;
        if (!u_isUWhiteSpace((UChar32)cp)) return 0;
    }
    return g->len > 0;
}
static void term_add(Terms *t, const char *s, size_t at, size_t len) {
    if (!len) return;
    lp_id id;
    if (!lp_text_id(TX, s + at, len, &id)) return;
    for (int i = 0; i < t->n; i++) if (!memcmp(t->id[i].b, id.b, 16)) return;
    if (t->n >= 64) { t->overflow = 1; return; }
    t->id[t->n] = id;
    size_t l = len < sizeof t->text[0] - 1 ? len : sizeof t->text[0] - 1;
    memcpy(t->text[t->n], s + at, l);
    t->text[t->n][l] = 0;
    t->n++;
}
static void visit_terms(const char *s, void (*add)(void *,const char *,size_t,size_t), void *t) {
    size_t n = strlen(s);
    if (!TX || !n) return;
    Segs segs = { 0 };
    lp_text_segments(TX, (const uint8_t *)s, n, seg_put, &segs);
    for (size_t i = 0; i < segs.n;) {
        if (seg_space(s, &segs.v[i])) { i++; continue; }
        size_t j = i, words = 0;
        while (j < segs.n && !seg_space(s, &segs.v[j])) {
            if (seg_word(s, &segs.v[j])) { add(t, s, segs.v[j].at, segs.v[j].len); words++; }
            j++;
        }
        if (j - i > 1 && words) add(t, s, segs.v[i].at, segs.v[j - 1].at + segs.v[j - 1].len - segs.v[i].at);
        i = j;
    }
    lp_vec_free(&segs);
}
static void file_term(void *t, const char *s, size_t at, size_t len) { term_add(t,s,at,len); }
static void code_terms(const char *s, Terms *t) {
    memset(t,0,sizeof *t);
    visit_terms(s,file_term,t);
}

/* ---- the query as its own Merkle DAG: every composition the text decomposer makes of it (lp_text_decompose), each
 * with its children, its text and whether a letter or digit is in it. The query is looked up by its IDs, top down:
 * the highest nodes the database holds are what the query shares with it, and below a held node nothing more is
 * asked (Query: the query is decomposed on the client and looked up by ID). */
typedef struct { lp_id id; uint32_t first, n; char *text; int word; } QNode;
typedef struct { lp_vec(QNode) node; lp_vec(lp_id) kid; } QDag;
static const QNode *qdag_node(const QDag *d, const lp_id *id) {
    for (size_t i = d->node.n; i-- > 0;) if (!memcmp(d->node.v[i].id.b, id->b, 16)) return &d->node.v[i];
    return NULL;
}
static lp_ref qdag_compose(void *sink, const lp_ref *ch, uint32_t n, uint8_t tier) {
    QDag *d = sink;
    lp_ref r = lp_ref_compose(ch, n, tier);
    if (qdag_node(d, &r.id)) return r;
    QNode x = { .id = r.id, .first = (uint32_t)d->kid.n, .n = n };
    lp_vec(char) text = { 0 };
    for (uint32_t i = 0; i < n; i++) {
        lp_push(&d->kid, ch[i].id);
        const QNode *k = qdag_node(d, &ch[i].id);
        if (k) { for (const char *c = k->text; *c; c++) lp_push(&text, *c); x.word |= k->word; continue; }
        int64_t cp = lp_tier0_codepoint(T0, &ch[i].id);                    /* a leaf: its codepoint */
        if (cp < 0) continue;
        uint8_t u[4]; size_t l = lp_utf8_put((uint32_t)cp, u);
        for (size_t j = 0; j < l; j++) lp_push(&text, (char)u[j]);
        const lp_layout *fl = api_flags();
        x.word |= fl ? (lp_flags_is_word(fl, (const char *)u, l) ? 1 : 0) : (cp >= 0x80 || isalnum((int)cp));
    }
    lp_push(&text, 0);
    x.text = text.v;
    lp_push(&d->node, x);
    return r;
}
static void qdag_free(QDag *d) { for (size_t i = 0; i < d->node.n; i++) free(d->node.v[i].text); lp_vec_free(&d->node); lp_vec_free(&d->kid); }
/* Which of these IDs the database holds: one round trip (laplace_entities answers the held ones by ordinal). */
static uint8_t *held_ids(PGconn *pg, const lp_id *ids, size_t n) {
    uint8_t *held = calloc(n ? n : 1, 1);
    if (!n) return held;
    Args a = { 0 };
    arg_ids(&a, ids, n);
    char err[256];
    PGresult *r = lpm_read_try(pg, LP_SQL_ENTITIES_ORDINAL, &a, err, sizeof err);
    args_free(&a);
    if (r) {
        for (int row = 0; row < PQntuples(r); row++) {
            int64_t ord = col_i64(r, row, 0);
            if (ord > 0 && (size_t)(ord - 1) < n) held[ord - 1] = 1;
        }
        PQclear(r);
    }
    return held;
}
/* The query's terms: walked from its root down, each held node that holds a letter or digit is a term and nothing
 * under it is; a node the database does not hold is passed through to its children. The runs of segments with no
 * space between them (an identifier written in the query) the database holds are terms too, and a word inside such a
 * run is then the run's, not a term of its own. qinfo: how many nodes the query's DAG has and how many are held. */
static void query_terms(PGconn *pg, const char *s, Terms *t, size_t *qnodes, size_t *qheld) {
    memset(t, 0, sizeof *t);
    *qnodes = *qheld = 0;
    size_t n = strlen(s);
    if (!TX || !n) return;
    QDag d = { 0 };
    lp_ref root = lp_text_decompose(TX, (const uint8_t *)s, n, qdag_compose, &d);
    Terms runs;
    code_terms(s, &runs);                                                     /* words and the runs of segments */
    size_t nask = d.node.n + (size_t)runs.n;
    lp_id *ask = malloc(sizeof *ask * (nask ? nask : 1));
    for (size_t i = 0; i < d.node.n; i++) ask[i] = d.node.v[i].id;
    for (int i = 0; i < runs.n; i++) ask[d.node.n + (size_t)i] = runs.id[i];
    uint8_t *held = held_ids(pg, ask, nask);
    *qnodes = d.node.n;
    for (size_t i = 0; i < d.node.n; i++) *qheld += held[i];
    /* top down from the root, breadth first, each node once */
    lp_vec(lp_id) open = { 0 };
    lp_idmap *seen = lp_idmap_new();
    lp_push(&open, root.id);
    for (size_t at = 0; at < open.n; at++) {
        lp_id id = open.v[at];
        bool fresh;
        lp_idmap_put(seen, &id, &fresh);
        if (!fresh) continue;
        const QNode *x = qdag_node(&d, &id);
        if (!x) {                                                             /* a codepoint: a term when held and a letter or digit */
            int64_t cp = lp_tier0_codepoint(T0, &id);
            if (cp >= 0) {
                char u[8] = { 0 };
                size_t ul = lp_utf8_put((uint32_t)cp, (uint8_t *)u);
                const lp_layout *fl = api_flags();
                int isw = fl ? (lp_flags_is_word(fl, u, ul) ? 1 : 0) : (cp >= 0x80 || isalnum((int)cp));
                if (isw) term_add(t, u, 0, ul);
            }
            continue;
        }
        if (held[x - d.node.v]) { if (x->word) term_add(t, x->text, 0, strlen(x->text)); continue; }
        for (uint32_t k = 0; k < x->n; k++) lp_push(&open, d.kid.v[x->first + k]);
    }
    /* the runs held: each a term, and the words within it its own no more */
    for (int i = 0; i < runs.n; i++) {
        if (!held[d.node.n + (size_t)i]) continue;
        int words = 0;
        for (int w = 0; w < t->n; w++) if (strstr(runs.text[i], t->text[w])) words++;
        if (!words) continue;                                                 /* a run of no term held: nothing it shares */
        Terms kept = { .overflow = t->overflow };
        for (int w = 0; w < t->n; w++) if (!strstr(runs.text[i], t->text[w]) || !strcmp(runs.text[i], t->text[w])) { kept.id[kept.n] = t->id[w]; memcpy(kept.text[kept.n], t->text[w], sizeof t->text[w]); kept.n++; }
        *t = kept;
        /* Preserve the exact full-length BLAKE3 ID computed in runs.id[i] rather than
         * re-hashing the 127-byte truncated display text in runs.text[i]. */
        int dup = 0;
        for (int w = 0; w < t->n; w++) if (lp_id_eq(&t->id[w], &runs.id[i])) { dup = 1; break; }
        if (!dup) {
            if (t->n >= 64) t->overflow = 1;
            else {
                t->id[t->n] = runs.id[i];
                memcpy(t->text[t->n], runs.text[i], sizeof t->text[t->n]);
                t->n++;
            }
        }
    }
    t->overflow |= runs.overflow;
    lp_idmap_free(seen);
    lp_vec_free(&open);
    free(held);
    free(ask);
    qdag_free(&d);
}

/* Inverse document frequency of a term held by df of n documents. */
static double term_idf(double df, double n) { return log(1.0 + (n - df + 0.5) / (df + 0.5)); }

/* ---- the files of a source: the witness or witnesses named so (laplace_witness_trust; the first part of each trunk is
 * its source record), and the files under each trunk, through whatever spine holds them. Kept until the witnesses change. */
static lp_idmap *SCOPE;
static char SCOPE_NAME[256];
static uint8_t SCOPE_SIG[16];
static int SCOPE_WITNESSES;
static lp_id SCOPE_TRUNK;             /* the witness, when exactly one is named so */
static lp_idmap *code_scope(PGconn *pg, Reader *rd, const char *name, int *witnesses) {
    char err[256];
    PGresult *r = lpm_read_try(pg, LP_SQL_WITNESS_TRUST_ID_ORDERED, NULL, err, sizeof err);
    if (!r) { *witnesses = 0; return NULL; }
    int nw = PQntuples(r);
    lp_id *w = malloc(sizeof *w * (size_t)(nw ? nw : 1));
    uint8_t sig[16] = { 0 };
    for (int i = 0; i < nw; i++) {
        memcpy(w[i].b, PQgetvalue(r, i, 0), 16);
        for (int b = 0; b < 16; b++) sig[b] ^= w[i].b[b];
    }
    PQclear(r);
    if (SCOPE_NAME[0] && !strcmp(SCOPE_NAME, name) && !memcmp(SCOPE_SIG, sig, 16)) { free(w); *witnesses = SCOPE_WITNESSES; return SCOPE; }
    int nh = 0;
    Hold *h = paths_of(pg, w, nw, &nh);
    free(w);
    lp_vec(lp_id) records = { 0 };
    lp_vec(int) rows = { 0 };
    lp_vec(lp_vertex) vx = { 0 };
    for (int j = 0; j < nh; j++) {
        size_t nv = lp_path_vertices(h[j].path, (size_t)h[j].path_len, NULL, 0);
        if (!nv) continue;
        lp_vec_reserve(&vx, nv);
        lp_path_vertices(h[j].path, (size_t)h[j].path_len, vx.v, nv);
        lp_push(&records, vx.v[0].id);
        lp_push(&rows, j);
    }
    reader_prefetch(rd, records.v, records.n, sizeof SCOPE_NAME);
    lp_idmap *files = lp_idmap_new(), *front = lp_idmap_new();
    int matched = 0;
    for (size_t i = 0; i < records.n; i++) {
        char *t = reader_text(rd, &records.v[i], sizeof SCOPE_NAME);
        if (!strcmp(t, name)) {
            const Hold *x = &h[rows.v[i]];
            size_t nv = lp_path_vertices(x->path, (size_t)x->path_len, NULL, 0);
            lp_vec_reserve(&vx, nv);
            lp_path_vertices(x->path, (size_t)x->path_len, vx.v, nv);
            for (size_t k = 1; k < nv; k++) lp_idmap_put(front, &vx.v[k].id, NULL);
            SCOPE_TRUNK = x->entity;
            matched++;
        }
        free(t);
    }
    holds_free(h, nh);
    lp_vec_free(&records);
    lp_vec_free(&rows);
    /* down the spine to the files: a node whose first vertex is the OS's record is a file */
    lp_idmap *visited = lp_idmap_new();
    while (lp_idmap_count(front)) {
        for (size_t i = 0; i < lp_idmap_count(front); ++i) lp_idmap_put(visited, lp_idmap_key(front, i), NULL);
        Hold *p = paths_of(pg, lp_idmap_keys(front), (int)lp_idmap_count(front), &nh);
        lp_idmap *next = lp_idmap_new();
        for (int j = 0; j < nh; j++) {
            size_t nv = lp_path_vertices(p[j].path, (size_t)p[j].path_len, NULL, 0);
            if (!nv) continue;
            lp_vec_reserve(&vx, nv);
            lp_path_vertices(p[j].path, (size_t)p[j].path_len, vx.v, nv);
            if (vx.v[0].said == LP_SAID_METADATA) { lp_idmap_put(files, &p[j].entity, NULL); continue; }
            for (size_t k = 0; k < nv; k++) if (vx.v[k].said != LP_SAID_METADATA && lp_idmap_find(visited, &vx.v[k].id) < 0) lp_idmap_put(next, &vx.v[k].id, NULL);
        }
        holds_free(p, nh);
        lp_idmap_free(front);
        front = next;
    }
    lp_idmap_free(front);
    lp_idmap_free(visited);
    lp_vec_free(&vx);
    if (!matched) { lp_idmap_free(files); files = NULL; }
    lp_idmap_free(SCOPE);
    SCOPE = files;
    snprintf(SCOPE_NAME, sizeof SCOPE_NAME, "%s", name);
    memcpy(SCOPE_SIG, sig, 16);
    SCOPE_WITNESSES = matched;
    *witnesses = matched;
    return files;
}

/* a positive count from the environment, dflt when it is not set; a value that is not one is refused (500), never
 * read as the default */
static int env_count(int c, const char *name, int64_t dflt, int64_t *out) {
    *out = dflt;
    if (os_config()->explicit_config) return 1;
    const char *v = getenv(name);
    if (!v || !*v) return 1;
    char *e = NULL;
    errno = 0;
    int64_t x = strtoll(v, &e, 10);
    if (errno == ERANGE || e == v || *e || x < 1) {
        char msg[192];
        snprintf(msg, sizeof msg, "{\"error\":\"%s is not a positive whole number\"}", name);
        api_http(c, 500, msg);
        return 0;
    }
    *out = x;
    return 1;
}

static int bridge_word_ok(const char *w) {
    size_t l = strlen(w);
    if (l < 2 || l > 64) return 0;
    size_t pos = 0, ncp = 0;
    while (pos < l) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)w, l, &pos, &cp)) return 0;
        if (!u_isalpha((UChar32)cp) && cp != ' ' && cp != '-') return 0;
        ncp++;
    }
    return ncp >= 2 && ncp <= 48;
}
static int bridge_fold_utf8(const char *src, size_t len, char *out, size_t cap) {
    size_t pos = 0, w = 0;
    while (pos < len) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)src, len, &pos, &cp)) return 0;
        UChar32 fc = u_foldCase((UChar32)cp, U_FOLD_CASE_DEFAULT);
        uint8_t enc[4];
        size_t elen = lp_utf8_put((uint32_t)fc, enc);
        if (w + elen >= cap) return 0;
        memcpy(out + w, enc, elen);
        w += elen;
    }
    out[w] = 0;
    return 1;
}
static int bridge_has(const char *list, const char *w) {     /* list: "\na\nb\n" */
    char k[64];
    snprintf(k, sizeof k, "\n%s\n", w);
    return strstr(list, k) != NULL;
}

static char *bridge_query(const char *query, lp_buf *info, double *ms, const char **error) {
    uint64_t t0 = os_monotonic_ns();
    *error = NULL;
    const os_config_t *cfg = os_config();
    const char *lang = cfg->code_bridge_language[0] ? cfg->code_bridge_language : "en";
    char concepts[8];
    snprintf(concepts, sizeof concepts, "%d", (cfg->code_bridge_concepts >= 1 && cfg->code_bridge_concepts <= 99) ? cfg->code_bridge_concepts : 2);
    if (!cfg->explicit_config) {
        const char *nc = getenv("LAPLACE_CODE_BRIDGE_CONCEPTS");
        char *end = NULL;
        if (nc && *nc) {
            long k = strtol(nc, &end, 10);
            if (end == nc || *end || k < 1 || k > 99) {
                *ms = 0;
                *error = "{\"error\":\"LAPLACE_CODE_BRIDGE_CONCEPTS is a whole number from 1 to 99\"}";
                return NULL;
            }
            snprintf(concepts, sizeof concepts, "%ld", k);
        }
    }
    lp_buf out = { 0 }, seen = { 0 };
    lp_buf_cstr(&out, query);
    lp_buf_byte(&seen, '\n');
    lp_buf_byte(info, '{');
    Terms qt;
    code_terms(query, &qt);
    int words = 0, added = 0, first = 1;
    LpEngineQuery queries[sizeof qt.id / sizeof qt.id[0]] = {0};
    const char *args[sizeof qt.id / sizeof qt.id[0]][7];
    for (int qi = 0; qi < qt.n; qi++) {
        const char *w = qt.text[qi];
        size_t l = strlen(w);
        if (l < 3 || l > 40) continue;
        lp_buf_byte(&seen, 0);
        if (bridge_has((const char *)seen.b, w)) { seen.n--; continue; }
        seen.n--;
        lp_buf_fmt(&seen, "%s\n", w);
        const char *tokens[] = { "translate", "-n", concepts, "--", w, lang, lang };
        memcpy(args[words], tokens, sizeof tokens);
        queries[words] = (LpEngineQuery){ .count = 7, .tokens = args[words] };
        words++;
    }
    char detail[512] = {0};
    LpEngineHandle *h = words ? api_engine(detail, sizeof detail) : NULL;
    if (words && (!h || lp_engine_query_batch(h, queries, words, lpm_cancelled, NULL, detail, sizeof detail))) {
        lp_buf_free(&out); lp_buf_free(&seen);
        *ms = (double)(os_monotonic_ns() - t0) / 1e6;
        *error = "{\"error\":\"vocabulary bridge engine execution failed\"}";
        return NULL;
    }
    for (int qi = 0; qi < words; qi++) {
        const char *w = args[qi][4];
        char *log = queries[qi].text;
        int listed = 0;
        lp_buf wj = { 0 };
        for (char *line = log; line && *line;) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = 0;
            size_t ll = strlen(lang);
            if (!strncmp(line, "    ", 4) && !strncmp(line + 4, lang, ll) && line[4 + ll] == ' ' && !strstr(line, "(nothing attested)")) {
                char *q = line + 4 + ll;
                while (*q) {
                    while (*q == ' ' || *q == ',') q++;
                    char *e = q;
                    while (*e && *e != ',') e++;
                    char syn[96], key_fold[128];
                    size_t yl = (size_t)(e - q);
                    while (yl && q[yl - 1] == ' ') yl--;
                    if (yl && yl < sizeof syn) {
                        memcpy(syn, q, yl);
                        syn[yl] = 0;
                        if (!bridge_fold_utf8(syn, yl, key_fold, sizeof key_fold)) {
                            memcpy(key_fold, syn, yl + 1);
                        }
                        lp_buf_byte(&seen, 0);
                        int dup = bridge_has((const char *)seen.b, key_fold);
                        seen.n--;
                        if (bridge_word_ok(syn) && !dup && listed < 8) {
                            lp_buf_fmt(&seen, "%s\n", key_fold);
                            lp_buf_fmt(&out, " %s", syn);
                            if (listed) lp_buf_byte(&wj, ',');
                            lp_json_str(&wj, syn, strlen(syn));
                            listed++;
                            added++;
                        }
                    }
                    q = *e ? e + 1 : e;
                }
            }
            line = nl ? nl + 1 : NULL;
        }
        if (listed) {
            if (!first) lp_buf_byte(info, ',');
            lp_json_str(info, w, strlen(w));
            lp_buf_cstr(info, ":[");
            lp_buf_put(info, wj.b, wj.n);
            lp_buf_byte(info, ']');
            first = 0;
        }
        lp_buf_free(&wj);
    }
    lp_engine_queries_free(queries, words);
    lp_buf_byte(info, '}');
    lp_buf_free(&seen);
    *ms = (double)(os_monotonic_ns() - t0) / 1e6;
    if (!added) { lp_buf_free(&out); return NULL; }
    lp_buf_byte(&out, 0);
    return (char *)out.b;
}

/* ---- one hit: a file, its score, and the unit of its content that answers */
typedef struct {
    lp_id file, unit;
    double score;
    const HeldFile *held;
    uint64_t keys;
    int shared;
    char *path, *snippet;
    size_t line0, line1;
    int64_t hilbert;
} CodeHit;
static int hit_cmp(const void *a, const void *b) {
    const CodeHit *x = a, *y = b;
    double sx = x->score, sy = y->score;
    if (sx != sy) return sx < sy ? 1 : -1;
    if (x->shared != y->shared) return y->shared - x->shared;
    return memcmp(x->file.b, y->file.b, 16);
}
static int popcount64(uint64_t x) { int n = 0; while (x) { x &= x - 1; n++; } return n; }
static size_t lines_to(const char *text, size_t upto) {
    size_t l = 1;
    for (size_t i = 0; i < upto && text[i]; i++) if (text[i] == '\n') l++;
    return l;
}

void on_code_search(int c, const char *body) {
    const char *query = api_input_text(body,api_jvalue(body,"query")?"query":"input");
    if (!query) {
        api_http(c, 400, "{\"error\":\"query\"}");
        return;
    }
    int limit = 15;
    if ((api_jvalue(body, "limit") && api_jvalue(body, "top_k")) ||
        (api_jvalue(body, "limit") && !api_jint(body, "limit", &limit)) ||
        (api_jvalue(body, "top_k") && !api_jint(body, "top_k", &limit)) || limit < 1) {
        api_reply_error(c, 400, "supply one positive result limit", NULL);
        return;
    }
    char match[8] = "any";
    if (api_jvalue(body, "match") && (!api_jstr(body, "match", match, sizeof match) ||
        (strcmp(match, "any") && strcmp(match, "all")))) {
        api_reply_error(c, 400, "match must be any or all", NULL);
        return;
    }
    int intersect = !strcmp(match, "all");
    const char *under = api_optional_text(c,body,"path");
    if (!under) return;
    const os_config_t *cfg = os_config();
    const char *source = api_jvalue(body,"source") ? api_input_text(body,"source")
        : cfg->code_source[0] ? cfg->code_source : "Laplace Workspace";
    if (!source) { api_reply_error(c,400,"source must be nonempty",NULL); return; }
    const char *scope_s = api_jvalue(body,"scope") ? api_input_text(body,"scope") : "all";
    if (!scope_s || (strcmp(scope_s,"all") && strcmp(scope_s,"code") &&
                     strcmp(scope_s,"docs") && strcmp(scope_s,"data"))) {
        api_reply_error(c,400,"scope is all, code, docs or data",NULL);
        return;
    }
    int64_t cap, most;
    if (!env_count(c, "LAPLACE_CODE_HUB", cfg->code_hub, &cap) ||
        !env_count(c, "LAPLACE_CODE_NODES", cfg->code_nodes, &most)) return;
    PGconn *pg = api_cc_db(c);
    if (!pg) return;
    uint64_t t0 = os_monotonic_ns();

    /* bridge (LAPLACE_CODE_BRIDGE): the query's words joined by what the database's wordnets attest of them */
    int bridge_default = cfg->code_bridge;
    int bridge = api_jbool(body, "bridge", bridge_default);
    lp_buf binfo = { 0 };
    double bridge_ms = 0;
    const char *bridge_error = NULL;
    char *bridged = bridge ? bridge_query(query, &binfo, &bridge_ms, &bridge_error) : NULL;
    if (bridge_error) { lp_buf_free(&binfo); api_http(c, 502, bridge_error); return; }
    Terms terms;
    size_t qnodes = 0, qheld = 0;
    query_terms(pg, bridged ? bridged : query, &terms, &qnodes, &qheld);
    free(bridged);
    if (terms.overflow) { lp_buf_free(&binfo); api_reply_error(c, 400, "query exceeds the 64-key held_files bitset", NULL); return; }
    if (!terms.n) { lp_buf_free(&binfo); api_http(c, 400, "{\"error\":\"the query holds no word\"}"); return; }

    Reader *rd = reader_new(pg);
    int witnesses = 0;
    uint64_t t_scope = os_monotonic_ns();
    lp_idmap *scope = code_scope(pg, rd, source, &witnesses);
    if (!witnesses || !scope) {
        double ms = (double)(os_monotonic_ns() - t0) / 1e6;
        lp_buf out = { 0 };
        lp_buf_fmt(&out,
                "{\"docs\":0,\"entities\":0,\"ms\":%.3f,\"model\":\"laplace-containment\",\"scope\":\"%s\","
                "\"source\":", ms, scope_s);
        lp_json_str(&out, source, strlen(source));
        lp_buf_fmt(&out,
                ",\"query\":{\"nodes\":%zu,\"held\":%zu},\"witnesses\":0,\"levels\":0,\"cut\":false,"
                "\"error\":\"requested source witness is not ingested\",\"candidates\":{\"reached\":0,\"kept\":0},\"hits\":[]}",
                qnodes, qheld);
        lp_buf_free(&binfo);
        reader_free(rd);
        api_reply_buf(c, 200, &out);
        return;
    }

    /* The registered file set is the document population. Read membership and
     * occurrence counts in one GIN walk, including its incompleteness flags. */
    uint64_t t_walk = os_monotonic_ns(), hubs = 0;
    int levels = 0, cut = 0;
    size_t nfound = 0;
    HeldFile *found = held_in(pg, witnesses == 1 ? &SCOPE_TRUNK : NULL, terms.id, terms.n, cap,
                              most, &hubs, &levels, &cut, &nfound);
    uint64_t t_rank = os_monotonic_ns();
    double holders[64] = {0}, idf[64] = {0}, total = 0;
    size_t population = lp_idmap_count(scope);
    lp_vec(lp_id) files = {0};
    for (size_t i = 0; i < nfound; ++i) {
        const HeldFile *f = found + i;
        if (!f->keys || lp_idmap_find(scope, &f->file) < 0) continue;
        for (int b = 0; b < terms.n; ++b) if ((f->keys >> b) & 1) holders[b]++;
        if (!intersect || popcount64(f->keys) == terms.n) lp_push(&files, f->file);
    }
    for (int b = 0; b < terms.n; ++b) {
        if (holders[b] > 0) {
            idf[b] = term_idf(holders[b], (double)population);
            total += idf[b];
        }
    }

    /* Resolve path and modality before ranking. A response size must not
     * change the eligible population, normalization, or candidate order. */
    size_t reached = files.n;
    char **paths = api_cw_file_names(rd, files.v, files.n);
    size_t path_index = 0;
    lp_vec_free(&files);
    lp_vec(CodeHit) hits = {0};
    double mean = 0;
    for (size_t i = 0; i < nfound; ++i) {
        const HeldFile *f = found + i;
        if (!f->keys || lp_idmap_find(scope, &f->file) < 0) continue;
        int shared = popcount64(f->keys);
        if (intersect && shared != terms.n) continue;
        char *path = paths[path_index++];
        if ((under[0] && !strstr(path, under)) || (strcmp(scope_s, "all") && strcmp(scope_s, file_scope(path)))) {
            free(path);
            continue;
        }
        CodeHit h = { .file = f->file, .unit = f->unit, .path = path, .held = f, .keys = f->keys, .shared = shared };
        mean += (double)f->length;
        lp_push(&hits, h);
    }
    free(paths);
    if (hits.n) mean /= (double)hits.n;
    /* BM25 on the recorded unit length and its measured term counts.
     * Structural altitude is not a document length. */
    const double k1 = 1.2, b_length = 0.75;
    for (size_t i = 0; i < hits.n; ++i) {
        CodeHit *h = hits.v + i;
        double relative = mean > 0 ? (double)h->held->length / mean : 1;
        double norm = k1 * (1 - b_length + b_length * relative);
        for (int b = 0; b < terms.n; ++b) {
            double tf = (double)h->held->count[b];
            if ((h->keys >> b) & 1) h->score += idf[b] * tf * (1 + k1) / (tf + norm);
        }
    }
    if (hits.n) lp_sort(hits.v, hits.n, sizeof *hits.v, hit_cmp);
    int explain = api_jbool(body, "explain", 0);
    size_t shown = explain ? hits.n : hits.n < (size_t)limit ? hits.n : (size_t)limit;

    /* text only for what is returned: each shown unit's lines in its file's recorded text, and its first 60 lines */
    uint64_t t_units = os_monotonic_ns();
    lp_vec(lp_id) units = { 0 };
    /* every shown file's tree read in one walk, a level at a time for all of them */
    lp_id *shown_files = malloc(sizeof *shown_files * (shown ? shown : 1));
    char **texts = calloc(shown ? shown : 1, sizeof *texts);
    size_t *lens = calloc(shown ? shown : 1, sizeof *lens);
    for (size_t i = 0; i < shown; i++) shown_files[i] = hits.v[i].file;
    if (shown) fo_texts(pg, rd, shown_files, shown, texts, lens);
    for (size_t i = 0; i < shown; i++) {
        CodeHit *h = &hits.v[i];
        lp_push(&units, h->unit);
        size_t tn = lens[i];
        char *text = texts[i];
        if (!text) { cut = 1; h->line0 = h->line1 = 0; continue; }
        int whole = !memcmp(h->unit.b, h->file.b, 16);
        char *unit = whole ? strdup("") : reader_text(rd, &h->unit, (size_t)1 << 20);
        const char *at = unit[0] ? strstr(text, unit) : NULL;
        size_t start = at ? (size_t)(at - text) : 0, length = at ? strlen(unit) : tn;
        h->line0 = lines_to(text, start);
        h->line1 = lines_to(text, start + length) - (length && text[start + length - 1] == '\n');
        size_t end = start, nl = 0;
        while (end < start + length && nl < 60) { if (text[end] == '\n') nl++; end++; }
        if (end - start > 8192) { end = start + 8192; while (end > start && ((uint8_t)text[end] & 0xc0) == 0x80) end--; }
        h->snippet = malloc(end - start + 1);
        memcpy(h->snippet, text + start, end - start);
        h->snippet[end - start] = 0;
        free(unit);
        free(text);
    }
    free(shown_files);
    free(texts);
    free(lens);
    if (units.n) {
        Args a = { 0 };
        arg_ids(&a, units.v, units.n);
        char err[256];
        PGresult *r = lpm_read_try(pg, LP_SQL_ENTITIES_ORDINAL_HILBERT, &a, err, sizeof err);
        args_free(&a);
        if (r) {
            for (int row = 0; row < PQntuples(r); row++) {
                int64_t ord = col_i64(r, row, 0);
                if (ord > 0 && (size_t)(ord - 1) < shown) hits.v[ord - 1].hilbert = col_i64(r, row, 1);
            }
            PQclear(r);
        }
    }
    lp_vec_free(&units);

    double ms = (double)(os_monotonic_ns() - t0) / 1e6;
    lp_buf out = { 0 };
    lp_buf_fmt(&out,
            "{\"docs\":%zu,\"entities\":%zu,\"ms\":%.3f,\"model\":\"laplace-containment\",\"scope\":\"%s\","
            "\"source\":", scope ? lp_idmap_count(scope) : 0, nfound, ms, scope_s);
    lp_json_str(&out, source, strlen(source));
    lp_buf_fmt(&out, ",\"query\":{\"nodes\":%zu,\"held\":%zu},\"witnesses\":%d,\"levels\":%d,\"cut\":%s,"
            "\"phases_ms\":{\"scope\":%.1f,\"terms\":%.1f,\"walk\":%.1f,\"rank\":%.1f,\"text\":%.1f},\"terms\":[",
            qnodes, qheld, witnesses, levels, cut ? "true" : "false", (double)(t_walk - t_scope) / 1e6,
            (double)(t_scope - t0) / 1e6, (double)(t_rank - t_walk) / 1e6, (double)(t_units - t_rank) / 1e6,
            (double)(os_monotonic_ns() - t_units) / 1e6);
    for (int b = 0; b < terms.n; b++) {
        char id[33];
        int seed = !(hubs >> b & 1);
        api_hex_id(&terms.id[b], id);
        lp_buf_fmt(&out, "%s{\"text\":", b ? "," : "");
        lp_json_str(&out, terms.text[b], strlen(terms.text[b]));
        lp_buf_fmt(&out, ",\"id\":\"%s\",\"holders\":%.0f,\"idf\":%.6f,\"hub\":%s,\"walked\":%s}", id, holders[b],
                idf[b], hubs >> b & 1 ? "true" : "false", seed ? "true" : "false");
    }
    if (bridge) {
        lp_buf_cstr(&out, "],\"bridge\":{\"words\":");
        lp_buf_put(&out, binfo.b, binfo.n);
        lp_buf_fmt(&out, ",\"ms\":%.3f}", bridge_ms);
    } else lp_buf_byte(&out, ']');
    lp_buf_free(&binfo);
    lp_buf_fmt(&out, ",\"match\":\"%s\",\"hub_limit\":%lld,\"node_limit\":%lld,\"incomplete\":%s,\"truncated\":%s,\"witness_id\":",
               match, (long long)cap, (long long)most, cut || hubs ? "true" : "false", shown < hits.n ? "true" : "false");
    if (witnesses == 1) lp_json_id(&out, &SCOPE_TRUNK); else lp_buf_cstr(&out, "null");
    lp_buf_fmt(&out, ",\"candidates\":{\"reached\":%zu,\"kept\":%zu},\"hits\":[", reached, hits.n);
    for (size_t i = 0; i < shown; i++) {
        CodeHit *h = &hits.v[i];
        char id[33];
        api_hex_id(&h->unit, id);
        double score = total > 0 ? h->score / (total * (1 + k1)) : 0;
        lp_buf_fmt(&out, "%s{\"rank\":%zu,\"path\":", i ? "," : "", i + 1);
        lp_json_str(&out, h->path, strlen(h->path));
        lp_buf_cstr(&out, ",\"scope\":");
        lp_json_cstr(&out, file_scope(h->path));
        lp_buf_cstr(&out, ",\"file\":");
        lp_json_id(&out, &h->file);
        lp_buf_fmt(&out, ",\"unit_length\":%" PRId64 ",\"matches\":[", h->held->length);
        int emitted = 0;
        for (int b = 0; b < terms.n; ++b) if ((h->keys >> b) & 1) {
            lp_buf_fmt(&out, "%s{\"term\":%d,\"id\":", emitted++ ? "," : "", b);
            lp_json_id(&out, &terms.id[b]);
            lp_buf_fmt(&out, ",\"unit_occurrences\":%" PRIu64 "}", h->held->count[b]);
        }
        lp_buf_byte(&out, ']');
        lp_buf_fmt(&out,
                ",\"line0\":%zu,\"line1\":%zu,\"id\":\"%s\",\"hilbert\":\"%016llx\",\"shared\":%d,"
                "\"rerank\":%.6f,\"bm25\":%.6f,\"snippet\":",
                h->line0, h->line1, id, (unsigned long long)h->hilbert, h->shared, score, h->score);
        lp_json_str(&out, h->snippet ? h->snippet : "", strlen(h->snippet ? h->snippet : ""));
        lp_buf_byte(&out, '}');
    }
    lp_buf_cstr(&out, "]}");
    for (size_t i = 0; i < hits.n; i++) { free(hits.v[i].path); free(hits.v[i].snippet); }
    lp_vec_free(&hits);
    free(found);
    reader_free(rd);
    api_reply_buf(c, 200, &out);
}

/* reindex: the code is the database's, so bringing it up to date is ingesting its source again (LAPLACE_CODE_INGEST,
 * default workspace-code, whose recipe supersedes what changed), or one file or directory given as path. */
void on_reindex(int c, const char *body) {
    char path[4096] = "";
    api_jstr(body, "path", path, sizeof path);
    const os_config_t *cfg = os_config();
    const char *src = cfg->code_ingest[0] ? cfg->code_ingest : NULL;
    if (path[0]) {
        if (!(path[0] == '/' || (isalpha((unsigned char)path[0]) && path[1] == ':'))) { api_http(c, 400, "{\"error\":\"path is absolute\"}"); return; }
        if (!os_exists(path)) { api_http(c, 400, "{\"error\":\"path does not exist\"}"); return; }
    }
    char *av[] = { (char *)ENGINE, "ingest", path[0] ? path : (char *)(src && *src ? src : "workspace-code"), NULL };
    api_on_engine(c, av);
}

/* ---- rerank: documents scored against a query by continuous substrate salience IDF + real unpacked 4D entity.coord
 * Fréchet curve distance (lp_frechet4), returning both typed channels cleanly with zero binary hub cliffs. */
typedef struct { uint32_t index, shared; double score, frechet4d; size_t bytes; } RerankItem;
static int cmp_rerank_item(const void *a, const void *b) {
    const RerankItem *x = a, *y = b;
    if (x->score != y->score) return x->score < y->score ? 1 : -1;
    if (x->frechet4d != y->frechet4d) return x->frechet4d < y->frechet4d ? -1 : 1;
    if (x->bytes != y->bytes) return x->bytes < y->bytes ? -1 : 1;
    return (x->index > y->index) - (x->index < y->index);
}

/* Reranking has no file-search bitmask. The request's distinct terms
 * define the coordinate array. Keep exact local coordinates for missing IDs. */
static void rank_term(void *context, const char *s, size_t at, size_t len) {
    lp_idmap *terms = context;
    lp_ref term = lp_text_decompose(TX, (const uint8_t *)s + at, len, NULL, NULL);
    *(lp_coord *)lp_idmap_get(terms, &term.id, NULL) = term.c;
}

static void rank_curve(lp_idmap *terms, lp_idmap *all, const uint8_t *has,
                       const double *coords, double *out) {
    for (size_t i = 0; i < lp_idmap_count(terms); i++) {
        size_t u = (size_t)lp_idmap_find(all, lp_idmap_key(terms,i));
        if (has[u]) memcpy(out + 4*i, coords + 4*u, 4*sizeof(double));
        else lp_coord_xyzm(lp_idmap_at(terms,i), out + 4*i);
    }
}

void on_rerank(int c, const char *body) {
    const char *query = api_input_text(body,"query");
    if (!query) query = api_input_text(body,"input");
    if (!query) { api_reply_error(c,400,"query",NULL); return; }
    const char **docs;
    size_t nd = api_parse_str_array(body, "documents", &docs);
    if (!nd) { api_reply_error(c,400,"documents",NULL); return; }
    int top_n = (int)nd;
    if (api_jvalue(body,"top_n") && (!api_jint(body,"top_n",&top_n) || top_n < 1 || (size_t)top_n > nd)) {
        lp_free(docs);
        api_reply_error(c,400,"top_n is from 1 to the number of documents",NULL);
        return;
    }
    PGconn *pg = api_cc_db(c);
    if (!pg) { lp_free(docs); return; }
    uint64_t t0 = os_monotonic_ns();
    lp_idmap *q = lp_idmap_sized(sizeof(lp_coord)), *umap = lp_idmap_new();
    visit_terms(query,rank_term,q);
    size_t nq = lp_idmap_count(q), longest = 0;
    for (size_t b = 0; b < nq; b++) lp_idmap_put(umap,lp_idmap_key(q,b),NULL);
    lp_idmap **terms = lp_alloc(nd * sizeof *terms);
    for (size_t i = 0; i < nd; i++) {
        terms[i] = lp_idmap_sized(sizeof(lp_coord));
        visit_terms(docs[i],rank_term,terms[i]);
        size_t n = lp_idmap_count(terms[i]);
        if (n > longest) longest = n;
        for (size_t j = 0; j < n; j++) lp_idmap_put(umap,lp_idmap_key(terms[i],j),NULL);
    }
    size_t nu = lp_idmap_count(umap);
    if (nu > INT_MAX) {
        for (size_t i = 0; i < nd; i++) lp_idmap_free(terms[i]);
        lp_idmap_free(q); lp_idmap_free(umap); lp_free(terms); lp_free(docs);
        api_reply_error(c,400,"term count exceeds coordinate ordinal range",NULL);
        return;
    }
    double *idf = lp_alloc((nq ? nq : 1) * sizeof *idf), total = 0.0;
    if (nq) {
        int nsal = 0;
        LpSalienceRow *sal = salience_of(pg,lp_idmap_keys(q),(int)nq,NULL,0,&nsal);
        for (size_t b = 0; b < nq; b++) idf[b] = 1.0;
        for (int r = 0; r < nsal; r++)
            if (sal[r].ord >= 1 && (size_t)sal[r].ord <= nq && sal[r].info_bits > 0.0)
                idf[sal[r].ord - 1] = sal[r].info_bits;
        free(sal);
        for (size_t b = 0; b < nq; b++) total += idf[b];
    }
    double *coords = lp_alloc((nu ? nu : 1)*4*sizeof(double));
    uint8_t *has = lp_zalloc(nu ? nu : 1);
    if (nu) coords_of(pg,lp_idmap_keys(umap),(int)nu,coords,has);
    double *qc = lp_alloc((nq ? nq : 1)*4*sizeof(double));
    double *dc = lp_alloc((longest ? longest : 1)*4*sizeof(double));
    rank_curve(q,umap,has,coords,qc);
    RerankItem *items = lp_alloc(nd * sizeof *items);
    for (size_t i = 0; i < nd; i++) {
        lp_idmap *d = terms[i];
        items[i] = (RerankItem){ (uint32_t)i, 0, 0.0, INFINITY, strlen(docs[i]) };
        for (size_t b = 0; b < nq; b++)
            if (lp_idmap_find(d,lp_idmap_key(q,b)) >= 0) {
                items[i].shared++;
                items[i].score += idf[b];
            }
        if (total > 0.0) items[i].score /= total;
        if (nq && lp_idmap_count(d)) {
            rank_curve(d,umap,has,coords,dc);
            double fd = lp_frechet4(qc,nq,dc,lp_idmap_count(d));
            if (isfinite(fd) && fd >= 0.0) items[i].frechet4d = fd;
        }
        lp_idmap_free(d);
    }
    lp_free(docs); lp_free(terms); lp_free(qc); lp_free(dc);
    lp_free(coords); lp_free(has); lp_free(idf);
    lp_idmap_free(q); lp_idmap_free(umap);
    /* Every document competes before the requested output count is applied. */
    lp_sort(items, nd, sizeof *items, cmp_rerank_item);
    size_t shown = (size_t)top_n < nd ? (size_t)top_n : nd;
    double ms = (double)(os_monotonic_ns() - t0) / 1e6;
    lp_buf out = { 0 };
    lp_buf_fmt(&out, "{\"model\":\"laplace-salience-frechet4d\",\"ms\":%.3f,\"results\":[", ms);
    for (size_t i = 0; i < shown; i++) {
        lp_buf_fmt(&out, "%s{\"index\":%u,\"relevance_score\":%.6f,\"shared\":%u,\"frechet_4d\":",
                i ? "," : "", items[i].index, items[i].score, items[i].shared);
        if (isfinite(items[i].frechet4d)) lp_buf_fmt(&out, "%.6f}", items[i].frechet4d);
        else lp_buf_cstr(&out, "null}");
    }
    lp_buf_cstr(&out, "]}");
    lp_free(items);
    api_reply_buf(c, 200, &out);
}
