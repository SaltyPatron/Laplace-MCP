/* Chess reads of recorded games (Sequence 27.2-27.3, Corpora: Games, Conflicts K2):
 *
 * A game occurrence G is line | [line, meta(, clocks, notes)] (or [meta, raw_movetext] when unreplayable):
 *   line    [P0, P1, ..., Pn] (P0 alone for n == 0 plies)
 *   meta    10 positional game-altitude slots: [seats, result, date, event, site, round, eco, tc, variant, counters]
 *   seats   [seat_0, seat_1] (0 = White, 1 = Black), each seat [name, elo|-] or [["FIDE", id], name, elo|-]
 *   clocks  [c_0, ..., c_{n-1}] integer deciseconds per ply ('-' where absent)
 * SAN, UCI, FEN, [%clk], and PGN headers are synthesized at this read edge from the canonical board trajectory and
 * positional occurrence slots; zero KVP tag pairs, raw FENs, or [%clk] strings exist in the database. */
#include "api_chess_internal.h"

static int chess_page(int c,const char *body,int *limit,int *offset,int *opponents){
    if ((api_jvalue(body,"limit") && (!api_jint(body,"limit",limit) || *limit<1)) ||
        (api_jvalue(body,"offset") && (!api_jint(body,"offset",offset) || *offset<0)) ||
        (opponents && api_jvalue(body,"opponents") &&
          (!api_jint(body,"opponents",opponents) || *opponents<0))) {
        api_reply_error(c,400,"limit must be positive, offset and opponents nonnegative",NULL);
        return 0;
    }
    return 1;
}
int lp_chess_is_cp(const lp_id *id){ return lp_tier0_codepoint(T0, id) >= 0; }
int lp_chess_cp_is(const lp_id *id, uint32_t c){ return lp_tier0_codepoint(T0, id) == (int64_t)c; }

Verts lp_chess_verts_of(const uint8_t *ewkb, size_t len){
    Verts v = { 0 };
    size_t nv = lp_path_vertices(ewkb, len, NULL, 0);
    if (!nv) return v;
    lp_vertex *x = malloc(sizeof(lp_vertex) * nv);
    lp_path_vertices(ewkb, len, x, nv);
    size_t total = 0;
    for (size_t i = 0; i < nv; i++) total += x[i].run ? x[i].run : 1;
    v.id = malloc(sizeof(lp_id) * total);
    v.said = malloc(sizeof(uint32_t) * total);
    for (size_t i = 0; i < nv; i++) {
        uint32_t run = x[i].run ? x[i].run : 1;
        for (uint32_t k = 0; k < run; k++) { v.id[v.n] = x[i].id; v.said[v.n++] = x[i].said; }
    }
    free(x);
    return v;
}
void lp_chess_verts_free(Verts *v){ free(v->id); free(v->said); memset(v, 0, sizeof *v); }

void lp_chess_paths_init(Paths *p){ memset(p, 0, sizeof *p); p->at = lp_idmap_sized(sizeof(int)); }
void lp_chess_paths_add_ids(PGconn *pg, const lp_id *ids, size_t n, Paths *p){
    if (!p->at) lp_chess_paths_init(p);
    if (!n) return;
    lp_vec(lp_id) fresh_ids = { 0 };
    lp_idmap *queued = lp_idmap_new();
    for (size_t i = 0; i < n; i++) {
        if (lp_chess_is_cp(&ids[i]) || lp_idmap_find(p->at, &ids[i]) >= 0) continue;
        bool fr; lp_idmap_put(queued, &ids[i], &fr);
        if (fr) lp_push(&fresh_ids, ids[i]);
    }
    lp_idmap_free(queued);
    if (!fresh_ids.n) { lp_vec_free(&fresh_ids); return; }
    int nh = 0;
    Hold *h = paths_of(pg, fresh_ids.v, (int)fresh_ids.n, &nh);
    lp_vec_free(&fresh_ids);
    if (nh > 0) {
        p->v = realloc(p->v, (p->n + (size_t)nh) * sizeof(Verts));
        for (int k = 0; k < nh; k++) {
            bool fr; size_t s = lp_idmap_put(p->at, &h[k].entity, &fr);
            if (!fr) continue;
            *(int *)lp_idmap_at(p->at, s) = (int)p->n;
            p->v[p->n++] = lp_chess_verts_of(h[k].path, (size_t)h[k].path_len);
        }
    }
    holds_free(h, nh);
}
void lp_chess_paths_read(PGconn *pg, const lp_id *ids, size_t n, Paths *p){ lp_chess_paths_init(p); lp_chess_paths_add_ids(pg, ids, n, p); }
const Verts *lp_chess_path_at(const Paths *p, const lp_id *id){
    if (!p->at) return NULL;
    int64_t s = lp_idmap_find(p->at, id);
    return s < 0 ? NULL : &p->v[*(int *)lp_idmap_at(p->at, (size_t)s)];
}
void lp_chess_paths_free(Paths *p){
    for (size_t i = 0; i < p->n; i++) lp_chess_verts_free(&p->v[i]);
    free(p->v);
    if (p->at) lp_idmap_free(p->at);
    memset(p, 0, sizeof *p);
}

int lp_chess_parse_uint_str(const char *s, unsigned *out){
    if (!s || !*s || strlen(s) > 9) return 0;
    unsigned v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10u + (unsigned)(*p - '0');
    }
    *out = v;
    return 1;
}
int lp_chess_uint_from_reader(Reader *rd, const lp_id *id, unsigned *out){
    char *t = reader_text(rd, id, 32);
    int ok = lp_chess_parse_uint_str(t, out);
    free(t);
    return ok;
}

static int is_meta_verts(const Verts *v){
    if (!v || v->n != 10) return 0;
    int64_t r = lp_tier0_codepoint(T0, &v->id[1]);
    if (r != '1' && r != '0' && r != '=' && r != '*') return 0;
    return lp_chess_cp_is(&v->id[0], '-') || v->said[0] == LP_SAID_TUPLE;
}
static void decode_seat_verts(const Verts *sv, SeatInfo *out){
    memset(out, 0, sizeof *out);
    if (!sv || (sv->n != 2 && sv->n != 3)) return;
    size_t ni = sv->n == 3 ? 1 : 0, ei = sv->n == 3 ? 2 : 1;
    if (sv->n == 3) { out->fide_node = sv->id[0]; out->has_fide = 1; }
    out->name = sv->id[ni];
    out->has_name = !lp_chess_cp_is(&sv->id[ni], '-');
    if (!lp_chess_cp_is(&sv->id[ei], '-')) { out->elo = sv->id[ei]; out->has_elo = 1; }
}

/* Batch-hydrate Game structs (G -> meta -> seats -> seat_0/seat_1 -> composite date/tc/counters/fide).
 * mode 0: seat IDs only (unfiltered roster); mode 1: date/elo/variant for sorting & summaries; mode 2: full single-game tags. */
static void games_load_range(PGconn *pg, Load *L, size_t begin, size_t end, int mode){
    if (begin >= end) return;
    Paths p; lp_chess_paths_init(&p);
    lp_vec(lp_id) q = { 0 };
    for (size_t i = begin; i < end; i++) lp_push(&q, L->g[i].rec);
    lp_chess_paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    for (size_t i = begin; i < end; i++) {
        const Verts *v = lp_chess_path_at(&p, &L->g[i].rec);
        if (!v) continue;
        if (v->n >= 2 && (v->said[0] == LP_SAID_TUPLE || v->said[0] == LP_SAID_METADATA)) lp_push(&q, v->id[0]);
        if (v->n >= 2 && (v->said[1] == LP_SAID_TUPLE || v->said[1] == LP_SAID_METADATA)) lp_push(&q, v->id[1]);
    }
    lp_chess_paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    for (size_t i = begin; i < end; i++) {
        Game *g = &L->g[i];
        const Verts *v = lp_chess_path_at(&p, &g->rec);
        if (!v) { g->line = g->rec; g->has_line = 1; g->replays = 1; continue; }
        const Verts *m0 = v->n == 2 && (v->said[0] == LP_SAID_TUPLE || v->said[0] == LP_SAID_METADATA) ? lp_chess_path_at(&p, &v->id[0]) : NULL;
        const Verts *m1 = v->n >= 2 && v->n <= 4 && (v->said[1] == LP_SAID_TUPLE || v->said[1] == LP_SAID_METADATA) ? lp_chess_path_at(&p, &v->id[1]) : NULL;
        if (is_meta_verts(m0)) {
            g->meta = v->id[0]; g->has_meta = 1; g->replays = 0;
        } else if (is_meta_verts(m1)) {
            g->line = v->id[0]; g->has_line = 1; g->replays = 1;
            g->meta = v->id[1]; g->has_meta = 1;
            if (v->n >= 3 && !lp_chess_cp_is(&v->id[2], '-')) { g->clocks = v->id[2]; g->has_clocks = 1; }
            if (v->n >= 4 && !lp_chess_cp_is(&v->id[3], '-')) { g->notes = v->id[3]; g->has_notes = 1; }
        } else {
            g->line = g->rec; g->has_line = 1; g->replays = 1;
        }
        if (!g->has_meta) continue;
        const Verts *mv = is_meta_verts(m0) ? m0 : m1;
        if (!lp_chess_cp_is(&mv->id[0], '-')) lp_push(&q, mv->id[0]);
        if (mode >= 1 && !lp_chess_cp_is(&mv->id[2], '-') && mv->said[2] == LP_SAID_TUPLE) lp_push(&q, mv->id[2]);
        if (mode >= 2 && !lp_chess_cp_is(&mv->id[7], '-') && mv->said[7] == LP_SAID_TUPLE) lp_push(&q, mv->id[7]);
        if (mode >= 2 && !lp_chess_cp_is(&mv->id[9], '-') && mv->said[9] == LP_SAID_TUPLE) lp_push(&q, mv->id[9]);
    }
    lp_chess_paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    for (size_t i = begin; i < end; i++) {
        Game *g = &L->g[i];
        if (!g->has_meta) continue;
        const Verts *mv = lp_chess_path_at(&p, &g->meta);
        if (!mv || mv->n != 10) continue;
        const Verts *sv = !lp_chess_cp_is(&mv->id[0], '-') ? lp_chess_path_at(&p, &mv->id[0]) : NULL;
        if (sv && sv->n == 2) { lp_push(&q, sv->id[0]); lp_push(&q, sv->id[1]); }
    }
    lp_chess_paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    if (mode >= 2) {
        for (size_t i = begin; i < end; i++) {
            Game *g = &L->g[i];
            if (!g->has_meta) continue;
            const Verts *mv = lp_chess_path_at(&p, &g->meta);
            if (!mv || mv->n != 10) continue;
            const Verts *sv = !lp_chess_cp_is(&mv->id[0], '-') ? lp_chess_path_at(&p, &mv->id[0]) : NULL;
            if (sv && sv->n == 2) {
                for (int s = 0; s < 2; s++) {
                    const Verts *seat = lp_chess_path_at(&p, &sv->id[s]);
                    if (seat && seat->n == 3) lp_push(&q, seat->id[0]);
                }
            }
        }
        lp_chess_paths_add_ids(pg, q.v, q.n, &p); q.n = 0;
    }

    lp_idmap *texts = mode >= 1 ? lp_idmap_new() : NULL;
    for (size_t i = begin; i < end; i++) {
        Game *g = &L->g[i];
        if (!g->has_meta) continue;
        const Verts *mv = lp_chess_path_at(&p, &g->meta);
        if (!mv || mv->n != 10) continue;
        int64_t rcp = lp_tier0_codepoint(T0, &mv->id[1]);
        g->res_cp = rcp > 0 ? (uint32_t)rcp : '*';
        const Verts *sv = !lp_chess_cp_is(&mv->id[0], '-') ? lp_chess_path_at(&p, &mv->id[0]) : NULL;
        if (sv && sv->n == 2) {
            for (int s = 0; s < 2; s++) {
                decode_seat_verts(lp_chess_path_at(&p, &sv->id[s]), &g->seat[s]);
                if (mode >= 2 && g->seat[s].has_name) lp_idmap_put(texts, &g->seat[s].name, NULL);
                if (mode >= 1 && g->seat[s].has_elo) lp_idmap_put(texts, &g->seat[s].elo, NULL);
                if (mode >= 2 && g->seat[s].has_fide) {
                    const Verts *fv = lp_chess_path_at(&p, &g->seat[s].fide_node);
                    if (fv && fv->n == 2) { g->seat[s].fide_node = fv->id[1]; lp_idmap_put(texts, &fv->id[1], NULL); }
                    else g->seat[s].has_fide = 0;
                }
            }
        }
        if (mode == 0) continue;
        if (!lp_chess_cp_is(&mv->id[2], '-')) {
            g->date = mv->id[2]; g->has_date = 1;
            const Verts *dv = mv->said[2] == LP_SAID_TUPLE ? lp_chess_path_at(&p, &mv->id[2]) : NULL;
            if (dv && dv->n == 3) { for (int k = 0; k < 3; k++) lp_idmap_put(texts, &dv->id[k], NULL); }
            else lp_idmap_put(texts, &mv->id[2], NULL);
        }
        if (!lp_chess_cp_is(&mv->id[3], '-')) { g->event = mv->id[3]; g->has_event = 1; if (mode >= 2) lp_idmap_put(texts, &g->event, NULL); }
        if (!lp_chess_cp_is(&mv->id[4], '-')) { g->site = mv->id[4]; g->has_site = 1; if (mode >= 2) lp_idmap_put(texts, &g->site, NULL); }
        if (!lp_chess_cp_is(&mv->id[5], '-')) { g->round = mv->id[5]; g->has_round = 1; if (mode >= 2) lp_idmap_put(texts, &g->round, NULL); }
        if (!lp_chess_cp_is(&mv->id[6], '-')) { g->eco = mv->id[6]; g->has_eco = 1; if (mode >= 2) lp_idmap_put(texts, &g->eco, NULL); }
        if (!lp_chess_cp_is(&mv->id[7], '-')) {
            g->tc = mv->id[7]; g->has_tc = 1;
            if (mode >= 2) {
                const Verts *tv = mv->said[7] == LP_SAID_TUPLE ? lp_chess_path_at(&p, &mv->id[7]) : NULL;
                if (tv && tv->n == 2) { lp_idmap_put(texts, &tv->id[0], NULL); lp_idmap_put(texts, &tv->id[1], NULL); }
                else lp_idmap_put(texts, &mv->id[7], NULL);
            }
        }
        if (!lp_chess_cp_is(&mv->id[8], '-')) { g->variant = mv->id[8]; g->has_variant = 1; lp_idmap_put(texts, &g->variant, NULL); }
        if (!lp_chess_cp_is(&mv->id[9], '-')) {
            g->counters = mv->id[9]; g->has_counters = 1;
            const Verts *cv = mv->said[9] == LP_SAID_TUPLE ? lp_chess_path_at(&p, &mv->id[9]) : NULL;
            if (cv && cv->n == 2) { lp_idmap_put(texts, &cv->id[0], NULL); lp_idmap_put(texts, &cv->id[1], NULL); }
            else lp_idmap_put(texts, &mv->id[9], NULL);
        }
    }
    if (texts) {
        if (lp_idmap_count(texts)) reader_prefetch(L->rd, lp_idmap_keys(texts), lp_idmap_count(texts), 512);
        lp_idmap_free(texts);
    }
    lp_chess_paths_free(&p);
    lp_vec_free(&q);
}
void lp_chess_games_load_mode(PGconn *pg, Load *L, int mode){
    for (size_t begin = 0; begin < L->n; begin += RECORD_BATCH) {
        size_t end = begin + RECORD_BATCH < L->n ? begin + RECORD_BATCH : L->n;
        games_load_range(pg, L, begin, end, mode);
    }
}
static void games_load_mode(PGconn *pg, Load *L, int mode){ lp_chess_games_load_mode(pg, L, mode); }
static void games_load(PGconn *pg, Load *L){ lp_chess_games_load_mode(pg, L, 1); }

const char *lp_chess_result_str(const Game *g){
    if (!g->has_meta) return NULL;
    if (g->res_cp == '1') return "1-0";
    if (g->res_cp == '0') return "0-1";
    if (g->res_cp == '=') return "1/2-1/2";
    return "*";
}
char *lp_chess_date_text(Reader *rd, const Game *g){
    if (!g->has_date) return NULL;
    lp_id parts[4];
    size_t n = reader_parts(rd, &g->date, parts, 4);
    if (n == 3) {
        unsigned y = 0, m = 0, d = 0;
        if (lp_chess_uint_from_reader(rd, &parts[0], &y) && lp_chess_uint_from_reader(rd, &parts[1], &m) && lp_chess_uint_from_reader(rd, &parts[2], &d)) {
            char ys[8], ms[4], ds[4], *out = malloc(16);
            if (y) snprintf(ys, sizeof ys, "%04u", y); else memcpy(ys, "????", 5);
            if (m) snprintf(ms, sizeof ms, "%02u", m); else memcpy(ms, "??", 3);
            if (d) snprintf(ds, sizeof ds, "%02u", d); else memcpy(ds, "??", 3);
            snprintf(out, 16, "%s.%s.%s", ys, ms, ds);
            return out;
        }
    }
    return reader_text(rd, &g->date, 64);
}
char *lp_chess_tc_text(Reader *rd, const Game *g){
    if (!g->has_tc) return NULL;
    lp_id parts[3];
    size_t n = reader_parts(rd, &g->tc, parts, 3);
    if (n == 2) {
        unsigned base = 0, inc = 0;
        if (lp_chess_uint_from_reader(rd, &parts[0], &base) && lp_chess_uint_from_reader(rd, &parts[1], &inc)) {
            char *out = malloc(32);
            snprintf(out, 32, "%u+%u", base, inc);
            return out;
        }
    }
    return reader_text(rd, &g->tc, 64);
}
void lp_chess_emit_str(lp_buf *o, const char *s){ lp_json_cstr(o, s); }
void lp_chess_emit_opt_id(lp_buf *o, Reader *rd, const char *key, const lp_id *id, int has){
    char *t = has ? reader_text(rd, id, 512) : NULL;
    lp_buf_fmt(o, ",\"%s\":", key);
    lp_chess_emit_str(o, t);
    free(t);
}


static const Load *SORT_L; static char **SORT_DATE;
static int newest_first(const void *a, const void *b){
    size_t x = *(const size_t *)a, y = *(const size_t *)b;
    const char *dx = SORT_DATE[x] ? SORT_DATE[x] : "", *dy = SORT_DATE[y] ? SORT_DATE[y] : "";
    int c = strcmp(dy, dx); if (c) return c;
    const Game *gx = &SORT_L->g[x], *gy = &SORT_L->g[y];
    if (gx->order != gy->order) return gx->order > gy->order ? -1 : 1;
    int r = memcmp(&gx->rec, &gy->rec, 16);
    if (r) return r;
    return (gx->side > gy->side) - (gx->side < gy->side);
}
static size_t *ordered(const Load *L){
    size_t *idx = malloc(sizeof(size_t) * (L->n ? L->n : 1));
    char **date = calloc(L->n ? L->n : 1, sizeof(char *));
    for (size_t i = 0; i < L->n; i++) { idx[i] = i; date[i] = lp_chess_date_text(L->rd, &L->g[i]); }
    SORT_L = L; SORT_DATE = date; lp_sort(idx, L->n, sizeof(size_t), newest_first);
    for (size_t i = 0; i < L->n; i++) free(date[i]);
    free(date);
    return idx;
}
void lp_chess_load_free(Load *L){ free(L->g); if (L->rd) reader_free(L->rd); memset(L, 0, sizeof *L); }
Game *lp_chess_game_add(Load *L, const lp_id *rec){
    if (L->n == L->cap) { L->cap = L->cap ? L->cap * 2 : 256; L->g = realloc(L->g, sizeof(Game) * L->cap); }
    Game *g = &L->g[L->n++]; memset(g, 0, sizeof *g); g->rec = *rec; g->side = -1; return g;
}
static void load_free(Load *L){ lp_chess_load_free(L); }
static Game *game_add(Load *L, const lp_id *rec){ return lp_chess_game_add(L, rec); }
static void emit_page(lp_buf *o, PGconn *pg, const Load *L, const size_t *idx, int offset, int limit, int player){
    size_t from = (size_t)offset < L->n ? (size_t)offset : L->n;
    size_t to = from + (size_t)limit < L->n ? from + (size_t)limit : L->n;
    if (to > from) {
        lp_idmap *pt = lp_idmap_new();
        for (size_t i = from; i < to; i++) {
            const Game *g = &L->g[idx[i]];
            if (g->seat[0].has_name) lp_idmap_put(pt, &g->seat[0].name, NULL);
            if (g->seat[1].has_name) lp_idmap_put(pt, &g->seat[1].name, NULL);
            if (g->has_event) lp_idmap_put(pt, &g->event, NULL);
            if (g->has_eco) lp_idmap_put(pt, &g->eco, NULL);
        }
        if (lp_idmap_count(pt)) reader_prefetch(L->rd, lp_idmap_keys(pt), lp_idmap_count(pt), 512);
        lp_idmap_free(pt);
    }
    Paths lines; lp_chess_lines_read(pg, L, idx + from, to - from, &lines);
    lp_buf_byte(o, '[');
    for (size_t i = from; i < to; i++) { if (i > from) lp_buf_byte(o, ','); lp_chess_emit_row(o, pg, L, &lines, &L->g[idx[i]], player); }
    lp_buf_byte(o, ']');
    lp_chess_paths_free(&lines);
}

/* Per-part claim holders through laplace_holders(_with_standings): kinds=1 selects LP_KIND_CLAIM rows;
 * required (optional, 1 ID) intersects in GIN when endpoint==0; endpoint=1 first vertex, 2 last, 0 any. */
Hold *lp_chess_holds_claims_req(PGconn *pg, const lp_id *keys, int nkeys, const lp_id *required, int64_t cap,
                              int16_t endpoint, int standing, int *hub, int *nout){
    *nout = 0;
    if (hub && nkeys > 0) memset(hub, 0, sizeof(int) * 2 * (size_t)nkeys);
    if (!nkeys) return NULL;
    lp_vec(Hold) out = { 0 };
    Args args = { 0 };
    for (int off = 0; off < nkeys; off += (int)DB_ID_WINDOW) {
        int chunk = nkeys - off;
        if (chunk > (int)DB_ID_WINDOW) chunk = (int)DB_ID_WINDOW;
        args_reset(&args);
        arg_ids(&args, keys + off, (size_t)chunk);
        arg_ids(&args, required, required ? 1 : 0);
        arg_bool(&args, true);
        arg_i16(&args, (int16_t)-1);
        arg_i64(&args, cap);
        arg_i16(&args, (int16_t)1);
        arg_null(&args);
        arg_i16(&args, endpoint);
        PGresult *rows = db_call(pg, standing ? LP_SQL_HOLDERS_WITH_STANDINGS : LP_SQL_HOLDERS, &args);
        for (int row = 0; row < PQntuples(rows); row++) {
            int ordinal = (int)col_i64(rows, row, 0);
            int claim = (int)col_i16(rows, row, 5);
            if (col_bool(rows, row, 6)) {
                if (hub && ordinal > 0 && ordinal <= chunk) hub[2 * (off + ordinal - 1) + (claim ? 0 : 1)] = 1;
                continue;
            }
            Hold hold = {
                .src = off + ordinal - 1,
                .entity = *col_id(rows, row, 1),
                .tier = col_i16(rows, row, 3),
                .form = col_mask256(rows, row, 4), .has_mask = 1,
                .claim = (uint8_t)claim,
                .path_len = PQgetlength(rows, row, 2),
            };
            hold.path = malloc((size_t)(hold.path_len ? hold.path_len : 1));
            memcpy(hold.path, PQgetvalue(rows, row, 2), (size_t)hold.path_len);
            if (standing && !PQgetisnull(rows, row, 7)) {
                hold.r = col_rating(rows, row, 7);
                hold.matches = col_i64(rows, row, 10);
                hold.stood = 1;
            }
            lp_push(&out, hold);
        }
        PQclear(rows);
    }
    args_free(&args);
    if (out.n > 1) lp_sort(out.v, out.n, sizeof(Hold), hold_order);
    *nout = (int)out.n;
    return out.v;
}

/* Stream-walk trunks down to record entities [rec, claims...] or rec in bounded batches with zero record cap. */
typedef void (*RecordBatchFn)(PGconn *pg, const lp_id *recs, size_t n, int64_t order_base, void *ctx);
static void flush_record_batch(PGconn *pg, Ids *held_batch, lp_idmap *rec_once, int64_t *order, RecordBatchFn fn, void *ctx){
    if (!held_batch->n) return;
    Paths hp; lp_chess_paths_read(pg, held_batch->v, held_batch->n, &hp);
    Ids unwrapped = { 0 };
    for (size_t i = 0; i < held_batch->n; i++) {
        const Verts *v = lp_chess_path_at(&hp, &held_batch->v[i]); int claims = 0;
        if (v) for (size_t k = 1; k < v->n; k++) claims |= v->said[k] == LP_SAID_CLAIM;
        const lp_id *rid = claims ? &v->id[0] : &held_batch->v[i];
        bool fresh; lp_idmap_put(rec_once, rid, &fresh);
        if (fresh) lp_push(&unwrapped, *rid);
    }
    lp_chess_paths_free(&hp);
    held_batch->n = 0;
    if (unwrapped.n) {
        fn(pg, unwrapped.v, unwrapped.n, *order, ctx);
        *order += (int64_t)unwrapped.n;
    }
    lp_vec_free(&unwrapped);
}
static void walk_trunks_stream(PGconn *pg, const lp_id *trunks, size_t ntrunks, RecordBatchFn fn, void *ctx){
    Ids level = { 0 }, held_batch = { 0 };
    lp_idmap *seen = lp_idmap_new();
    lp_idmap *rec_once = lp_idmap_new();
    int64_t order = 0;
    for (size_t i = 0; i < ntrunks; i++) {
        bool fresh; lp_idmap_put(seen, &trunks[i], &fresh);
        if (fresh) lp_push(&level, trunks[i]);
    }
    while (level.n) {
        Ids next = { 0 };
        for (size_t off = 0; off < level.n; off += RECORD_BATCH) {
            size_t chunk = level.n - off < RECORD_BATCH ? level.n - off : RECORD_BATCH;
            Paths lp; lp_chess_paths_read(pg, level.v + off, chunk, &lp);
            for (size_t i = 0; i < chunk; i++) {
                const Verts *v = lp_chess_path_at(&lp, &level.v[off + i]); if (!v) continue;
                for (size_t k = 0; k < v->n; k++) {
                    if (v->said[k] != LP_SAID_RECORD && v->said[k] != LP_SAID_HOLDS && v->said[k] != 0) continue;
                    bool fresh; lp_idmap_put(seen, &v->id[k], &fresh); if (!fresh) continue;
                    if (v->said[k] == LP_SAID_RECORD) {
                        lp_push(&held_batch, v->id[k]);
                        if (held_batch.n >= RECORD_BATCH) flush_record_batch(pg, &held_batch, rec_once, &order, fn, ctx);
                    } else {
                        lp_push(&next, v->id[k]);
                    }
                }
            }
            lp_chess_paths_free(&lp);
        }
        lp_vec_free(&level); level = next;
    }
    flush_record_batch(pg, &held_batch, rec_once, &order, fn, ctx);
    lp_vec_free(&level); lp_vec_free(&held_batch); lp_idmap_free(seen); lp_idmap_free(rec_once);
}
static void collect_records_batch(PGconn *pg, const lp_id *recs, size_t n, int64_t order_base, void *ctx){
    (void)pg;
    Load *L = (Load *)ctx;
    for (size_t i = 0; i < n; i++) {
        Game *g = game_add(L, &recs[i]);
        g->order = order_base + (int64_t)i;
    }
}
static void walk_trunks_records(PGconn *pg, const lp_id *trunks, size_t ntrunks, Load *L){
    walk_trunks_stream(pg, trunks, ntrunks, collect_records_batch, L);
}


/* POST /v1/chess_players {search, limit, offset}:
 * {search, offset, total, players: [{name, games, games_complete, fide_id, title}]}
 * Delegates directly to zero-SPI public.laplace_chess_players inside PostgreSQL shared buffers. */
void on_chess_players(int c, const char *body){
    int limit=25,offset=0;
    if (!chess_page(c,body,&limit,&offset,NULL)) return;
    const char *search=api_optional_text(c,body,"search");
    if (!search) return;
    if (*search) {
        lp_id sid;
        if (!lp_text_id(TX, search, strlen(search), &sid)) { api_http(c, 400, "{\"error\":\"search: no text\"}"); return; }
    }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    Args args = { 0 };
    arg_text_bin(&args, search, strlen(search));
    arg_i32(&args, limit);
    arg_i32(&args, offset);
    char err[256] = "";
    PGresult *res = lpm_read_try(pg, LP_SQL_CHESS_PLAYERS, &args, err, sizeof err);
    args_free(&args);
    if (!res || PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1 || PQgetisnull(res, 0, 0)) {
        if (res) PQclear(res);
        api_reply_error(c, 503, "database", err[0] ? err : api_db_error());
        return;
    }
    const char *pg_json = PQgetvalue(res, 0, 0);
    size_t pg_len = (size_t)PQgetlength(res, 0, 0);
    lp_buf o = { 0 };
    lp_buf_put(&o, pg_json, pg_len);
    PQclear(res);
    api_reply_buf(c, 200, &o);
}

static void append_json_field(lp_buf *o, const lp_json *j, uint32_t obj, const char *key){
    uint32_t v = lp_json_get(j, obj, key);
    if (v == LP_JSON_NONE) return;
    size_t n = 0;
    const char *raw = lp_json_text(j, v, &n);
    if (!raw) return;
    lp_buf_fmt(o, ",\"%s\":", key);
    lp_buf_put(o, raw, n);
}

/* Both profile and career analysis must read the same set of names and seats. */
PGresult *lp_chess_read_player(PGconn *pg, Reader *rd, const char *name, lp_id value,
                               int limit, int offset, int opponents, FideProfile *out,
                               ChessAliasExtras *extras, char *err, size_t err_size){
    /* Resolve unique FIDE profile and attested aliases/handles (never merge ambiguous names). */
    FideProfile fide = { 0 };
    lp_id cand_fnode = { 0 };
    unsigned fide_q = 0;
    int is_digits = lp_chess_parse_uint_str(name, &fide_q) && fide_q > 0;
    if (is_digits) {
        lp_id fk[2] = { lp_chess_T_FIDE, value };
        lp_id_compose(fk, 2, &cand_fnode);
        if (!lp_chess_load_fide_profile(pg, rd, &cand_fnode, name, &fide)) {
            int np = 0; Hold *ph = paths_of(pg, &cand_fnode, 1, &np); holds_free(ph, np);
            if (np > 0) {
                fide.valid = 1;
                fide.fnode = cand_fnode;
                snprintf(fide.id, sizeof fide.id, "%s", name);
            } else {
                FideLink link;
                lp_chess_resolve_fide_links(pg, rd, &value, 1, 0, &link);
                if (link.has_fide) lp_chess_load_fide_profile(pg, rd, &link.fnode, link.digits, &fide);
            }
        }
    } else {
        FideLink link;
        lp_chess_resolve_fide_links(pg, rd, &value, 1, 0, &link);
        if (link.has_fide) {
            lp_chess_load_fide_profile(pg, rd, &link.fnode, link.digits, &fide);
        } else {
            ChessIdVec cv = { 0 };
            lp_chess_collect_case_variant_handles(pg, name, &cv);
            if (cv.n > 0) {
                FideLink *clinks = calloc(cv.n, sizeof(FideLink));
                lp_chess_resolve_fide_links(pg, rd, cv.v, cv.n, 0, clinks);
                for (size_t ci = 0; ci < cv.n; ci++) {
                    if (clinks[ci].has_fide) {
                        lp_chess_load_fide_profile(pg, rd, &clinks[ci].fnode, clinks[ci].digits, &fide);
                        break;
                    }
                }
                free(clinks);
            }
            lp_vec_free(&cv);
        }
    }

    /* Deduplicate all player name IDs (queried name + attested FIDE/online aliases + case-variant online handles) into one bytea[] literal. */
    lp_idmap *name_seen = lp_idmap_new();
    lp_buf arr = { 0 };
    lp_buf_byte(&arr, '{');
    char hex[33];
    {
        lp_idmap_put(name_seen, &value, NULL);
        api_hex_id(&value, hex);
        lp_buf_fmt(&arr, "\"\\\\x%s\"", hex);
        if (!is_digits) {
            ChessIdVec cv = { 0 };
            lp_chess_collect_case_variant_handles(pg, name, &cv);
            for (size_t ci = 0; ci < cv.n; ci++) {
                bool fr; lp_idmap_put(name_seen, &cv.v[ci], &fr);
                if (fr) {
                    api_hex_id(&cv.v[ci], hex);
                    lp_buf_fmt(&arr, ",\"\\\\x%s\"", hex);
                }
            }
            lp_vec_free(&cv);
        }
        if (fide.valid) {
            for (size_t i = 0; i < fide.aliases.n; i++) {
                bool fr; lp_idmap_put(name_seen, &fide.aliases.v[i].name_id, &fr);
                if (fr) {
                    api_hex_id(&fide.aliases.v[i].name_id, hex);
                    lp_buf_fmt(&arr, ",\"\\\\x%s\"", hex);
                }
                if (fide.aliases.v[i].kind != ALIAS_FIDE && fide.aliases.v[i].name) {
                    ChessIdVec cv = { 0 };
                    lp_chess_collect_case_variant_handles(pg, fide.aliases.v[i].name, &cv);
                    for (size_t ci = 0; ci < cv.n; ci++) {
                        if (extras && !lp_id_eq(&cv.v[ci], &fide.aliases.v[i].name_id))
                            lp_push(extras, ((ChessAliasExtra){ cv.v[ci], (int)i }));
                        bool cfr; lp_idmap_put(name_seen, &cv.v[ci], &cfr);
                        if (cfr) {
                            api_hex_id(&cv.v[ci], hex);
                            lp_buf_fmt(&arr, ",\"\\\\x%s\"", hex);
                        }
                    }
                    lp_vec_free(&cv);
                }
            }
        }
    }
    lp_buf_byte(&arr, '}');
    lp_buf_byte(&arr, 0);
    lp_idmap_free(name_seen);

    char fide_param[40] = { 0 };
    const char *fide_val = NULL;
    if (fide.valid) {
        api_hex_id(&fide.fnode, hex);
        snprintf(fide_param, sizeof fide_param, "\\x%s", hex);
        fide_val = fide_param;
    } else if (is_digits) {
        api_hex_id(&cand_fnode, hex);
        snprintf(fide_param, sizeof fide_param, "\\x%s", hex);
        fide_val = fide_param;
    }

    Args cp_args = { 0 };
    arg_text(&cp_args, (const char *)arr.b);
    if (fide_val) arg_text(&cp_args, fide_val);
    else arg_null(&cp_args);
    arg_i32(&cp_args, limit);
    arg_i32(&cp_args, offset);
    arg_i32(&cp_args, opponents);
    PGresult *res = lpm_read_try(pg, LP_SQL_CHESS_PLAYER, &cp_args, err, err_size);
    args_free(&cp_args);
    lp_buf_free(&arr);
    *out = fide;
    return res;
}

/* POST /v1/chess_player {name, limit, offset, opponents} */
void on_chess_player(int c, const char *body){
    int limit=25,offset=0,opponents=25;
    if (!chess_page(c,body,&limit,&offset,&opponents)) return;
    const char *name=api_input_text(body,"name");
    if (!name) { api_http(c, 400, "{\"error\":\"name: as a White or Black tag writes it\"}"); return; }
    if (!lp_chess_fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    lp_id value; if (!lp_text_id(TX, name, strlen(name), &value)) { api_http(c, 400, "{\"error\":\"name: no text\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    Load L = { 0 }; L.rd = reader_new(pg);

    FideProfile fide = { 0 };
    ChessAliasExtras alias_extras = { 0 };
    char cp_err[256] = "";
    PGresult *res = lp_chess_read_player(pg, L.rd, name, value, limit, offset, opponents,
                                          &fide, &alias_extras, cp_err, sizeof cp_err);

    if (!res || PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1 || PQgetisnull(res, 0, 0)) {
        if (res) PQclear(res);
        lp_vec_free(&alias_extras);
        lp_chess_fide_profile_free(&fide);
        load_free(&L);
        api_reply_error(c, 503, "database", cp_err[0] ? cp_err : api_db_error());
        return;
    }

    const char *pg_json = PQgetvalue(res, 0, 0);
    size_t pg_len = (size_t)PQgetlength(res, 0, 0);
    lp_json *j = lp_json_parse(pg_json, pg_len);
    if (!j || lp_json_kind(j, LP_JSON_ROOT) != LP_JSON_OBJECT) {
        if (j) lp_json_free(j);
        PQclear(res);
        lp_vec_free(&alias_extras);
        lp_chess_fide_profile_free(&fide);
        load_free(&L);
        unavailable(c);
        return;
    }

    /* Hydrate per-alias game counts from PostgreSQL's alias_counts array. */
    if (fide.valid && fide.aliases.n) {
        lp_idmap *alias_by_id = lp_idmap_sized(sizeof(int));
        int *alias_next = malloc(sizeof(int) * (fide.aliases.n + alias_extras.n));
        int *alias_target = malloc(sizeof(int) * (fide.aliases.n + alias_extras.n));
        size_t node_n = 0;
        for (size_t i = 0; i < fide.aliases.n; i++) {
            bool fr; size_t at = lp_idmap_put(alias_by_id, &fide.aliases.v[i].name_id, &fr);
            int *head = (int *)lp_idmap_at(alias_by_id, at);
            if (fr) *head = -1;
            alias_next[node_n] = *head;
            alias_target[node_n] = (int)i;
            *head = (int)node_n++;
        }
        for (size_t i = 0; i < alias_extras.n; i++) {
            bool fr; size_t at = lp_idmap_put(alias_by_id, &alias_extras.v[i].id, &fr);
            int *head = (int *)lp_idmap_at(alias_by_id, at);
            if (fr) *head = -1;
            alias_next[node_n] = *head;
            alias_target[node_n] = alias_extras.v[i].alias_idx;
            *head = (int)node_n++;
        }
        uint32_t ac_arr = lp_json_get(j, LP_JSON_ROOT, "alias_counts");
        uint32_t ac_n = lp_json_count(j, ac_arr);
        for (uint32_t i = 0; i < ac_n; i++) {
            uint32_t item = lp_json_item(j, ac_arr, i);
            const char *id_s = lp_json_get_str(j, item, "id", NULL);
            int64_t gcount = 0;
            if (!id_s || !api_valid_id(id_s) || !lp_json_get_i64(j, item, "games", &gcount)) continue;
            lp_id aid; lp_id_unhex(id_s, &aid);
            int64_t at = lp_idmap_find(alias_by_id, &aid);
            if (at >= 0) {
                for (int ni = *(const int *)lp_idmap_at(alias_by_id, (size_t)at); ni >= 0; ni = alias_next[ni])
                    fide.aliases.v[alias_target[ni]].games += (long)gcount;
            }
        }
        lp_idmap_free(alias_by_id);
        free(alias_next);
        free(alias_target);
        if (fide.aliases.n > 1) lp_sort(fide.aliases.v, fide.aliases.n, sizeof(FideAlias), lp_chess_alias_cmp);
    }
    lp_vec_free(&alias_extras);

    /* Load & replay ONLY the current page's replayable games (<= limit) for movetext synthesis. */
    uint32_t games_arr = lp_json_get(j, LP_JSON_ROOT, "games");
    uint32_t ng = lp_json_count(j, games_arr);
    int *page_slot = ng ? malloc(sizeof(int) * ng) : NULL;
    for (uint32_t i = 0; i < ng; i++) {
        page_slot[i] = -1;
        uint32_t gi = lp_json_item(j, games_arr, i);
        bool replays = false;
        const char *id_s = lp_json_get_str(j, gi, "id", NULL);
        if (id_s && api_valid_id(id_s) && lp_json_get_bool(j, gi, "replays", &replays) && replays) {
            lp_id rec; lp_id_unhex(id_s, &rec);
            page_slot[i] = (int)L.n;
            game_add(&L, &rec);
        }
    }
    Paths lines = { 0 };
    if (L.n > 0) {
        games_load_mode(pg, &L, 1);
        size_t *pidx = malloc(sizeof(size_t) * L.n);
        for (size_t i = 0; i < L.n; i++) pidx[i] = i;
        lp_chess_lines_read(pg, &L, pidx, L.n, &lines);
        free(pidx);
    }

    lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"name\":"); lp_chess_emit_str(&o, name);
    append_json_field(&o, j, LP_JSON_ROOT, "games_complete");
    lp_chess_emit_fide_profile_json(&o, &fide);
    append_json_field(&o, j, LP_JSON_ROOT, "overall");
    append_json_field(&o, j, LP_JSON_ROOT, "as_white");
    append_json_field(&o, j, LP_JSON_ROOT, "as_black");
    append_json_field(&o, j, LP_JSON_ROOT, "peak_rating");
    append_json_field(&o, j, LP_JSON_ROOT, "ratings");
    append_json_field(&o, j, LP_JSON_ROOT, "opponents_total");
    append_json_field(&o, j, LP_JSON_ROOT, "opponents");
    append_json_field(&o, j, LP_JSON_ROOT, "total");
    append_json_field(&o, j, LP_JSON_ROOT, "offset");
    lp_buf_cstr(&o, ",\"games\":[");
    static const char *const GAME_FIELDS[] = {
        "id", "line", "white", "black", "result", "date", "event", "eco", "as_white", "both_sides", "opponent", "outcome"
    };
    for (uint32_t i = 0; i < ng; i++) {
        uint32_t gi = lp_json_item(j, games_arr, i);
        if (i > 0) lp_buf_byte(&o, ',');
        lp_buf_byte(&o, '{');
        int first_f = 1;
        for (size_t fi = 0; fi < sizeof(GAME_FIELDS) / sizeof(GAME_FIELDS[0]); fi++) {
            uint32_t fv = lp_json_get(j, gi, GAME_FIELDS[fi]);
            if (fv == LP_JSON_NONE) continue;
            size_t fn = 0;
            const char *raw = lp_json_text(j, fv, &fn);
            if (!raw) continue;
            lp_buf_fmt(&o, "%s\"%s\":", first_f ? "" : ",", GAME_FIELDS[fi]);
            first_f = 0;
            lp_buf_put(&o, raw, fn);
        }
        lp_buf_cstr(&o, ",\"movetext\":");
        if (page_slot[i] >= 0) {
            const Game *g = &L.g[page_slot[i]];
            const char *res_str = lp_json_get_str(j, gi, "result", NULL);
            if (g->replays) {
                Replay r; lp_chess_game_replay(pg, &L, &lines, g, &r);
                if (r.complete) lp_chess_emit_movetext(&o, &r, res_str); else lp_buf_cstr(&o, "null");
                free(r.p);
            } else {
                lp_buf_cstr(&o, "null");
            }
        } else {
            lp_buf_cstr(&o, "null");
        }
        lp_buf_byte(&o, '}');
    }
    lp_buf_cstr(&o, "]}");
    api_reply_buf(c, 200, &o);

    free(page_slot);
    if (L.n > 0) lp_chess_paths_free(&lines);
    lp_json_free(j);
    PQclear(res);
    lp_chess_fide_profile_free(&fide);
    load_free(&L);
}

/* POST /v1/chess_games {witness, limit, offset} */
void on_chess_games(int c, const char *body){
    int limit=25,offset=0;
    if (!chess_page(c,body,&limit,&offset,NULL)) return;
    const char *witness=api_input_text(body,"witness");
    if (!witness) { api_http(c, 400, "{\"error\":\"witness: a source's witness, as its recipe names it\"}"); return; }
    if (!lp_chess_fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    char err[256];
    PGresult *q = lpm_read_try(pg, LP_SQL_WITNESS_TRUST_ID_ORDERED, NULL, err, sizeof err);
    if (!q) { unavailable(c); return; }
    lp_vec(lp_id) trunks = { 0 };
    { Reader *names = reader_new(pg);
      for (int r = 0; r < PQntuples(q); r++) {
          lp_id first[2]; const lp_id *w = col_id(q, r, 0);
          char *nm = reader_parts(names, w, first, 2) ? reader_text(names, &first[0], 0) : NULL;
          if (nm && !strcmp(nm, witness)) lp_push(&trunks, *w);
          free(nm);
      }
      reader_free(names); }
    PQclear(q);

    Load L = { 0 }; L.rd = reader_new(pg);
    walk_trunks_records(pg, trunks.v, trunks.n, &L);
    games_load(pg, &L);
    size_t *idx = ordered(&L); lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"witness\":"); lp_chess_emit_str(&o, witness);
    lp_buf_fmt(&o, ",\"total\":%zu,\"offset\":%d,\"games\":", L.n, offset);
    emit_page(&o, pg, &L, idx, offset, limit, 0);
    lp_buf_byte(&o, '}');
    api_reply_buf(c, 200, &o);
    free(idx); load_free(&L); lp_vec_free(&trunks);
}

const char *lp_chess_termination_label(int slot){
    static const char *const LABELS[10] = {
        "Checkmate", "Resignation", "Draw by agreement", "Stalemate",
        "Threefold repetition", "Insufficient material", "Fifty-move rule",
        "Time forfeit", "Tablebase", "Unterminated"
    };
    return (slot >= 0 && slot < 10) ? LABELS[slot] : NULL;
}
const char *lp_chess_speed_label(int slot){
    static const char *const LABELS[6] = {
        "UltraBullet", "Bullet", "Blitz", "Rapid", "Classical", "Correspondence"
    };
    return (slot >= 0 && slot < 6) ? LABELS[slot] : NULL;
}
int lp_chess_read_record_mask_slots(PGconn *pg, const lp_id *rec, int *term_out, int *speed_out, int *strength_out, uint32_t *game_flags_out){
    if (term_out) *term_out = -1;
    if (speed_out) *speed_out = -1;
    if (strength_out) *strength_out = -1;
    if (game_flags_out) *game_flags_out = 0;
    Args args = { 0 };
    arg_ids(&args, rec, 1);
    arg_i16(&args, 5);
    arg_i16(&args, 7);
    char err[128] = "";
    PGresult *q = lpm_read_try(pg, LP_SQL_CHESS_MASKS_TIER, &args, err, sizeof err);
    args_free(&args);
    if (!q) return 0;
    int ok = 0;
    if (PQresultStatus(q) == PGRES_TUPLES_OK && PQntuples(q) >= 1 && !PQgetisnull(q, 0, 1) && PQgetlength(q, 0, 1) == 32) {
        uint64_t words[4];
        memcpy(words, PQgetvalue(q, 0, 1), 32);
        uint64_t w2 = words[2];
        int term = (int)((w2 >> 4) & 0xFu) - 1;
        int spd  = (int)((w2 >> 8) & 0x7u) - 1;
        int str  = (int)((w2 >> 11) & 0x7u) - 1;
        uint32_t gf = (uint32_t)((w2 >> 14) & 0x3FFFFu);
        if (term_out) *term_out = term;
        if (speed_out) *speed_out = spd;
        if (strength_out) *strength_out = str;
        if (game_flags_out) *game_flags_out = gf;
        ok = 1;
    }
    PQclear(q);
    return ok;
}

static void emit_tag_kv(lp_buf *o, int *first, const char *name, const char *val){
    if (!val) return;
    lp_buf_fmt(o, "%s{\"name\":", *first ? "" : ",");
    *first = 0;
    lp_chess_emit_str(o, name);
    lp_buf_cstr(o, ",\"value\":");
    lp_chess_emit_str(o, val);
    lp_buf_byte(o, '}');
}
static void emit_tag_id(lp_buf *o, Reader *rd, int *first, const char *name, const lp_id *id, int has){
    if (!has) return;
    char *t = reader_text(rd, id, 0);
    if (t) emit_tag_kv(o, first, name, t);
    free(t);
}

/* POST /v1/chess_game {id} */
void on_chess_game(int c, const char *body){
    char hexin[64];
    if (!api_jstr(body, "id", hexin, sizeof hexin) || !api_valid_id(hexin)) { api_http(c, 400, "{\"error\":\"id: a record's ID\"}"); return; }
    if (!lp_chess_fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }
    lp_id id; lp_id_unhex(hexin, &id);
    { int nh = 0; Hold *h = paths_of(pg, &id, 1, &nh); holds_free(h, nh); if (!nh) { api_http(c, 404, "{\"error\":\"id: no record\"}"); return; } }

    Load L = { 0 }; L.rd = reader_new(pg);
    Game *g = game_add(&L, &id);
    games_load_mode(pg, &L, 2);
    g = &L.g[0];
    size_t one = 0; Paths lines; lp_chess_lines_read(pg, &L, &one, 1, &lines);
    Replay r = { 0 };
    if (g->replays) lp_chess_game_replay(pg, &L, &lines, g, &r);

    lp_buf o = { 0 }; char hex[33];
    api_hex_id(&g->rec, hex); lp_buf_fmt(&o, "{\"id\":\"%s\",\"line\":", hex);
    if (g->has_line) { api_hex_id(&g->line, hex); lp_buf_fmt(&o, "\"%s\"", hex); } else lp_buf_cstr(&o, "null");

    /* Synthesize standard PGN tags at the read edge from the occurrence's structured slots. */
    const char *result = lp_chess_result_str(g);
    char *dt = lp_chess_date_text(L.rd, g), *tc = lp_chess_tc_text(L.rd, g);
    int term_slot = -1, speed_slot = -1;
    lp_chess_read_record_mask_slots(pg, &g->rec, &term_slot, &speed_slot, NULL, NULL);
    const char *term_label = lp_chess_termination_label(term_slot);
    lp_buf_cstr(&o, ",\"tags\":[");
    int first_tag = 1;
    emit_tag_id(&o, L.rd, &first_tag, "Event", &g->event, g->has_event);
    emit_tag_id(&o, L.rd, &first_tag, "Site", &g->site, g->has_site);
    if (dt) emit_tag_kv(&o, &first_tag, "Date", dt);
    emit_tag_id(&o, L.rd, &first_tag, "Round", &g->round, g->has_round);
    emit_tag_id(&o, L.rd, &first_tag, "White", &g->seat[0].name, g->seat[0].has_name);
    emit_tag_id(&o, L.rd, &first_tag, "Black", &g->seat[1].name, g->seat[1].has_name);
    if (result) emit_tag_kv(&o, &first_tag, "Result", result);
    if (term_label) emit_tag_kv(&o, &first_tag, "Termination", term_label);
    emit_tag_id(&o, L.rd, &first_tag, "WhiteElo", &g->seat[0].elo, g->seat[0].has_elo);
    emit_tag_id(&o, L.rd, &first_tag, "BlackElo", &g->seat[1].elo, g->seat[1].has_elo);
    emit_tag_id(&o, L.rd, &first_tag, "WhiteFideId", &g->seat[0].fide_node, g->seat[0].has_fide);
    emit_tag_id(&o, L.rd, &first_tag, "BlackFideId", &g->seat[1].fide_node, g->seat[1].has_fide);
    emit_tag_id(&o, L.rd, &first_tag, "ECO", &g->eco, g->has_eco);
    if (tc) emit_tag_kv(&o, &first_tag, "TimeControl", tc);
    emit_tag_id(&o, L.rd, &first_tag, "Variant", &g->variant, g->has_variant);
    if (r.custom_start && *r.start) {
        emit_tag_kv(&o, &first_tag, "SetUp", "1");
        emit_tag_kv(&o, &first_tag, "FEN", r.start);
    } else if (!g->replays && g->has_counters) {
        emit_tag_kv(&o, &first_tag, "SetUp", "1");
        emit_tag_id(&o, L.rd, &first_tag, "FEN", &g->counters, 1);
    }
    lp_buf_byte(&o, ']');

    lp_chess_emit_opt_id(&o, L.rd, "white", &g->seat[0].name, g->seat[0].has_name);
    lp_chess_emit_opt_id(&o, L.rd, "black", &g->seat[1].name, g->seat[1].has_name);
    lp_buf_cstr(&o, ",\"result\":"); lp_chess_emit_str(&o, result);
    lp_buf_cstr(&o, ",\"date\":"); lp_chess_emit_str(&o, dt);
    lp_chess_emit_opt_id(&o, L.rd, "event", &g->event, g->has_event);
    lp_chess_emit_opt_id(&o, L.rd, "eco", &g->eco, g->has_eco);
    free(dt); free(tc);

    char **clock = calloc(r.n ? r.n : 1, sizeof(char *));
    if (r.complete) lp_chess_clocks_read(pg, L.rd, g, clock, r.n);
    lp_buf_cstr(&o, ",\"start_fen\":"); lp_chess_emit_str(&o, *r.start ? r.start : NULL);
    lp_buf_cstr(&o, ",\"movetext\":"); if (r.complete) lp_chess_emit_movetext(&o, &r, result); else lp_buf_cstr(&o, "null");
    lp_buf_fmt(&o, ",\"complete\":%s,\"plies\":[", r.complete ? "true" : "false");
    for (size_t i = 0; i < r.n; i++) {
        const Ply *p = &r.p[i]; api_hex_id(&p->position, hex);
        lp_buf_fmt(&o, "%s{\"ply\":%zu,\"san\":\"%s\",\"uci\":\"%s\",\"fen\":\"%s\",\"white_moved\":%s,\"position\":\"%s\",\"clock\":",
                   i ? "," : "", i + 1, p->san, p->uci, p->fen, p->white_moved ? "true" : "false", hex);
        lp_chess_emit_str(&o, clock[i]); lp_buf_byte(&o, '}');
        free(clock[i]);
    }
    lp_buf_cstr(&o, "]}");
    api_reply_buf(c, 200, &o);
    free(clock); free(r.p); lp_chess_paths_free(&lines); load_free(&L);
}
