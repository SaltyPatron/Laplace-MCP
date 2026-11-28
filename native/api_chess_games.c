/* Chess reads of recorded games (Sequence 27.2-27.3, Corpora: Games, Conflicts K2):
 *
 * A game occurrence G is line | [line, meta(, clocks, notes)] (or [meta, raw_movetext] when unreplayable):
 *   line    [P0, P1, ..., Pn] (P0 alone for n == 0 plies)
 *   meta    10 positional game-altitude slots: [seats, result, date, event, site, round, eco, tc, variant, counters]
 *   seats   [seat_0, seat_1] (0 = White, 1 = Black), each seat [name, elo|-] or [["FIDE", id], name, elo|-]
 *   clocks  [c_0, ..., c_{n-1}] integer deciseconds per ply ('-' where absent)
 * SAN, UCI, FEN, [%clk], and PGN headers are synthesized at this read edge from the canonical board trajectory and
 * positional occurrence slots; zero KVP tag pairs, raw FENs, or [%clk] strings exist in the database. */
#define _GNU_SOURCE
#include "api_internal.h"
#include "chess_rules.h"

#define SEARCH_CAP 20000
#define RECORD_BATCH 16384
#define WITNESS_SAMPLE 8
#define PAGE_MAX 200
#define PLIES_MAX 2048
#define WALK_DEPTH 12

typedef struct {
    lp_id fide_node, name, elo;
    uint8_t has_fide, has_name, has_elo;
} SeatInfo;

typedef struct {
    lp_id rec, line, meta, clocks, notes;
    uint8_t has_line, has_meta, has_clocks, has_notes, replays;
    SeatInfo seat[2];
    uint32_t res_cp;              /* '1', '0', '=', '*', or 0 when no meta */
    lp_id date, event, site, round, eco, tc, variant, counters;
    uint8_t has_date, has_event, has_site, has_round, has_eco, has_tc, has_variant, has_counters;
    int64_t order;
    int side;                     /* 0 White, 1 Black, -1 none */
} Game;

typedef struct { Game *g; size_t n, cap; Reader *rd; } Load;

static lp_id T_FIDE;
static lp_id T_FIDE_NAME, T_CHESSCOM_USER, T_LICHESS_USER;
static lp_id T_FIDE_FED, T_FIDE_STD, T_FIDE_RAPID, T_FIDE_BLITZ, T_BIRTH_YEAR;

static const char *const FIDE_TITLES[] = {
    "GM", "IM", "FM", "CM", "WGM", "WIM", "WFM", "WCM", "WH", "HGM", "AGM", "AIM", "AFM", "ACM"
};
static const char *const FIDE_SEXES[] = { "M", "F" };
static const char *const FIDE_FLAGS[] = { "i", "wi", "w" };
enum {
    N_FIDE_TITLES = (int)(sizeof(FIDE_TITLES) / sizeof(FIDE_TITLES[0])),
    N_FIDE_SEXES  = (int)(sizeof(FIDE_SEXES)  / sizeof(FIDE_SEXES[0])),
    N_FIDE_FLAGS  = (int)(sizeof(FIDE_FLAGS)  / sizeof(FIDE_FLAGS[0]))
};
static lp_id T_FIDE_TITLES[N_FIDE_TITLES];
static lp_id T_FIDE_SEXES[N_FIDE_SEXES];
static lp_id T_FIDE_FLAGS[N_FIDE_FLAGS];

static int fide_ready(void){
    static int done = 0;
    if (done) return 1;
    if (!TX) return 0;
    if (!lp_text_id(TX, "FIDE", 4, &T_FIDE)) return 0;
    if (!lp_text_id(TX, "FIDE registered player name", 27, &T_FIDE_NAME)) return 0;
    if (!lp_text_id(TX, "Chess.com username", 18, &T_CHESSCOM_USER)) return 0;
    if (!lp_text_id(TX, "Lichess username", 16, &T_LICHESS_USER)) return 0;
    if (!lp_text_id(TX, "FIDE federation code", 20, &T_FIDE_FED)) return 0;
    if (!lp_text_id(TX, "FIDE standard rating", 20, &T_FIDE_STD)) return 0;
    if (!lp_text_id(TX, "FIDE rapid rating", 17, &T_FIDE_RAPID)) return 0;
    if (!lp_text_id(TX, "FIDE blitz rating", 17, &T_FIDE_BLITZ)) return 0;
    if (!lp_text_id(TX, "birth year", 10, &T_BIRTH_YEAR)) return 0;
    for (int i = 0; i < N_FIDE_TITLES; i++)
        if (!lp_text_id(TX, FIDE_TITLES[i], strlen(FIDE_TITLES[i]), &T_FIDE_TITLES[i])) return 0;
    for (int i = 0; i < N_FIDE_SEXES; i++)
        if (!lp_text_id(TX, FIDE_SEXES[i], strlen(FIDE_SEXES[i]), &T_FIDE_SEXES[i])) return 0;
    for (int i = 0; i < N_FIDE_FLAGS; i++)
        if (!lp_text_id(TX, FIDE_FLAGS[i], strlen(FIDE_FLAGS[i]), &T_FIDE_FLAGS[i])) return 0;
    done = 1;
    return 1;
}
static int fide_title_index(const lp_id *id){
    for (int i = 0; i < N_FIDE_TITLES; i++) if (lp_id_eq(id, &T_FIDE_TITLES[i])) return i;
    return -1;
}
static const char *fide_sex_str(const lp_id *id){
    for (int i = 0; i < N_FIDE_SEXES; i++) if (lp_id_eq(id, &T_FIDE_SEXES[i])) return FIDE_SEXES[i];
    return NULL;
}
static const char *fide_flag_str(const lp_id *id){
    for (int i = 0; i < N_FIDE_FLAGS; i++) if (lp_id_eq(id, &T_FIDE_FLAGS[i])) return FIDE_FLAGS[i];
    return NULL;
}
static void unavailable(int c){ api_http(c, 503, "{\"error\":\"database\"}"); }
static int clamp_int(int v, int lo, int hi){ return v < lo ? lo : v > hi ? hi : v; }
static int is_cp(const lp_id *id){ return lp_tier0_codepoint(T0, id) >= 0; }
static int cp_is(const lp_id *id, uint32_t c){ return lp_tier0_codepoint(T0, id) == (int64_t)c; }

typedef struct { lp_id *id; uint32_t *said; size_t n; } Verts;
static Verts verts_of(const uint8_t *ewkb, size_t len){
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
static void verts_free(Verts *v){ free(v->id); free(v->said); memset(v, 0, sizeof *v); }

typedef struct { lp_idmap *at; Verts *v; size_t n; } Paths;
static void paths_init(Paths *p){ memset(p, 0, sizeof *p); p->at = lp_idmap_sized(sizeof(int)); }
static void paths_add_ids(PGconn *pg, const lp_id *ids, size_t n, Paths *p){
    if (!p->at) paths_init(p);
    if (!n) return;
    lp_vec(lp_id) fresh_ids = { 0 };
    lp_idmap *queued = lp_idmap_new();
    for (size_t i = 0; i < n; i++) {
        if (is_cp(&ids[i]) || lp_idmap_find(p->at, &ids[i]) >= 0) continue;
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
            p->v[p->n++] = verts_of(h[k].path, (size_t)h[k].path_len);
        }
    }
    holds_free(h, nh);
}
static void paths_read(PGconn *pg, const lp_id *ids, size_t n, Paths *p){ paths_init(p); paths_add_ids(pg, ids, n, p); }
static const Verts *path_at(const Paths *p, const lp_id *id){
    if (!p->at) return NULL;
    int64_t s = lp_idmap_find(p->at, id);
    return s < 0 ? NULL : &p->v[*(int *)lp_idmap_at(p->at, (size_t)s)];
}
static void paths_free(Paths *p){
    for (size_t i = 0; i < p->n; i++) verts_free(&p->v[i]);
    free(p->v);
    if (p->at) lp_idmap_free(p->at);
    memset(p, 0, sizeof *p);
}

static int parse_uint_str(const char *s, unsigned *out){
    if (!s || !*s || strlen(s) > 9) return 0;
    unsigned v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return 0;
        v = v * 10u + (unsigned)(*p - '0');
    }
    *out = v;
    return 1;
}
static int uint_from_reader(Reader *rd, const lp_id *id, unsigned *out){
    char *t = reader_text(rd, id, 32);
    int ok = parse_uint_str(t, out);
    free(t);
    return ok;
}

static int is_meta_verts(const Verts *v){
    if (!v || v->n != 10) return 0;
    int64_t r = lp_tier0_codepoint(T0, &v->id[1]);
    if (r != '1' && r != '0' && r != '=' && r != '*') return 0;
    return cp_is(&v->id[0], '-') || v->said[0] == LP_SAID_TUPLE;
}
static void decode_seat_verts(const Verts *sv, SeatInfo *out){
    memset(out, 0, sizeof *out);
    if (!sv || (sv->n != 2 && sv->n != 3)) return;
    size_t ni = sv->n == 3 ? 1 : 0, ei = sv->n == 3 ? 2 : 1;
    if (sv->n == 3) { out->fide_node = sv->id[0]; out->has_fide = 1; }
    out->name = sv->id[ni];
    out->has_name = !cp_is(&sv->id[ni], '-');
    if (!cp_is(&sv->id[ei], '-')) { out->elo = sv->id[ei]; out->has_elo = 1; }
}

/* Batch-hydrate Game structs (G -> meta -> seats -> seat_0/seat_1 -> composite date/tc/counters/fide).
 * mode 0: seat IDs only (unfiltered roster); mode 1: date/elo/variant for sorting & summaries; mode 2: full single-game tags. */
static void games_load_range(PGconn *pg, Load *L, size_t begin, size_t end, int mode){
    if (begin >= end) return;
    Paths p; paths_init(&p);
    lp_vec(lp_id) q = { 0 };
    for (size_t i = begin; i < end; i++) lp_push(&q, L->g[i].rec);
    paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    for (size_t i = begin; i < end; i++) {
        const Verts *v = path_at(&p, &L->g[i].rec);
        if (!v) continue;
        if (v->n >= 2 && v->said[0] == LP_SAID_TUPLE) lp_push(&q, v->id[0]);
        if (v->n >= 2 && v->said[1] == LP_SAID_TUPLE) lp_push(&q, v->id[1]);
    }
    paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    for (size_t i = begin; i < end; i++) {
        Game *g = &L->g[i];
        const Verts *v = path_at(&p, &g->rec);
        if (!v) { g->line = g->rec; g->has_line = 1; g->replays = 1; continue; }
        const Verts *m0 = v->n == 2 && v->said[0] == LP_SAID_TUPLE ? path_at(&p, &v->id[0]) : NULL;
        const Verts *m1 = v->n >= 2 && v->n <= 4 && v->said[1] == LP_SAID_TUPLE ? path_at(&p, &v->id[1]) : NULL;
        if (is_meta_verts(m0)) {
            g->meta = v->id[0]; g->has_meta = 1; g->replays = 0;
        } else if (is_meta_verts(m1)) {
            g->line = v->id[0]; g->has_line = 1; g->replays = 1;
            g->meta = v->id[1]; g->has_meta = 1;
            if (v->n >= 3 && !cp_is(&v->id[2], '-')) { g->clocks = v->id[2]; g->has_clocks = 1; }
            if (v->n >= 4 && !cp_is(&v->id[3], '-')) { g->notes = v->id[3]; g->has_notes = 1; }
        } else {
            g->line = g->rec; g->has_line = 1; g->replays = 1;
        }
        if (!g->has_meta) continue;
        const Verts *mv = is_meta_verts(m0) ? m0 : m1;
        if (!cp_is(&mv->id[0], '-')) lp_push(&q, mv->id[0]);
        if (mode >= 1 && !cp_is(&mv->id[2], '-') && mv->said[2] == LP_SAID_TUPLE) lp_push(&q, mv->id[2]);
        if (mode >= 2 && !cp_is(&mv->id[7], '-') && mv->said[7] == LP_SAID_TUPLE) lp_push(&q, mv->id[7]);
        if (mode >= 2 && !cp_is(&mv->id[9], '-') && mv->said[9] == LP_SAID_TUPLE) lp_push(&q, mv->id[9]);
    }
    paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    for (size_t i = begin; i < end; i++) {
        Game *g = &L->g[i];
        if (!g->has_meta) continue;
        const Verts *mv = path_at(&p, &g->meta);
        if (!mv || mv->n != 10) continue;
        const Verts *sv = !cp_is(&mv->id[0], '-') ? path_at(&p, &mv->id[0]) : NULL;
        if (sv && sv->n == 2) { lp_push(&q, sv->id[0]); lp_push(&q, sv->id[1]); }
    }
    paths_add_ids(pg, q.v, q.n, &p); q.n = 0;

    if (mode >= 2) {
        for (size_t i = begin; i < end; i++) {
            Game *g = &L->g[i];
            if (!g->has_meta) continue;
            const Verts *mv = path_at(&p, &g->meta);
            if (!mv || mv->n != 10) continue;
            const Verts *sv = !cp_is(&mv->id[0], '-') ? path_at(&p, &mv->id[0]) : NULL;
            if (sv && sv->n == 2) {
                for (int s = 0; s < 2; s++) {
                    const Verts *seat = path_at(&p, &sv->id[s]);
                    if (seat && seat->n == 3) lp_push(&q, seat->id[0]);
                }
            }
        }
        paths_add_ids(pg, q.v, q.n, &p); q.n = 0;
    }

    lp_idmap *texts = mode >= 1 ? lp_idmap_new() : NULL;
    for (size_t i = begin; i < end; i++) {
        Game *g = &L->g[i];
        if (!g->has_meta) continue;
        const Verts *mv = path_at(&p, &g->meta);
        if (!mv || mv->n != 10) continue;
        int64_t rcp = lp_tier0_codepoint(T0, &mv->id[1]);
        g->res_cp = rcp > 0 ? (uint32_t)rcp : '*';
        const Verts *sv = !cp_is(&mv->id[0], '-') ? path_at(&p, &mv->id[0]) : NULL;
        if (sv && sv->n == 2) {
            for (int s = 0; s < 2; s++) {
                decode_seat_verts(path_at(&p, &sv->id[s]), &g->seat[s]);
                if (mode >= 2 && g->seat[s].has_name) lp_idmap_put(texts, &g->seat[s].name, NULL);
                if (mode >= 1 && g->seat[s].has_elo) lp_idmap_put(texts, &g->seat[s].elo, NULL);
                if (mode >= 2 && g->seat[s].has_fide) {
                    const Verts *fv = path_at(&p, &g->seat[s].fide_node);
                    if (fv && fv->n == 2) { g->seat[s].fide_node = fv->id[1]; lp_idmap_put(texts, &fv->id[1], NULL); }
                    else g->seat[s].has_fide = 0;
                }
            }
        }
        if (mode == 0) continue;
        if (!cp_is(&mv->id[2], '-')) {
            g->date = mv->id[2]; g->has_date = 1;
            const Verts *dv = mv->said[2] == LP_SAID_TUPLE ? path_at(&p, &mv->id[2]) : NULL;
            if (dv && dv->n == 3) { for (int k = 0; k < 3; k++) lp_idmap_put(texts, &dv->id[k], NULL); }
            else lp_idmap_put(texts, &mv->id[2], NULL);
        }
        if (!cp_is(&mv->id[3], '-')) { g->event = mv->id[3]; g->has_event = 1; if (mode >= 2) lp_idmap_put(texts, &g->event, NULL); }
        if (!cp_is(&mv->id[4], '-')) { g->site = mv->id[4]; g->has_site = 1; if (mode >= 2) lp_idmap_put(texts, &g->site, NULL); }
        if (!cp_is(&mv->id[5], '-')) { g->round = mv->id[5]; g->has_round = 1; if (mode >= 2) lp_idmap_put(texts, &g->round, NULL); }
        if (!cp_is(&mv->id[6], '-')) { g->eco = mv->id[6]; g->has_eco = 1; if (mode >= 2) lp_idmap_put(texts, &g->eco, NULL); }
        if (!cp_is(&mv->id[7], '-')) {
            g->tc = mv->id[7]; g->has_tc = 1;
            if (mode >= 2) {
                const Verts *tv = mv->said[7] == LP_SAID_TUPLE ? path_at(&p, &mv->id[7]) : NULL;
                if (tv && tv->n == 2) { lp_idmap_put(texts, &tv->id[0], NULL); lp_idmap_put(texts, &tv->id[1], NULL); }
                else lp_idmap_put(texts, &mv->id[7], NULL);
            }
        }
        if (!cp_is(&mv->id[8], '-')) { g->variant = mv->id[8]; g->has_variant = 1; lp_idmap_put(texts, &g->variant, NULL); }
        if (!cp_is(&mv->id[9], '-')) {
            g->counters = mv->id[9]; g->has_counters = 1;
            const Verts *cv = mv->said[9] == LP_SAID_TUPLE ? path_at(&p, &mv->id[9]) : NULL;
            if (cv && cv->n == 2) { lp_idmap_put(texts, &cv->id[0], NULL); lp_idmap_put(texts, &cv->id[1], NULL); }
            else lp_idmap_put(texts, &mv->id[9], NULL);
        }
    }
    if (texts) {
        if (lp_idmap_count(texts)) reader_prefetch(L->rd, lp_idmap_keys(texts), lp_idmap_count(texts), 512);
        lp_idmap_free(texts);
    }
    paths_free(&p);
    lp_vec_free(&q);
}
static void games_load_mode(PGconn *pg, Load *L, int mode){
    for (size_t begin = 0; begin < L->n; begin += RECORD_BATCH) {
        size_t end = begin + RECORD_BATCH < L->n ? begin + RECORD_BATCH : L->n;
        games_load_range(pg, L, begin, end, mode);
    }
}
static void games_load(PGconn *pg, Load *L){ games_load_mode(pg, L, 1); }

static const char *result_str(const Game *g){
    if (!g->has_meta) return NULL;
    if (g->res_cp == '1') return "1-0";
    if (g->res_cp == '0') return "0-1";
    if (g->res_cp == '=') return "1/2-1/2";
    return "*";
}
static char *date_text(Reader *rd, const Game *g){
    if (!g->has_date) return NULL;
    lp_id parts[4];
    size_t n = reader_parts(rd, &g->date, parts, 4);
    if (n == 3) {
        unsigned y = 0, m = 0, d = 0;
        if (uint_from_reader(rd, &parts[0], &y) && uint_from_reader(rd, &parts[1], &m) && uint_from_reader(rd, &parts[2], &d)) {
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
static char *tc_text(Reader *rd, const Game *g){
    if (!g->has_tc) return NULL;
    lp_id parts[3];
    size_t n = reader_parts(rd, &g->tc, parts, 3);
    if (n == 2) {
        unsigned base = 0, inc = 0;
        if (uint_from_reader(rd, &parts[0], &base) && uint_from_reader(rd, &parts[1], &inc)) {
            char *out = malloc(32);
            snprintf(out, 32, "%u+%u", base, inc);
            return out;
        }
    }
    return reader_text(rd, &g->tc, 64);
}
static void emit_str(lp_buf *o, const char *s){ lp_json_cstr(o, s); }
static void emit_opt_id(lp_buf *o, Reader *rd, const char *key, const lp_id *id, int has){
    char *t = has ? reader_text(rd, id, 512) : NULL;
    lp_buf_fmt(o, ",\"%s\":", key);
    emit_str(o, t);
    free(t);
}

/* ---- board position decoding and trajectory replay ---- */
typedef struct { char san[16], uci[8], fen[LP_CHESS_FEN + 24]; lp_id position; int white_moved; } Ply;
typedef struct { Ply *p; size_t n; char start[LP_CHESS_FEN + 24]; int complete, custom_start; } Replay;

static void uci_of(const Bd *b, const Mv *m, int c960, char *out){
    int to = m->to;
    if (m->drop) { snprintf(out, 8, "%c@%c%c", "?PNBRQK"[m->drop], 'a' + (m->to & 7), '1' + (m->to >> 3)); return; }
    if (m->castle && !c960) to = (m->to & 7) > (m->from & 7) ? (m->from & ~7) + 6 : (m->from & ~7) + 2;
    char *o = out;
    *o++ = (char)('a' + (m->from & 7)); *o++ = (char)('1' + (m->from >> 3));
    *o++ = (char)('a' + (to & 7));     *o++ = (char)('1' + (to >> 3));
    if (m->promo) *o++ = ".pnbrqk"[m->promo];
    *o = 0;
    (void)b;
}
static void fen_full(const Bd *b, int half, int full, char *out){
    size_t n = lp_chess_fen_of(b, out);
    snprintf(out + n, LP_CHESS_FEN + 24 - n, " %d %d", half, full);
}

/* Decode non-standard start board P0 directly from its canonical [board, side, castling, ep, ...] DAG node.
 * NOTE: paths_add_ids reallocates p->v, so copy IDs out before adding new paths and re-resolve Verts* afterward. */
static int decode_position_db(PGconn *pg, Reader *rd, const lp_id *pos_id, const LpChessLaw *law, Bd *b){
    Paths p; paths_init(&p);
    paths_add_ids(pg, pos_id, 1, &p);
    const Verts *k = path_at(&p, pos_id);
    if (!k || k->n < 4 || k->n > 7) { paths_free(&p); return 0; }
    int64_t side = lp_tier0_codepoint(T0, &k->id[1]);
    if (side != 'w' && side != 'b') { paths_free(&p); return 0; }
    size_t k_n = k->n;
    lp_id k_ids[7]; memcpy(k_ids, k->id, sizeof(lp_id) * k_n);
    lp_id lvl1[3] = { k_ids[0], k_ids[2], k_ids[3] };
    paths_add_ids(pg, lvl1, 3, &p);
    const Verts *ps = path_at(&p, &k_ids[0]);
    if (!ps || ps->n < 2) { paths_free(&p); return 0; }
    size_t ps_n = ps->n;
    lp_id *ps_ids = malloc(sizeof(lp_id) * ps_n);
    if (!ps_ids) { paths_free(&p); return 0; }
    memcpy(ps_ids, ps->id, sizeof(lp_id) * ps_n);
    paths_add_ids(pg, ps_ids, ps_n, &p);
    lp_vec(lp_id) sqs = { 0 };
    for (size_t i = 0; i < ps_n; i++) {
        const Verts *two = path_at(&p, &ps_ids[i]);
        if (!two || two->n != 2) { lp_vec_free(&sqs); free(ps_ids); paths_free(&p); return 0; }
        lp_push(&sqs, two->id[1]);
    }
    paths_add_ids(pg, sqs.v, sqs.n, &p);
    lp_vec_free(&sqs);

    const Verts *cm = path_at(&p, &k_ids[2]), *epv = path_at(&p, &k_ids[3]);
    if (!cm || cm->n != 2) { free(ps_ids); paths_free(&p); return 0; }

    memset(b, 0, sizeof *b);
    b->side = side == 'b';
    b->ep = -1;
    b->law = law;
    b->c960 = (uint8_t)(law && law->c960);
    for (size_t i = 0; i < ps_n; i++) {
        const Verts *two = path_at(&p, &ps_ids[i]);
        const Verts *sq = two ? path_at(&p, &two->id[1]) : NULL;
        if (!two || !sq || sq->n != 2) { free(ps_ids); paths_free(&p); return 0; }
        int64_t pc = lp_tier0_codepoint(T0, &two->id[0]);
        int64_t fch = lp_tier0_codepoint(T0, &sq->id[0]), rch = lp_tier0_codepoint(T0, &sq->id[1]);
        const char *w = pc > 0 && pc < 128 && pc != '.' ? strchr(PIECES, toupper((int)pc)) : NULL;
        if (!w || fch < 'a' || fch > 'h' || rch < '1' || rch > '8') { free(ps_ids); paths_free(&p); return 0; }
        b->sq[(rch - '1') * 8 + (fch - 'a')] = (int8_t)((w - PIECES) * (isupper((int)pc) ? 1 : -1));
    }
    free(ps_ids);
    for (int c = 0; c < 2; c++) {
        unsigned m = 0;
        if (!uint_from_reader(rd, &cm->id[c], &m)) { paths_free(&p); return 0; }
        int ks = king_sq(b, c);
        for (int f = 0; f < 8; f++) if ((m & (0x80u >> f)) && !(ks >= 0 && (ks & 7) == f)) b->rights[c] |= (uint8_t)(1u << f);
    }
    if (epv && epv->n == 2) {
        int64_t ef = lp_tier0_codepoint(T0, &epv->id[0]), er = lp_tier0_codepoint(T0, &epv->id[1]);
        if (ef >= 'a' && ef <= 'h' && er >= '1' && er <= '8') b->ep = (int8_t)((ef - 'a') + 8 * (er - '1'));
    }
    for (size_t i = 4; i < k_n; i++) {
        char *xt = reader_text(rd, &k_ids[i], 128);
        if (!xt || !*xt) { free(xt); paths_free(&p); return 0; }
        size_t xl = strlen(xt);
        if (xt[0] == '+') {
            unsigned wc = 0, bc = 0;
            if (sscanf(xt, "+%u+%u", &wc, &bc) != 2 || wc >= 256 || bc >= 256) { free(xt); paths_free(&p); return 0; }
            b->checks[0] = (uint8_t)wc; b->checks[1] = (uint8_t)bc;
        } else if (strspn(xt, "QRBNPqrbnp") == xl) {
            for (size_t j = 0; j < xl; j++) {
                int kind = (int)(strchr(PIECES, toupper((unsigned char)xt[j])) - PIECES);
                b->hand[islower((unsigned char)xt[j]) ? 1 : 0][kind]++;
            }
        } else {
            if (xl % 2) { free(xt); paths_free(&p); return 0; }
            for (size_t j = 0; j < xl; j += 2) {
                if (xt[j] < 'a' || xt[j] > 'h' || xt[j + 1] < '1' || xt[j + 1] > '8') { free(xt); paths_free(&p); return 0; }
                b->promoted |= (uint64_t)1 << ((xt[j] - 'a') + 8 * (xt[j + 1] - '1'));
            }
        }
        free(xt);
    }
    paths_free(&p);
    return 1;
}

/* Distinguish a multi-position line [P0, P1, ..., Pn] from a 0-ply single position P0 = [board, 'w'|'b', castling, ep]. */
static const Verts *line_verts(const Paths *p, const Game *g){
    const Verts *v = path_at(p, &g->line);
    if (!v || v->n < 2) return NULL;
    for (size_t i = 0; i < v->n; i++) if (v->said[i] != 0 || is_cp(&v->id[i])) return NULL;
    return v;
}

static void game_replay(PGconn *pg, const Load *L, const Paths *lines, const Game *g, Replay *r){
    memset(r, 0, sizeof *r);
    if (!g->has_line) return;
    char *variant = g->has_variant ? reader_text(L->rd, &g->variant, 64) : NULL;
    const LpChessLaw *law = lp_chess_law_named(variant, variant ? strlen(variant) : 0);
    free(variant);
    if (!law) return;

    const Verts *lv = line_verts(lines, g);
    const lp_id *P0 = lv ? &lv->id[0] : &g->line;
    Bd b, std_b;
    board_law_start(&std_b, law);
    lp_id std_id;
    id_position(&std_b, &std_id);

    int half = 0, full = 1;
    if (g->has_counters && g->replays) {
        lp_id cp[3];
        if (reader_parts(L->rd, &g->counters, cp, 3) == 2) {
            unsigned hv = 0, fv = 1;
            if (uint_from_reader(L->rd, &cp[0], &hv)) half = (int)hv;
            if (uint_from_reader(L->rd, &cp[1], &fv) && fv >= 1) full = (int)fv;
        }
    }

    if (lp_id_eq(&std_id, P0)) {
        b = std_b;
        r->custom_start = (half != 0 || full != 1);
    } else {
        if (!decode_position_db(pg, L->rd, P0, law, &b)) return;
        r->custom_start = 1;
    }

    int c960 = law->c960;
    fen_full(&b, half, full, r->start);
    size_t moves = lv ? lv->n - 1 : 0;
    r->p = calloc(moves ? moves : 1, sizeof(Ply));
    for (size_t i = 0; i < moves && i < PLIES_MAX; i++) {
        const lp_id *next = &lv->id[i + 1];
        Mv all[LP_CHESS_MOVES]; int na = 0;
        int k = lp_chess_find_transition(&b, next, all, &na);
        if (k < 0) return;
        Ply *p = &r->p[r->n];
        p->white_moved = !b.side;
        san_of(&b, &all[k], all, na, 1, p->san);
        uci_of(&b, &all[k], c960, p->uci);
        int zero = !all[k].castle && !all[k].drop && (b.sq[all[k].to] || all[k].ep || abs(b.sq[all[k].from]) == PAWN);
        make(&b, &all[k]);
        half = zero ? 0 : half + 1;
        if (!b.side) full++;
        fen_full(&b, half, full, p->fen);
        p->position = *next;
        r->n++;
    }
    r->complete = (r->n == moves);
}

static void emit_movetext(lp_buf *o, const Replay *r, const char *result){
    lp_buf s = { 0 };
    int full = 1, black_first = 0;
    { const char *f = r->start; for (int k = 0; k < 5 && f; k++) { f = strchr(f, ' '); if (f) f++; } if (f) full = atoi(f); if (full < 1) full = 1;
      const char *side = strchr(r->start, ' '); black_first = side && side[1] == 'b'; }
    for (size_t i = 0; i < r->n; i++) {
        if (r->p[i].white_moved) lp_buf_fmt(&s, "%s%d. ", i ? " " : "", full);
        else if (i == 0 && black_first) lp_buf_fmt(&s, "%d... ", full);
        else lp_buf_byte(&s, ' ');
        lp_buf_cstr(&s, r->p[i].san);
        if (!r->p[i].white_moved) full++;
    }
    if (result && *result) lp_buf_fmt(&s, "%s%s", s.n ? " " : "", result);
    lp_buf_byte(&s, 0);
    emit_str(o, (const char *)s.b);
    lp_buf_free(&s);
}

static void lines_read(PGconn *pg, const Load *L, const size_t *page, size_t n, Paths *p){
    lp_vec(lp_id) want = { 0 };
    for (size_t i = 0; i < n; i++) if (L->g[page[i]].has_line) lp_push(&want, L->g[page[i]].line);
    paths_read(pg, want.v, want.n, p);
    lp_vec_free(&want);
}

/* Format integer deciseconds from G's clocks vector back to PGN [%clk H:MM:SS(.d)] strings. */
static char *format_ds_clock(unsigned ds){
    unsigned secs = ds / 10u, tenths = ds % 10u;
    unsigned h = secs / 3600u, m = (secs % 3600u) / 60u, s = secs % 60u;
    char *out = malloc(32);
    if (tenths) snprintf(out, 32, "%u:%02u:%02u.%u", h, m, s, tenths);
    else snprintf(out, 32, "%u:%02u:%02u", h, m, s);
    return out;
}
static void clocks_read(PGconn *pg, Reader *rd, const Game *g, char **out, size_t nply){
    if (!g->has_clocks || !nply) return;
    if (nply == 1) {
        unsigned ds = 0;
        if (!cp_is(&g->clocks, '-') && uint_from_reader(rd, &g->clocks, &ds)) out[0] = format_ds_clock(ds);
        return;
    }
    Paths cp; paths_read(pg, &g->clocks, 1, &cp);
    const Verts *cv = path_at(&cp, &g->clocks);
    if (cv && cv->n == nply) {
        lp_idmap *want = lp_idmap_new();
        for (size_t i = 0; i < nply; i++) if (!cp_is(&cv->id[i], '-')) lp_idmap_put(want, &cv->id[i], NULL);
        if (lp_idmap_count(want)) reader_prefetch(rd, lp_idmap_keys(want), lp_idmap_count(want), 32);
        lp_idmap_free(want);
        for (size_t i = 0; i < nply; i++) {
            unsigned ds = 0;
            if (!cp_is(&cv->id[i], '-') && uint_from_reader(rd, &cv->id[i], &ds)) out[i] = format_ds_clock(ds);
        }
    }
    paths_free(&cp);
}

static void emit_row(lp_buf *o, PGconn *pg, const Load *L, const Paths *lines, const Game *g, int player){
    char hex[33]; api_hex_id(&g->rec, hex); lp_buf_fmt(o, "{\"id\":\"%s\",\"line\":", hex);
    if (g->has_line) { api_hex_id(&g->line, hex); lp_buf_fmt(o, "\"%s\"", hex); } else lp_buf_cstr(o, "null");
    emit_opt_id(o, L->rd, "white", &g->seat[0].name, g->seat[0].has_name);
    emit_opt_id(o, L->rd, "black", &g->seat[1].name, g->seat[1].has_name);
    const char *result = result_str(g);
    lp_buf_cstr(o, ",\"result\":"); emit_str(o, result);
    char *dt = date_text(L->rd, g); lp_buf_cstr(o, ",\"date\":"); emit_str(o, dt); free(dt);
    emit_opt_id(o, L->rd, "event", &g->event, g->has_event);
    emit_opt_id(o, L->rd, "eco", &g->eco, g->has_eco);
    if (player) {
        int w = g->side == 0;
        const SeatInfo *opp = &g->seat[w ? 1 : 0];
        char *opp_name = opp->has_name ? reader_text(L->rd, &opp->name, 512) : NULL;
        lp_buf_fmt(o, ",\"as_white\":%s,\"opponent\":", w ? "true" : "false"); emit_str(o, opp_name); free(opp_name);
        int outcome = -1;
        if (g->res_cp == '=') outcome = 1;
        else if (g->res_cp == '1') outcome = w ? 2 : 0;
        else if (g->res_cp == '0') outcome = w ? 0 : 2;
        if (outcome >= 0) lp_buf_fmt(o, ",\"outcome\":%d", outcome); else lp_buf_cstr(o, ",\"outcome\":null");
    }
    lp_buf_cstr(o, ",\"movetext\":");
    if (g->replays) {
        Replay r; game_replay(pg, L, lines, g, &r);
        if (r.complete) emit_movetext(o, &r, result); else lp_buf_cstr(o, "null");
        free(r.p);
    } else lp_buf_cstr(o, "null");
    lp_buf_byte(o, '}');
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
    for (size_t i = 0; i < L->n; i++) { idx[i] = i; date[i] = date_text(L->rd, &L->g[i]); }
    SORT_L = L; SORT_DATE = date; qsort(idx, L->n, sizeof(size_t), newest_first);
    for (size_t i = 0; i < L->n; i++) free(date[i]);
    free(date);
    return idx;
}
static void load_free(Load *L){ free(L->g); if (L->rd) reader_free(L->rd); memset(L, 0, sizeof *L); }
static Game *game_add(Load *L, const lp_id *rec){
    if (L->n == L->cap) { L->cap = L->cap ? L->cap * 2 : 256; L->g = realloc(L->g, sizeof(Game) * L->cap); }
    Game *g = &L->g[L->n++]; memset(g, 0, sizeof *g); g->rec = *rec; g->side = -1; return g;
}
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
    Paths lines; lines_read(pg, L, idx + from, to - from, &lines);
    lp_buf_byte(o, '[');
    for (size_t i = from; i < to; i++) { if (i > from) lp_buf_byte(o, ','); emit_row(o, pg, L, &lines, &L->g[idx[i]], player); }
    lp_buf_byte(o, ']');
    paths_free(&lines);
}

/* Per-part observation holders through laplace_holders: cap < 0 returns complete sets without hub eviction;
 * mask_bit >= 0 filters to physicality rows carrying that mask bit (e.g., LP_KIND_TUPLE). */
static Hold *holds_obs(PGconn *pg, const lp_id *keys, int nkeys, int64_t cap, int16_t mask_bit, int16_t endpoint, int *hub, int *nout){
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
        arg_ids(&args, NULL, 0);
        arg_bool(&args, true);
        arg_i16(&args, (int16_t)-1);
        arg_i64(&args, cap);
        arg_i16(&args, (int16_t)2);
        if (mask_bit >= 0) arg_i16_array(&args, &mask_bit, 1); else arg_null(&args);
        arg_i16(&args, endpoint);
        PGresult *rows = db_call(pg, LP_SQL_HOLDERS, &args);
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
                .claim = (uint8_t)claim,
                .path_len = PQgetlength(rows, row, 2),
            };
            hold.path = malloc((size_t)(hold.path_len ? hold.path_len : 1));
            memcpy(hold.path, PQgetvalue(rows, row, 2), (size_t)hold.path_len);
            lp_push(&out, hold);
        }
        PQclear(rows);
    }
    args_free(&args);
    if (out.n > 1) qsort(out.v, out.n, sizeof(Hold), hold_order);
    *nout = (int)out.n;
    return out.v;
}

/* Per-part claim holders through laplace_holders(_with_standings): kinds=1 selects LP_KIND_CLAIM rows;
 * required (optional, 1 ID) intersects in GIN when endpoint==0; endpoint=1 first vertex, 2 last, 0 any. */
static Hold *holds_claims_req(PGconn *pg, const lp_id *keys, int nkeys, const lp_id *required, int64_t cap,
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
    if (out.n > 1) qsort(out.v, out.n, sizeof(Hold), hold_order);
    *nout = (int)out.n;
    return out.v;
}

/* Upward GIN walk: candidate seat IDs -> seats = [seat_0, seat_1] -> meta (10 slots, endpoint=1) -> game G. */
typedef struct { lp_id rec; int owner; int side; } SeatGameHit;
typedef lp_vec(SeatGameHit) SeatGameHits;
static void games_from_seats(PGconn *pg, const lp_id *seat_ids, const int *seat_owner, size_t nseats, SeatGameHits *out, uint8_t *owner_capped){
    if (!nseats) return;
    lp_vec(lp_id) pairs = { 0 }; lp_vec(int) pair_owner = { 0 }; lp_vec(int) pair_side = { 0 };
    { int nh = 0, *hub = calloc(nseats * 2, sizeof(int));
      Hold *h = holds_obs(pg, seat_ids, (int)nseats, -1, (int16_t)LP_KIND_TUPLE, 0, hub, &nh);
      for (size_t i = 0; i < nseats; i++) if (owner_capped && hub[2 * i + 1]) owner_capped[seat_owner[i]] = 1;
      for (int k = 0; k < nh; k++) {
          if (h[k].src < 0 || (size_t)h[k].src >= nseats || h[k].claim) continue;
          Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
          if (v.n == 2 && v.said[0] == LP_SAID_TUPLE && v.said[1] == LP_SAID_TUPLE) {
              for (int s = 0; s < 2; s++) if (lp_id_eq(&v.id[s], &seat_ids[h[k].src])) {
                  lp_push(&pairs, h[k].entity);
                  lp_push(&pair_owner, seat_owner[h[k].src]);
                  lp_push(&pair_side, s);
              }
          }
          verts_free(&v);
      }
      holds_free(h, nh); free(hub); }
    if (!pairs.n) { lp_vec_free(&pairs); lp_vec_free(&pair_owner); lp_vec_free(&pair_side); return; }

    /* Deduplicate seats IDs and link each unique u_pair to all matching pairs indices in O(1). */
    lp_vec(lp_id) u_pairs = { 0 }; lp_vec(int) pair_head = { 0 };
    int *pair_next = malloc(sizeof(int) * pairs.n);
    lp_idmap *pair_idx = lp_idmap_sized(sizeof(int));
    for (size_t i = 0; i < pairs.n; i++) {
        bool fr; size_t at = lp_idmap_put(pair_idx, &pairs.v[i], &fr);
        int u;
        if (fr) {
            u = (int)u_pairs.n;
            *(int *)lp_idmap_at(pair_idx, at) = u;
            lp_push(&u_pairs, pairs.v[i]);
            lp_push(&pair_head, -1);
        } else {
            u = *(int *)lp_idmap_at(pair_idx, at);
        }
        pair_next[i] = pair_head.v[u];
        pair_head.v[u] = (int)i;
    }

    lp_vec(lp_id) metas = { 0 }; lp_vec(int) meta_u = { 0 };
    { int nh = 0, *hub = calloc(u_pairs.n * 2, sizeof(int));
      Hold *h = holds_obs(pg, u_pairs.v, (int)u_pairs.n, -1, (int16_t)LP_KIND_TUPLE, 1, hub, &nh);
      if (owner_capped) {
          for (size_t u = 0; u < u_pairs.n; u++) if (hub[2 * u + 1]) {
              for (int pi = pair_head.v[u]; pi >= 0; pi = pair_next[pi]) owner_capped[pair_owner.v[pi]] = 1;
          }
      }
      for (int k = 0; k < nh; k++) {
          if (h[k].src < 0 || (size_t)h[k].src >= u_pairs.n || h[k].claim) continue;
          Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
          if (is_meta_verts(&v) && lp_id_eq(&v.id[0], &u_pairs.v[h[k].src])) {
              lp_push(&metas, h[k].entity);
              lp_push(&meta_u, h[k].src);
          }
          verts_free(&v);
      }
      holds_free(h, nh); free(hub); }

    lp_vec(lp_id) u_metas = { 0 }; lp_vec(int) meta_head = { 0 };
    int *meta_next = metas.n ? malloc(sizeof(int) * metas.n) : NULL;
    lp_idmap *meta_idx = lp_idmap_sized(sizeof(int));
    for (size_t i = 0; i < metas.n; i++) {
        bool fr; size_t at = lp_idmap_put(meta_idx, &metas.v[i], &fr);
        int um;
        if (fr) {
            um = (int)u_metas.n;
            *(int *)lp_idmap_at(meta_idx, at) = um;
            lp_push(&u_metas, metas.v[i]);
            lp_push(&meta_head, -1);
        } else {
            um = *(int *)lp_idmap_at(meta_idx, at);
        }
        meta_next[i] = meta_head.v[um];
        meta_head.v[um] = (int)i;
    }

    if (u_metas.n) {
        int nh = 0, *hub = calloc(u_metas.n * 2, sizeof(int));
        Hold *h = holds_obs(pg, u_metas.v, (int)u_metas.n, -1, -1, 0, hub, &nh);
        /* O(1) linked-list fanout: u_meta -> metas indices -> u_pair -> pairs indices. */
        for (int k = 0; k < nh; k++) {
            if (h[k].src < 0 || (size_t)h[k].src >= u_metas.n || h[k].claim) continue;
            Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
            int valid_g = (v.n >= 2 && v.n <= 4 && v.said[1] == LP_SAID_TUPLE && lp_id_eq(&v.id[1], &u_metas.v[h[k].src]))
                       || (v.n == 2 && v.said[0] == LP_SAID_TUPLE && lp_id_eq(&v.id[0], &u_metas.v[h[k].src]));
            verts_free(&v);
            if (!valid_g) continue;
            for (int mi = meta_head.v[h[k].src]; mi >= 0; mi = meta_next[mi]) {
                int up = meta_u.v[mi];
                for (int pi = pair_head.v[up]; pi >= 0; pi = pair_next[pi]) {
                    lp_push(out, ((SeatGameHit){ h[k].entity, pair_owner.v[pi], pair_side.v[pi] }));
                }
            }
        }
        if (owner_capped) {
            for (size_t um = 0; um < u_metas.n; um++) if (hub[2 * um + 1]) {
                for (int mi = meta_head.v[um]; mi >= 0; mi = meta_next[mi]) {
                    int up = meta_u.v[mi];
                    for (int pi = pair_head.v[up]; pi >= 0; pi = pair_next[pi]) owner_capped[pair_owner.v[pi]] = 1;
                }
            }
        }
        holds_free(h, nh); free(hub);
    }

    free(meta_next); lp_vec_free(&meta_head); lp_idmap_free(meta_idx); lp_vec_free(&u_metas); lp_vec_free(&metas); lp_vec_free(&meta_u);
    free(pair_next); lp_vec_free(&pair_head); lp_idmap_free(pair_idx); lp_vec_free(&u_pairs);
    lp_vec_free(&pairs); lp_vec_free(&pair_owner); lp_vec_free(&pair_side);
}

/* Stream-walk trunks down to record entities [rec, claims...] or rec in bounded batches with zero record cap. */
typedef void (*RecordBatchFn)(PGconn *pg, const lp_id *recs, size_t n, int64_t order_base, void *ctx);
static void flush_record_batch(PGconn *pg, Ids *held_batch, lp_idmap *rec_once, int64_t *order, RecordBatchFn fn, void *ctx){
    if (!held_batch->n) return;
    Paths hp; paths_read(pg, held_batch->v, held_batch->n, &hp);
    Ids unwrapped = { 0 };
    for (size_t i = 0; i < held_batch->n; i++) {
        const Verts *v = path_at(&hp, &held_batch->v[i]); int claims = 0;
        if (v) for (size_t k = 1; k < v->n; k++) claims |= v->said[k] == LP_SAID_CLAIM;
        const lp_id *rid = claims ? &v->id[0] : &held_batch->v[i];
        bool fresh; lp_idmap_put(rec_once, rid, &fresh);
        if (fresh) lp_push(&unwrapped, *rid);
    }
    paths_free(&hp);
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
    for (int depth = 0; depth < WALK_DEPTH && level.n; depth++) {
        Ids next = { 0 };
        for (size_t off = 0; off < level.n; off += RECORD_BATCH) {
            size_t chunk = level.n - off < RECORD_BATCH ? level.n - off : RECORD_BATCH;
            Paths lp; paths_read(pg, level.v + off, chunk, &lp);
            for (size_t i = 0; i < chunk; i++) {
                const Verts *v = path_at(&lp, &level.v[off + i]); if (!v) continue;
                for (size_t k = 0; k < v->n; k++) {
                    if (v->said[k] != LP_SAID_RECORD && v->said[k] != LP_SAID_HOLDS && !(v->said[k] == 0 && depth < 3)) continue;
                    bool fresh; lp_idmap_put(seen, &v->id[k], &fresh); if (!fresh) continue;
                    if (v->said[k] == LP_SAID_RECORD) {
                        lp_push(&held_batch, v->id[k]);
                        if (held_batch.n >= RECORD_BATCH) flush_record_batch(pg, &held_batch, rec_once, &order, fn, ctx);
                    } else {
                        lp_push(&next, v->id[k]);
                    }
                }
            }
            paths_free(&lp);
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

static int ids_contains(const Ids *v, const lp_id *id){
    for (size_t i = 0; i < v->n; i++) if (lp_id_eq(&v->v[i], id)) return 1;
    return 0;
}

/* Probe witness trunks for up to WITNESS_SAMPLE candidate records per witness to select only witnesses
 * whose records are chess games with player seats, never scanning non-chess corpora (OEWN, Unicode, etc.). */
static void discover_chess_game_witnesses(PGconn *pg, Ids *chess_trunks){
    char err[256];
    PGresult *q = db_call_try(pg, LP_SQL_WITNESS_TRUST_ID_ORDERED, NULL, err, sizeof err);
    if (!q) return;
    int nw = PQntuples(q);
    if (nw <= 0) { PQclear(q); return; }
    lp_id *roots = malloc(sizeof(lp_id) * (size_t)nw);
    Ids *front = calloc((size_t)nw, sizeof(Ids));
    Ids *recs = calloc((size_t)nw, sizeof(Ids));
    for (int i = 0; i < nw; i++) {
        roots[i] = *col_id(q, i, 0);
        lp_push(&front[i], roots[i]);
    }
    PQclear(q);

    for (int depth = 0; depth < WALK_DEPTH; depth++) {
        Ids ask = { 0 };
        for (int i = 0; i < nw; i++) {
            if (recs[i].n >= WITNESS_SAMPLE || !front[i].n) continue;
            for (size_t j = 0; j < front[i].n; j++) lp_push(&ask, front[i].v[j]);
        }
        if (!ask.n) { lp_vec_free(&ask); break; }
        Paths lp; paths_read(pg, ask.v, ask.n, &lp); lp_vec_free(&ask);
        for (int i = 0; i < nw; i++) {
            if (recs[i].n >= WITNESS_SAMPLE || !front[i].n) continue;
            Ids next = { 0 };
            for (size_t j = 0; j < front[i].n && recs[i].n < WITNESS_SAMPLE; j++) {
                const Verts *v = path_at(&lp, &front[i].v[j]);
                if (!v || !v->n) continue;
                for (size_t k = 0; k < v->n && recs[i].n < WITNESS_SAMPLE; k++) {
                    if (v->said[k] == LP_SAID_RECORD) {
                        if (!ids_contains(&recs[i], &v->id[k])) lp_push(&recs[i], v->id[k]);
                    } else if ((v->said[k] == LP_SAID_HOLDS || (v->said[k] == 0 && depth < 3)) && next.n < WITNESS_SAMPLE) {
                        if (!ids_contains(&next, &v->id[k])) lp_push(&next, v->id[k]);
                    }
                }
            }
            lp_vec_free(&front[i]);
            front[i] = next;
        }
        paths_free(&lp);
    }

    Ids sample = { 0 };
    for (int i = 0; i < nw; i++) for (size_t j = 0; j < recs[i].n; j++) lp_push(&sample, recs[i].v[j]);
    if (sample.n) {
        Paths sp; paths_init(&sp);
        paths_add_ids(pg, sample.v, sample.n, &sp);
        Ids inner = { 0 };
        for (int i = 0; i < nw; i++) for (size_t j = 0; j < recs[i].n; j++) {
            const Verts *v = path_at(&sp, &recs[i].v[j]);
            int claims = 0;
            if (v) for (size_t k = 1; k < v->n; k++) claims |= v->said[k] == LP_SAID_CLAIM;
            if (claims) { recs[i].v[j] = v->id[0]; lp_push(&inner, recs[i].v[j]); }
        }
        paths_add_ids(pg, inner.v, inner.n, &sp); inner.n = 0;
        for (int i = 0; i < nw; i++) for (size_t j = 0; j < recs[i].n; j++) {
            const Verts *gv = path_at(&sp, &recs[i].v[j]);
            if (gv && gv->n >= 2 && gv->said[0] == LP_SAID_TUPLE) lp_push(&inner, gv->id[0]);
            if (gv && gv->n >= 2 && gv->said[1] == LP_SAID_TUPLE) lp_push(&inner, gv->id[1]);
        }
        paths_add_ids(pg, inner.v, inner.n, &sp); lp_vec_free(&inner);
        for (int i = 0; i < nw; i++) {
            int is_chess = 0;
            for (size_t j = 0; j < recs[i].n && !is_chess; j++) {
                const Verts *gv = path_at(&sp, &recs[i].v[j]);
                const Verts *m0 = gv && gv->n == 2 && gv->said[0] == LP_SAID_TUPLE ? path_at(&sp, &gv->id[0]) : NULL;
                const Verts *m1 = gv && gv->n >= 2 && gv->n <= 4 && gv->said[1] == LP_SAID_TUPLE ? path_at(&sp, &gv->id[1]) : NULL;
                if (is_meta_verts(m0) || is_meta_verts(m1)) is_chess = 1;
            }
            if (is_chess) lp_push(chess_trunks, roots[i]);
        }
        paths_free(&sp);
    }
    lp_vec_free(&sample);
    for (int i = 0; i < nw; i++) { lp_vec_free(&front[i]); lp_vec_free(&recs[i]); }
    free(front); free(recs); free(roots);
}

typedef struct { lp_id name; long games; uint8_t capped; uint8_t has_fide; } PlayerEntry;
typedef lp_vec(PlayerEntry) RosterVec;

/* ---- FIDE identity resolution, profile loading & alias unification ---- */
typedef enum { ALIAS_FIDE = 0, ALIAS_CHESSCOM = 1, ALIAS_LICHESS = 2 } AliasKind;
typedef struct {
    lp_id name_id;
    char *name;
    AliasKind kind;
    long games;
    double rating;
    int64_t matches;
    uint8_t stood;
} FideAlias;
typedef struct {
    int valid;
    lp_id fnode;
    char id[32];
    char *name;
    const char *title;
    char *federation;
    const char *sex;
    const char *flag;
    int has_birth_year, birth_year;
    int has_standard, standard;
    int has_rapid, rapid;
    int has_blitz, blitz;
    lp_vec(FideAlias) aliases;
} FideProfile;
typedef struct {
    uint8_t has_fide;
    lp_id fnode;
    lp_id digits_id;
    char digits[32];
    const char *title;
} FideLink;
typedef struct {
    uint8_t has, stood;
    double rating;
    int64_t matches;
    lp_id val;
    int rank;
} FideBest;

static const char *alias_kind_str(AliasKind k){
    if (k == ALIAS_CHESSCOM) return "chesscom";
    if (k == ALIAS_LICHESS) return "lichess";
    return "fide";
}
static int standing_better(uint8_t sn, double rn, int64_t mn, int rank_n, const FideBest *cur){
    if (!cur->has) return 1;
    if (sn != cur->stood) return sn > cur->stood;
    if (sn) {
        if (rn != cur->rating) return rn > cur->rating;
        if (mn != cur->matches) return mn > cur->matches;
    }
    if (rank_n != cur->rank) return rank_n < cur->rank;
    return 0;
}
static void fide_best_update(FideBest *cur, const Hold *h, const lp_id *val, int rank){
    if (standing_better(h->stood, h->r.rating, h->matches, rank, cur)) {
        cur->has = 1;
        cur->stood = h->stood;
        cur->rating = h->r.rating;
        cur->matches = h->matches;
        cur->val = *val;
        cur->rank = rank;
    }
}
static void fide_profile_free(FideProfile *p){
    free(p->name);
    free(p->federation);
    for (size_t i = 0; i < p->aliases.n; i++) free(p->aliases.v[i].name);
    lp_vec_free(&p->aliases);
    memset(p, 0, sizeof *p);
}
static int alias_cmp(const void *a, const void *b){
    const FideAlias *x = (const FideAlias *)a, *y = (const FideAlias *)b;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    const char *nx = x->name ? x->name : "", *ny = y->name ? y->name : "";
    return strcmp(nx, ny);
}

/* Resolve each name in names[0..nnames-1] to a UNIQUE FIDE node ["FIDE", digits] via attested
 * 3-part identity claims ("FIDE registered player name", "Chess.com username", "Lichess username").
 * Names shared by >1 distinct FIDE node remain unlinked (has_fide = 0; never fabricated merges). */
static void resolve_fide_links(PGconn *pg, Reader *rd, const lp_id *names, size_t nnames, int load_titles, FideLink *out){
    memset(out, 0, sizeof(FideLink) * (nnames ? nnames : 1));
    if (!nnames) return;
    const lp_id rels[3] = { T_FIDE_NAME, T_CHESSCOM_USER, T_LICHESS_USER };
    typedef struct { int src; lp_id fnode; } CandHit;
    lp_vec(CandHit) hits = { 0 };
    lp_vec(lp_id) cand_fnodes = { 0 };
    lp_idmap *cand_seen = lp_idmap_new();

    for (int r = 0; r < 3; r++) {
        int nh = 0;
        Hold *h = holds_claims_req(pg, names, (int)nnames, &rels[r], -1, 0, 0, NULL, &nh);
        for (int k = 0; k < nh; k++) {
            if (!h[k].claim || h[k].src < 0 || (size_t)h[k].src >= nnames) continue;
            Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
            if (v.n == 3 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && v.said[1] == 0 && v.said[2] == 0
                && lp_id_eq(&v.id[1], &rels[r]) && lp_id_eq(&v.id[2], &names[h[k].src])) {
                lp_push(&hits, ((CandHit){ h[k].src, v.id[0] }));
                bool fr; lp_idmap_put(cand_seen, &v.id[0], &fr);
                if (fr) lp_push(&cand_fnodes, v.id[0]);
            }
            verts_free(&v);
        }
        holds_free(h, nh);
    }
    lp_idmap_free(cand_seen);
    if (!cand_fnodes.n) { lp_vec_free(&hits); lp_vec_free(&cand_fnodes); return; }

    Paths fp; paths_read(pg, cand_fnodes.v, cand_fnodes.n, &fp);
    lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id)); /* fnode -> digits_id */
    lp_vec(lp_id) digit_ids = { 0 };
    for (size_t i = 0; i < cand_fnodes.n; i++) {
        const Verts *fv = path_at(&fp, &cand_fnodes.v[i]);
        if (fv && fv->n == 2 && lp_id_eq(&fv->id[0], &T_FIDE)) {
            bool fr; size_t at = lp_idmap_put(valid_fn, &cand_fnodes.v[i], &fr);
            if (fr) {
                *(lp_id *)lp_idmap_at(valid_fn, at) = fv->id[1];
                lp_push(&digit_ids, fv->id[1]);
            }
        }
    }
    paths_free(&fp);
    lp_vec_free(&cand_fnodes);

    if (digit_ids.n) reader_prefetch(rd, digit_ids.v, digit_ids.n, 32);
    lp_vec_free(&digit_ids);

    uint8_t *state = calloc(nnames, 1); /* 0 none, 1 unique, 2 ambiguous */
    for (size_t i = 0; i < hits.n; i++) {
        int s = hits.v[i].src;
        if (state[s] == 2) continue;
        int64_t at = lp_idmap_find(valid_fn, &hits.v[i].fnode);
        if (at < 0) continue;
        lp_id did = *(const lp_id *)lp_idmap_at(valid_fn, (size_t)at);
        char *dt = reader_text(rd, &did, 32);
        unsigned num = 0;
        int ok = parse_uint_str(dt, &num) && num > 0;
        if (ok) {
            if (state[s] == 0) {
                state[s] = 1;
                out[s].has_fide = 1;
                out[s].fnode = hits.v[i].fnode;
                out[s].digits_id = did;
                snprintf(out[s].digits, sizeof out[s].digits, "%s", dt);
            } else if (!lp_id_eq(&out[s].fnode, &hits.v[i].fnode)) {
                state[s] = 2;
                out[s].has_fide = 0;
                out[s].digits[0] = 0;
            }
        }
        free(dt);
    }
    free(state);
    lp_idmap_free(valid_fn);
    lp_vec_free(&hits);

    if (load_titles) {
        lp_vec(lp_id) u_fnodes = { 0 };
        lp_idmap *u_map = lp_idmap_sized(sizeof(int));
        for (size_t i = 0; i < nnames; i++) {
            if (!out[i].has_fide) continue;
            bool fr; size_t at = lp_idmap_put(u_map, &out[i].fnode, &fr);
            if (fr) {
                *(int *)lp_idmap_at(u_map, at) = (int)u_fnodes.n;
                lp_push(&u_fnodes, out[i].fnode);
            }
        }
        if (u_fnodes.n) {
            FideBest *best_title = calloc(u_fnodes.n, sizeof(FideBest));
            int nh = 0;
            Hold *h = holds_claims_req(pg, u_fnodes.v, (int)u_fnodes.n, NULL, -1, 1, 1, NULL, &nh);
            for (int k = 0; k < nh; k++) {
                if (!h[k].claim || h[k].src < 0 || (size_t)h[k].src >= u_fnodes.n) continue;
                Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
                if (v.n == 2 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && v.said[1] == 0
                    && lp_id_eq(&v.id[0], &u_fnodes.v[h[k].src])) {
                    int ti = fide_title_index(&v.id[1]);
                    if (ti >= 0) fide_best_update(&best_title[h[k].src], &h[k], &v.id[1], ti);
                }
                verts_free(&v);
            }
            holds_free(h, nh);
            for (size_t i = 0; i < nnames; i++) {
                if (!out[i].has_fide) continue;
                int64_t at = lp_idmap_find(u_map, &out[i].fnode);
                if (at >= 0) {
                    int ui = *(const int *)lp_idmap_at(u_map, (size_t)at);
                    if (best_title[ui].has) out[i].title = FIDE_TITLES[best_title[ui].rank];
                }
            }
            free(best_title);
        }
        lp_idmap_free(u_map);
        lp_vec_free(&u_fnodes);
    }
}

/* Load full FIDE profile attributes and all attested aliases/handles for a verified fnode = ["FIDE", digits]. */
static int load_fide_profile(PGconn *pg, Reader *rd, const lp_id *fnode, const char *fide_digits, FideProfile *prof){
    memset(prof, 0, sizeof *prof);
    int nh = 0;
    Hold *h = holds_claims_req(pg, fnode, 1, NULL, -1, 1, 1, NULL, &nh);
    if (!nh) { holds_free(h, nh); return 0; }

    FideBest b_fed = { 0 }, b_std = { 0 }, b_rapid = { 0 }, b_blitz = { 0 }, b_byear = { 0 };
    FideBest b_title = { 0 }, b_sex = { 0 }, b_flag = { 0 };
    lp_strmap *alias_idx = lp_strmap_sized(sizeof(int));

    for (int k = 0; k < nh; k++) {
        if (!h[k].claim) continue;
        Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
        if (v.n >= 2 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && lp_id_eq(&v.id[0], fnode)) {
            if (v.n == 3 && v.said[1] == 0 && v.said[2] == 0) {
                const lp_id *rel = &v.id[1], *val = &v.id[2];
                int is_alias = 0; AliasKind ak = ALIAS_FIDE;
                if (lp_id_eq(rel, &T_FIDE_NAME))          { is_alias = 1; ak = ALIAS_FIDE; }
                else if (lp_id_eq(rel, &T_CHESSCOM_USER)) { is_alias = 1; ak = ALIAS_CHESSCOM; }
                else if (lp_id_eq(rel, &T_LICHESS_USER))  { is_alias = 1; ak = ALIAS_LICHESS; }
                else if (lp_id_eq(rel, &T_FIDE_FED))      fide_best_update(&b_fed, &h[k], val, 0);
                else if (lp_id_eq(rel, &T_FIDE_STD))      fide_best_update(&b_std, &h[k], val, 0);
                else if (lp_id_eq(rel, &T_FIDE_RAPID))    fide_best_update(&b_rapid, &h[k], val, 0);
                else if (lp_id_eq(rel, &T_FIDE_BLITZ))    fide_best_update(&b_blitz, &h[k], val, 0);
                else if (lp_id_eq(rel, &T_BIRTH_YEAR))    fide_best_update(&b_byear, &h[k], val, 0);

                if (is_alias && !cp_is(val, '?') && !cp_is(val, '-')) {
                    uint8_t akey[17]; memcpy(akey, val->b, 16); akey[16] = (uint8_t)ak;
                    bool fr; size_t slot = lp_strmap_put(alias_idx, akey, sizeof akey, &fr);
                    if (fr) {
                        *(int *)lp_strmap_at(alias_idx, slot) = (int)prof->aliases.n;
                        FideAlias *a = lp_vec_add(&prof->aliases);
                        memset(a, 0, sizeof *a);
                        a->name_id = *val; a->kind = ak;
                        a->stood = h[k].stood; a->rating = h[k].r.rating; a->matches = h[k].matches;
                    } else {
                        FideAlias *a = &prof->aliases.v[*(int *)lp_strmap_at(alias_idx, slot)];
                        FideBest cur = { 1, a->stood, a->rating, a->matches, a->name_id, 0 };
                        if (standing_better(h[k].stood, h[k].r.rating, h[k].matches, 0, &cur)) {
                            a->stood = h[k].stood; a->rating = h[k].r.rating; a->matches = h[k].matches;
                        }
                    }
                }
            } else if (v.n == 2 && v.said[1] == 0) {
                int ti = fide_title_index(&v.id[1]);
                if (ti >= 0) fide_best_update(&b_title, &h[k], &v.id[1], ti);
                else if (fide_sex_str(&v.id[1])) fide_best_update(&b_sex, &h[k], &v.id[1], 0);
                else if (fide_flag_str(&v.id[1])) fide_best_update(&b_flag, &h[k], &v.id[1], 0);
            }
        }
        verts_free(&v);
    }
    lp_strmap_free(alias_idx);
    holds_free(h, nh);

    int any = b_fed.has || b_std.has || b_rapid.has || b_blitz.has || b_byear.has
           || b_title.has || b_sex.has || b_flag.has || prof->aliases.n > 0;
    if (!any) return 0;

    lp_idmap *want = lp_idmap_new();
    if (b_fed.has) lp_idmap_put(want, &b_fed.val, NULL);
    if (b_std.has) lp_idmap_put(want, &b_std.val, NULL);
    if (b_rapid.has) lp_idmap_put(want, &b_rapid.val, NULL);
    if (b_blitz.has) lp_idmap_put(want, &b_blitz.val, NULL);
    if (b_byear.has) lp_idmap_put(want, &b_byear.val, NULL);
    for (size_t i = 0; i < prof->aliases.n; i++) lp_idmap_put(want, &prof->aliases.v[i].name_id, NULL);
    if (lp_idmap_count(want)) reader_prefetch(rd, lp_idmap_keys(want), lp_idmap_count(want), 256);
    lp_idmap_free(want);

    prof->valid = 1;
    prof->fnode = *fnode;
    snprintf(prof->id, sizeof prof->id, "%s", fide_digits ? fide_digits : "");
    if (b_title.has) prof->title = FIDE_TITLES[b_title.rank];
    if (b_sex.has) prof->sex = fide_sex_str(&b_sex.val);
    if (b_flag.has) prof->flag = fide_flag_str(&b_flag.val);
    if (b_fed.has) prof->federation = reader_text(rd, &b_fed.val, 32);
    { unsigned u = 0; if (b_byear.has && uint_from_reader(rd, &b_byear.val, &u) && u > 0) { prof->has_birth_year = 1; prof->birth_year = (int)u; } }
    { unsigned u = 0; if (b_std.has && uint_from_reader(rd, &b_std.val, &u) && u > 0) { prof->has_standard = 1; prof->standard = (int)u; } }
    { unsigned u = 0; if (b_rapid.has && uint_from_reader(rd, &b_rapid.val, &u) && u > 0) { prof->has_rapid = 1; prof->rapid = (int)u; } }
    { unsigned u = 0; if (b_blitz.has && uint_from_reader(rd, &b_blitz.val, &u) && u > 0) { prof->has_blitz = 1; prof->blitz = (int)u; } }

    int best_ni = -1;
    for (size_t i = 0; i < prof->aliases.n; i++) {
        FideAlias *a = &prof->aliases.v[i];
        a->name = reader_text(rd, &a->name_id, 256);
        if (a->kind != ALIAS_FIDE || !a->name || !*a->name) continue;
        if (best_ni < 0) { best_ni = (int)i; continue; }
        const FideAlias *cur = &prof->aliases.v[best_ni];
        int better = 0;
        if (a->stood != cur->stood) better = a->stood > cur->stood;
        else if (a->stood && a->rating != cur->rating) better = a->rating > cur->rating;
        else if (a->stood && a->matches != cur->matches) better = a->matches > cur->matches;
        else {
            int ac = strstr(a->name, ", ") != NULL, cc = strstr(cur->name, ", ") != NULL;
            if (ac != cc) better = ac > cc;
            else {
                size_t al = strlen(a->name), cl = strlen(cur->name);
                if (al != cl) better = al > cl;
                else better = strcmp(a->name, cur->name) < 0;
            }
        }
        if (better) best_ni = (int)i;
    }
    if (best_ni >= 0 && prof->aliases.v[best_ni].name) {
        size_t len = strlen(prof->aliases.v[best_ni].name);
        prof->name = malloc(len + 1);
        memcpy(prof->name, prof->aliases.v[best_ni].name, len + 1);
    }
    return 1;
}

static void emit_opt_int(lp_buf *o, const char *key, int has, int val){
    if (has) lp_buf_fmt(o, ",\"%s\":%d", key, val);
    else lp_buf_fmt(o, ",\"%s\":null", key);
}
static void emit_fide_profile_json(lp_buf *o, const FideProfile *fide){
    if (!fide || !fide->valid) {
        lp_buf_cstr(o, ",\"fide\":null,\"aliases\":[]");
        return;
    }
    lp_buf_cstr(o, ",\"fide\":{\"id\":"); emit_str(o, fide->id[0] ? fide->id : NULL);
    lp_buf_cstr(o, ",\"name\":"); emit_str(o, fide->name);
    lp_buf_cstr(o, ",\"title\":"); emit_str(o, fide->title);
    lp_buf_cstr(o, ",\"federation\":"); emit_str(o, fide->federation);
    lp_buf_cstr(o, ",\"sex\":"); emit_str(o, fide->sex);
    lp_buf_cstr(o, ",\"flag\":"); emit_str(o, fide->flag);
    emit_opt_int(o, "birth_year", fide->has_birth_year, fide->birth_year);
    emit_opt_int(o, "standard", fide->has_standard, fide->standard);
    emit_opt_int(o, "rapid", fide->has_rapid, fide->rapid);
    emit_opt_int(o, "blitz", fide->has_blitz, fide->blitz);
    lp_buf_cstr(o, "},\"aliases\":[");
    int first = 1;
    for (size_t i = 0; i < fide->aliases.n; i++) {
        const FideAlias *a = &fide->aliases.v[i];
        if (!a->name || !*a->name) continue;
        lp_buf_fmt(o, "%s{\"name\":", first ? "" : ",");
        first = 0;
        emit_str(o, a->name);
        lp_buf_fmt(o, ",\"kind\":\"%s\",\"games\":%ld}", alias_kind_str(a->kind), a->games);
    }
    lp_buf_byte(o, ']');
}
typedef struct { RosterVec *roster; lp_idmap *by_name; } RosterTallyCtx;
static void tally_roster_batch(PGconn *pg, const lp_id *recs, size_t n, int64_t order_base, void *ctx){
    (void)order_base;
    RosterTallyCtx *rc = (RosterTallyCtx *)ctx;
    Load batch = { 0 };
    for (size_t i = 0; i < n; i++) game_add(&batch, &recs[i]);
    games_load_mode(pg, &batch, 0);
    for (size_t i = 0; i < batch.n; i++) {
        const Game *g = &batch.g[i];
        for (int s = 0; s < 2; s++) {
            if (!g->seat[s].has_name || cp_is(&g->seat[s].name, '?') || cp_is(&g->seat[s].name, '-')) continue;
            /* Avoid double-counting self-play in one game. */
            if (s == 1 && g->seat[0].has_name && lp_id_eq(&g->seat[0].name, &g->seat[1].name)) continue;
            bool nf; size_t slot = lp_idmap_put(rc->by_name, &g->seat[s].name, &nf);
            if (nf) {
                *(int *)lp_idmap_at(rc->by_name, slot) = (int)rc->roster->n;
                PlayerEntry *pe = lp_vec_add(rc->roster);
                memset(pe, 0, sizeof *pe); pe->name = g->seat[s].name;
            }
            rc->roster->v[*(int *)lp_idmap_at(rc->by_name, slot)].games++;
        }
    }
    load_free(&batch);
}
static int player_entry_cmp(const void *a, const void *b){
    const PlayerEntry *x = (const PlayerEntry *)a, *y = (const PlayerEntry *)b;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    return memcmp(&x->name, &y->name, 16);
}

/* POST /v1/chess_players {search, limit, offset}:
 * {search, offset, total, players: [{name, games, games_complete, fide_id, title}]} */
void on_chess_players(int c, const char *body){
    char search[256] = ""; int limit = 25, offset = 0;
    api_jint(body, "limit", &limit); api_jint(body, "offset", &offset);
    limit = clamp_int(limit, 1, PAGE_MAX); offset = clamp_int(offset, 0, 1 << 30);
    (void)api_jstr(body, "search", search, sizeof search);
    if (!fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    RosterVec roster = { 0 };
    lp_idmap *by_name = lp_idmap_sized(sizeof(int));

    if (*search) {
        lp_id sid;
        if (!lp_text_id(TX, search, strlen(search), &sid)) { api_http(c, 200, "{\"error\":\"search: no text\"}"); return; }
        lp_vec(lp_id) values = { 0 };
        lp_idmap *val_once = lp_idmap_new();
        lp_idmap_put(val_once, &sid, NULL);
        lp_push(&values, sid);
        { int nh = 0, hub[2] = { 0 };
          Hold *h = holds_capped(pg, &sid, 1, SEARCH_CAP, 0, 2, hub, &nh);
          for (int k = 0; k < nh; k++) {
              if (h[k].claim) continue;
              Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
              int plain = v.n >= 2;
              for (size_t j = 0; plain && j < v.n; j++) if (v.said[j] != 0) plain = 0;
              if (plain) {
                  bool fresh; lp_idmap_put(val_once, &h[k].entity, &fresh);
                  if (fresh) lp_push(&values, h[k].entity);
              }
              verts_free(&v);
          }
          holds_free(h, nh); }

        /* Also traverse FIDE identity claims ("FIDE registered player name", "Chess.com username",
         * "Lichess username") and numeric ["FIDE", digits] so searching by name or FIDE ID surfaces
         * linked FIDE players and their attested aliases/handles. */
        lp_vec(lp_id) cand_fnodes = { 0 };
        lp_idmap *cand_seen = lp_idmap_new();
        unsigned fide_q = 0;
        int is_digits = parse_uint_str(search, &fide_q) && fide_q > 0;
        if (is_digits) {
            lp_id fk[2] = { T_FIDE, sid }, fnode;
            lp_id_compose(fk, 2, &fnode);
            bool fr; lp_idmap_put(val_once, &fnode, &fr);
            if (fr) lp_push(&values, fnode);
            lp_idmap_put(cand_seen, &fnode, &fr);
            if (fr) lp_push(&cand_fnodes, fnode);
        }
        { const lp_id rels[3] = { T_FIDE_NAME, T_CHESSCOM_USER, T_LICHESS_USER };
          size_t base_n = values.n;
          for (int r = 0; r < 3 && cand_fnodes.n < 256; r++) {
              int nh = 0;
              Hold *h = holds_claims_req(pg, values.v, (int)base_n, &rels[r], 32, 0, 0, NULL, &nh);
              for (int k = 0; k < nh && cand_fnodes.n < 256; k++) {
                  if (!h[k].claim || h[k].src < 0 || (size_t)h[k].src >= base_n) continue;
                  Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
                  if (v.n == 3 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && v.said[1] == 0 && v.said[2] == 0
                      && lp_id_eq(&v.id[1], &rels[r]) && lp_id_eq(&v.id[2], &values.v[h[k].src])) {
                      bool fr; lp_idmap_put(cand_seen, &v.id[0], &fr);
                      if (fr) lp_push(&cand_fnodes, v.id[0]);
                  }
                  verts_free(&v);
              }
              holds_free(h, nh);
          } }
        lp_idmap_free(cand_seen);

        lp_idmap *verified_fnodes = lp_idmap_new();
        if (cand_fnodes.n) {
            Paths fp; paths_read(pg, cand_fnodes.v, cand_fnodes.n, &fp);
            lp_vec(lp_id) fnodes = { 0 };
            for (size_t i = 0; i < cand_fnodes.n; i++) {
                const Verts *fv = path_at(&fp, &cand_fnodes.v[i]);
                if (fv && fv->n == 2 && lp_id_eq(&fv->id[0], &T_FIDE)) {
                    lp_push(&fnodes, cand_fnodes.v[i]);
                    lp_idmap_put(verified_fnodes, &cand_fnodes.v[i], NULL);
                    bool fr; lp_idmap_put(val_once, &cand_fnodes.v[i], &fr);
                    if (fr) lp_push(&values, cand_fnodes.v[i]);
                }
            }
            paths_free(&fp);
            if (fnodes.n) {
                int nh = 0;
                Hold *h = holds_claims_req(pg, fnodes.v, (int)fnodes.n, NULL, -1, 1, 0, NULL, &nh);
                for (int k = 0; k < nh; k++) {
                    if (!h[k].claim || h[k].src < 0 || (size_t)h[k].src >= fnodes.n) continue;
                    Verts v = verts_of(h[k].path, (size_t)h[k].path_len);
                    if (v.n == 3 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && v.said[1] == 0 && v.said[2] == 0
                        && lp_id_eq(&v.id[0], &fnodes.v[h[k].src])) {
                        int is_fide_nm = lp_id_eq(&v.id[1], &T_FIDE_NAME);
                        int is_handle = is_fide_nm || lp_id_eq(&v.id[1], &T_CHESSCOM_USER) || lp_id_eq(&v.id[1], &T_LICHESS_USER);
                        if (is_handle && !cp_is(&v.id[2], '?') && !cp_is(&v.id[2], '-')) {
                            bool fr; lp_idmap_put(val_once, &v.id[2], &fr);
                            if (fr) lp_push(&values, v.id[2]);
                            if (is_fide_nm) {
                                bool nf; size_t slot = lp_idmap_put(by_name, &v.id[2], &nf);
                                if (nf) {
                                    *(int *)lp_idmap_at(by_name, slot) = (int)roster.n;
                                    PlayerEntry *pe = lp_vec_add(&roster);
                                    memset(pe, 0, sizeof *pe); pe->name = v.id[2];
                                }
                                roster.v[*(int *)lp_idmap_at(by_name, slot)].has_fide = 1;
                            }
                        }
                    }
                    verts_free(&v);
                }
                holds_free(h, nh);
            }
            lp_vec_free(&fnodes);
        }
        lp_vec_free(&cand_fnodes);
        lp_idmap_free(val_once);

        lp_vec(lp_id) seat_ids = { 0 }; lp_vec(int) seat_owner = { 0 };
        { int nh = 0, *hub = calloc(values.n * 2, sizeof(int));
          Hold *h = holds_obs(pg, values.v, (int)values.n, -1, (int16_t)LP_KIND_TUPLE, 0, hub, &nh);
          lp_strmap *seat_seen = lp_strmap_sized(1);
          for (int k = 0; k < nh; k++) {
              if (h[k].src < 0 || (size_t)h[k].src >= values.n || h[k].claim) continue;
              Verts sv = verts_of(h[k].path, (size_t)h[k].path_len);
              if (sv.n == 2 || sv.n == 3) {
                  int plain = (sv.n == 2 && sv.said[0] == 0 && sv.said[1] == 0)
                           || (sv.n == 3 && (sv.said[0] == 0 || sv.said[0] == LP_SAID_TUPLE) && sv.said[1] == 0 && sv.said[2] == 0);
                  size_t ni = sv.n == 3 ? 1 : 0;
                  int matched = plain && (lp_id_eq(&sv.id[ni], &values.v[h[k].src]) || (sv.n == 3 && lp_id_eq(&sv.id[0], &values.v[h[k].src])));
                  const lp_id *nm = &sv.id[ni];
                  if (matched && !cp_is(nm, '?') && !cp_is(nm, '-')) {
                      bool nf; size_t slot = lp_idmap_put(by_name, nm, &nf);
                      if (nf) {
                          *(int *)lp_idmap_at(by_name, slot) = (int)roster.n;
                          PlayerEntry *pe = lp_vec_add(&roster);
                          memset(pe, 0, sizeof *pe); pe->name = *nm;
                      }
                      int owner = *(int *)lp_idmap_at(by_name, slot);
                      if (sv.n == 3 && lp_idmap_find(verified_fnodes, &sv.id[0]) >= 0) roster.v[owner].has_fide = 1;
                      if (hub[2 * h[k].src + 1]) roster.v[owner].capped = 1;
                      uint8_t skey[20]; memcpy(skey, h[k].entity.b, 16); memcpy(skey + 16, &owner, 4);
                      bool sf;
                      lp_strmap_put(seat_seen, skey, sizeof skey, &sf);
                      if (sf) { lp_push(&seat_ids, h[k].entity); lp_push(&seat_owner, owner); }
                  }
              }
              verts_free(&sv);
          }
          if (hub[1] && !cp_is(&sid, '?') && !cp_is(&sid, '-')) {
              bool nf; size_t slot = lp_idmap_put(by_name, &sid, &nf);
              if (nf) {
                  *(int *)lp_idmap_at(by_name, slot) = (int)roster.n;
                  PlayerEntry *pe = lp_vec_add(&roster);
                  memset(pe, 0, sizeof *pe); pe->name = sid;
              }
              roster.v[*(int *)lp_idmap_at(by_name, slot)].capped = 1;
          }
          lp_strmap_free(seat_seen); holds_free(h, nh); free(hub); }
        lp_idmap_free(verified_fnodes);
        lp_vec_free(&values);

        if (seat_ids.n && roster.n) {
            uint8_t *ocap = calloc(roster.n, 1);
            SeatGameHits hits = { 0 };
            games_from_seats(pg, seat_ids.v, seat_owner.v, seat_ids.n, &hits, ocap);
            lp_strmap *og_seen = lp_strmap_sized(1);
            for (size_t i = 0; i < hits.n; i++) {
                uint8_t key[20]; memcpy(key, hits.v[i].rec.b, 16); memcpy(key + 16, &hits.v[i].owner, 4);
                bool fr; lp_strmap_put(og_seen, key, sizeof key, &fr);
                if (fr) roster.v[hits.v[i].owner].games++;
            }
            for (size_t i = 0; i < roster.n; i++) roster.v[i].capped |= ocap[i];
            lp_strmap_free(og_seen); lp_vec_free(&hits); free(ocap);
        }
        /* Prune candidate super-strings that were never in an actual chess game, FIDE seat, or capped exact hit. */
        size_t keep = 0;
        for (size_t i = 0; i < roster.n; i++)
            if (roster.v[i].games > 0 || roster.v[i].has_fide || roster.v[i].capped) roster.v[keep++] = roster.v[i];
        roster.n = keep;
        lp_vec_free(&seat_ids); lp_vec_free(&seat_owner);
    } else {
        /* Unfiltered roster: stream-walk all chess game witnesses in bounded batches and tally distinct games per player. */
        Ids trunks = { 0 };
        discover_chess_game_witnesses(pg, &trunks);
        if (trunks.n) {
            RosterTallyCtx rc = { &roster, by_name };
            walk_trunks_stream(pg, trunks.v, trunks.n, tally_roster_batch, &rc);
        }
        lp_vec_free(&trunks);
    }
    lp_idmap_free(by_name);

    if (roster.n > 1) qsort(roster.v, roster.n, sizeof(PlayerEntry), player_entry_cmp);

    size_t from = (size_t)offset < roster.n ? (size_t)offset : roster.n;
    size_t to = from + (size_t)limit < roster.n ? from + (size_t)limit : roster.n;
    Reader *rd = reader_new(pg);
    lp_vec(lp_id) shown = { 0 };
    for (size_t i = from; i < to; i++) lp_push(&shown, roster.v[i].name);
    if (shown.n) reader_prefetch(rd, shown.v, shown.n, 512);

    FideLink *page_fide = calloc(shown.n ? shown.n : 1, sizeof(FideLink));
    if (shown.n) resolve_fide_links(pg, rd, shown.v, shown.n, 1, page_fide);

    lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"search\":"); emit_str(&o, search);
    lp_buf_fmt(&o, ",\"offset\":%d,\"total\":%zu,\"players\":[", offset, roster.n);
    for (size_t i = from; i < to; i++) {
        const PlayerEntry *pe = &roster.v[i];
        const FideLink *fl = &page_fide[i - from];
        char *t = reader_text(rd, &pe->name, 512);
        lp_buf_fmt(&o, "%s{\"name\":", i > from ? "," : ""); emit_str(&o, t ? t : ""); free(t);
        lp_buf_fmt(&o, ",\"games\":%ld,\"games_complete\":%s,\"fide_id\":", pe->games, pe->capped ? "false" : "true");
        emit_str(&o, fl->has_fide ? fl->digits : NULL);
        lp_buf_cstr(&o, ",\"title\":");
        emit_str(&o, fl->has_fide ? fl->title : NULL);
        lp_buf_byte(&o, '}');
    }
    lp_buf_cstr(&o, "]}");
    api_reply_buf(c, 200, &o);
    free(page_fide); reader_free(rd); lp_vec_free(&shown); lp_vec_free(&roster);
}

typedef struct { long games, wins, draws, losses, unscored; } Record;
typedef struct { lp_id name; Record r; } Rival;
typedef struct { int rating; long games; } Elo;
static int elo_cmp(const void *a, const void *b){
    const Elo *x = (const Elo *)a, *y = (const Elo *)b;
    return (y->rating > x->rating) - (y->rating < x->rating);
}
static int rival_cmp(const void *a, const void *b){
    const Rival *x = (const Rival *)a, *y = (const Rival *)b;
    if (x->r.games != y->r.games) return x->r.games > y->r.games ? -1 : 1;
    return memcmp(&x->name, &y->name, 16);
}
static void emit_record(lp_buf *o, const char *key, const Record *r){
    long scored = r->wins + r->draws + r->losses;
    lp_buf_fmt(o, ",\"%s\":{\"games\":%ld,\"wins\":%ld,\"draws\":%ld,\"losses\":%ld,\"unscored\":%ld,\"score\":",
               key, r->games, r->wins, r->draws, r->losses, r->unscored);
    if (scored) lp_buf_fmt(o, "%.6g}", ((double)r->wins + r->draws / 2.0) / (double)scored); else lp_buf_cstr(o, "null}");
}

/* POST /v1/chess_player {name, limit, offset, opponents} */
void on_chess_player(int c, const char *body){
    char name[512]; int limit = 25, offset = 0, opponents = 25;
    api_jint(body, "limit", &limit); api_jint(body, "offset", &offset); api_jint(body, "opponents", &opponents);
    limit = clamp_int(limit, 1, PAGE_MAX); offset = clamp_int(offset, 0, 1 << 30); opponents = clamp_int(opponents, 0, PAGE_MAX);
    if (!api_jstr(body, "name", name, sizeof name) || !*name) { api_http(c, 200, "{\"error\":\"name: as a White or Black tag writes it\"}"); return; }
    if (!fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    lp_id value; if (!lp_text_id(TX, name, strlen(name), &value)) { api_http(c, 200, "{\"error\":\"name: no text\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    Load L = { 0 }; L.rd = reader_new(pg);

    /* Resolve unique FIDE profile and attested aliases/handles (never merge ambiguous names). */
    FideProfile fide = { 0 };
    lp_id cand_fnode = { 0 };
    unsigned fide_q = 0;
    int is_digits = parse_uint_str(name, &fide_q) && fide_q > 0;
    if (is_digits) {
        lp_id fk[2] = { T_FIDE, value };
        lp_id_compose(fk, 2, &cand_fnode);
        if (!load_fide_profile(pg, L.rd, &cand_fnode, name, &fide)) {
            int np = 0; Hold *ph = paths_of(pg, &cand_fnode, 1, &np); holds_free(ph, np);
            if (np > 0) {
                fide.valid = 1;
                fide.fnode = cand_fnode;
                snprintf(fide.id, sizeof fide.id, "%s", name);
            } else {
                FideLink link;
                resolve_fide_links(pg, L.rd, &value, 1, 0, &link);
                if (link.has_fide) load_fide_profile(pg, L.rd, &link.fnode, link.digits, &fide);
            }
        }
    } else {
        FideLink link;
        resolve_fide_links(pg, L.rd, &value, 1, 0, &link);
        if (link.has_fide) load_fide_profile(pg, L.rd, &link.fnode, link.digits, &fide);
    }

    lp_vec(lp_id) keys = { 0 };
    lp_idmap *key_set = lp_idmap_new();
    lp_idmap *name_key_set = lp_idmap_new();
    lp_idmap_put(key_set, &value, NULL);
    lp_idmap_put(name_key_set, &value, NULL);
    lp_push(&keys, value);
    if (fide.valid) {
        bool fr; lp_idmap_put(key_set, &fide.fnode, &fr);
        if (fr) lp_push(&keys, fide.fnode);
        for (size_t i = 0; i < fide.aliases.n; i++) {
            lp_idmap_put(name_key_set, &fide.aliases.v[i].name_id, NULL);
            lp_idmap_put(key_set, &fide.aliases.v[i].name_id, &fr);
            if (fr) lp_push(&keys, fide.aliases.v[i].name_id);
        }
    } else if (is_digits) {
        bool fr; lp_idmap_put(key_set, &cand_fnode, &fr);
        if (fr) lp_push(&keys, cand_fnode);
    }
    lp_idmap_free(key_set);

    uint8_t capped = 0;
    lp_vec(lp_id) seat_ids = { 0 }; lp_vec(int) seat_owner = { 0 };
    { int nh = 0, *hub = calloc(keys.n * 2, sizeof(int));
      Hold *h = holds_obs(pg, keys.v, (int)keys.n, -1, (int16_t)LP_KIND_TUPLE, 0, hub, &nh);
      for (size_t i = 0; i < keys.n; i++) if (hub[2 * i + 1]) capped = 1;
      lp_idmap *once = lp_idmap_new();
      for (int k = 0; k < nh; k++) {
          if (h[k].src < 0 || (size_t)h[k].src >= keys.n || h[k].claim) continue;
          Verts sv = verts_of(h[k].path, (size_t)h[k].path_len);
          int match = 0;
          if (sv.n == 2 && sv.said[0] == 0 && sv.said[1] == 0) {
              match = lp_idmap_find(name_key_set, &sv.id[0]) >= 0;
          } else if (sv.n == 3 && (sv.said[0] == 0 || sv.said[0] == LP_SAID_TUPLE) && sv.said[1] == 0 && sv.said[2] == 0) {
              if (fide.valid) match = lp_id_eq(&sv.id[0], &fide.fnode);
              else match = lp_id_eq(&sv.id[1], &value) || (is_digits && lp_id_eq(&sv.id[0], &cand_fnode));
          }
          verts_free(&sv);
          if (!match) continue;
          bool fr; lp_idmap_put(once, &h[k].entity, &fr);
          if (fr) { lp_push(&seat_ids, h[k].entity); lp_push(&seat_owner, 0); }
      }
      lp_idmap_free(once); holds_free(h, nh); free(hub); }
    lp_idmap_free(name_key_set);
    lp_vec_free(&keys);

    if (seat_ids.n) {
        SeatGameHits hits = { 0 };
        games_from_seats(pg, seat_ids.v, seat_owner.v, seat_ids.n, &hits, &capped);
        lp_strmap *seen_gs = lp_strmap_sized(1);
        for (size_t i = 0; i < hits.n; i++) {
            uint8_t key[17];
            memcpy(key, hits.v[i].rec.b, 16);
            key[16] = (uint8_t)(hits.v[i].side & 1);
            bool fr; lp_strmap_put(seen_gs, key, sizeof key, &fr);
            if (fr) game_add(&L, &hits.v[i].rec)->side = hits.v[i].side;
        }
        lp_strmap_free(seen_gs); lp_vec_free(&hits);
    }
    lp_vec_free(&seat_ids); lp_vec_free(&seat_owner);
    games_load(pg, &L);

    /* Index aliases by name_id for O(1) deduplicated per-alias game tallying. */
    lp_idmap *alias_by_id = fide.valid && fide.aliases.n ? lp_idmap_sized(sizeof(int)) : NULL;
    int *alias_next = alias_by_id ? malloc(sizeof(int) * fide.aliases.n) : NULL;
    if (alias_by_id) {
        for (size_t i = 0; i < fide.aliases.n; i++) {
            bool fr; size_t at = lp_idmap_put(alias_by_id, &fide.aliases.v[i].name_id, &fr);
            int *head = (int *)lp_idmap_at(alias_by_id, at);
            if (fr) *head = -1;
            alias_next[i] = *head;
            *head = (int)i;
        }
    }

    Record all = { 0 }, by[2] = { { 0 } };
    lp_vec(Rival) rivals = { 0 }; lp_vec(Elo) elos = { 0 };
    lp_idmap *rival_at = lp_idmap_sized(sizeof(int));

    for (size_t i = 0; i < L.n; i++) {
        Game *g = &L.g[i]; int s = g->side; if (s < 0) continue;
        if (alias_by_id && g->seat[s].has_name) {
            int64_t at = lp_idmap_find(alias_by_id, &g->seat[s].name);
            if (at >= 0) {
                for (int ai = *(const int *)lp_idmap_at(alias_by_id, (size_t)at); ai >= 0; ai = alias_next[ai])
                    fide.aliases.v[ai].games++;
            }
        }
        Record *x[3] = { &all, &by[s], NULL };
        const SeatInfo *opp = &g->seat[s ? 0 : 1];
        if (opp->has_name && !cp_is(&opp->name, '?')) {
            bool fresh; size_t at = lp_idmap_put(rival_at, &opp->name, &fresh);
            if (fresh) {
                *(int *)lp_idmap_at(rival_at, at) = (int)rivals.n;
                Rival *v = lp_vec_add(&rivals); memset(v, 0, sizeof *v); v->name = opp->name;
            }
            x[2] = &rivals.v[*(int *)lp_idmap_at(rival_at, at)].r;
        }
        if (g->seat[s].has_elo) {
            unsigned ev = 0;
            if (uint_from_reader(L.rd, &g->seat[s].elo, &ev) && ev > 0) {
                int v = (int)ev; size_t k = 0;
                while (k < elos.n && elos.v[k].rating != v) k++;
                if (k == elos.n) { Elo *n = lp_vec_add(&elos); n->rating = v; n->games = 0; }
                elos.v[k].games++;
            }
        }
        for (int j = 0; j < 3; j++) {
            if (!x[j]) continue;
            x[j]->games++;
            if (g->res_cp == '=') x[j]->draws++;
            else if (g->res_cp == '1' || g->res_cp == '0') {
                if ((g->res_cp == '1') == (s == 0)) x[j]->wins++; else x[j]->losses++;
            } else x[j]->unscored++;
        }
    }
    if (alias_by_id) { lp_idmap_free(alias_by_id); free(alias_next); }
    if (fide.valid && fide.aliases.n > 1) qsort(fide.aliases.v, fide.aliases.n, sizeof(FideAlias), alias_cmp);

    size_t *idx = ordered(&L); lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"name\":"); emit_str(&o, name);
    lp_buf_fmt(&o, ",\"games_complete\":%s", capped ? "false" : "true");
    emit_fide_profile_json(&o, &fide);
    emit_record(&o, "overall", &all); emit_record(&o, "as_white", &by[0]); emit_record(&o, "as_black", &by[1]);
    if (elos.n > 1) qsort(elos.v, elos.n, sizeof(Elo), elo_cmp);
    if (rivals.n > 1) qsort(rivals.v, rivals.n, sizeof(Rival), rival_cmp);
    size_t n_opp = rivals.n < (size_t)opponents ? rivals.n : (size_t)opponents;
    if (n_opp) {
        lp_vec(lp_id) rn = { 0 };
        for (size_t i = 0; i < n_opp; i++) lp_push(&rn, rivals.v[i].name);
        reader_prefetch(L.rd, rn.v, rn.n, 512);
        lp_vec_free(&rn);
    }
    if (elos.n) lp_buf_fmt(&o, ",\"peak_rating\":%d", elos.v[0].rating); else lp_buf_cstr(&o, ",\"peak_rating\":null");
    lp_buf_cstr(&o, ",\"ratings\":[");
    for (size_t i = 0; i < elos.n; i++) lp_buf_fmt(&o, "%s{\"rating\":%d,\"games\":%ld}", i ? "," : "", elos.v[i].rating, elos.v[i].games);
    lp_buf_fmt(&o, "],\"opponents_total\":%zu,\"opponents\":[", rivals.n);
    for (size_t i = 0; i < n_opp; i++) {
        char *t = reader_text(L.rd, &rivals.v[i].name, 512);
        lp_buf_fmt(&o, "%s{\"name\":", i ? "," : ""); emit_str(&o, t ? t : ""); free(t);
        const Record *rr = &rivals.v[i].r; long scored = rr->wins + rr->draws + rr->losses;
        lp_buf_fmt(&o, ",\"games\":%ld,\"wins\":%ld,\"draws\":%ld,\"losses\":%ld,\"unscored\":%ld,\"score\":",
                   rr->games, rr->wins, rr->draws, rr->losses, rr->unscored);
        if (scored) lp_buf_fmt(&o, "%.6g}", ((double)rr->wins + rr->draws / 2.0) / (double)scored); else lp_buf_cstr(&o, "null}");
    }
    lp_buf_cstr(&o, "]");
    lp_buf_fmt(&o, ",\"total\":%zu,\"offset\":%d,\"games\":", L.n, offset);
    emit_page(&o, pg, &L, idx, offset, limit, 1);
    lp_buf_byte(&o, '}');
    api_reply_buf(c, 200, &o);
    fide_profile_free(&fide); free(idx); load_free(&L); lp_vec_free(&rivals); lp_vec_free(&elos); lp_idmap_free(rival_at);
}

/* POST /v1/chess_games {witness, limit, offset} */
void on_chess_games(int c, const char *body){
    char witness[256]; int limit = 25, offset = 0;
    api_jint(body, "limit", &limit); api_jint(body, "offset", &offset);
    limit = clamp_int(limit, 1, PAGE_MAX); offset = clamp_int(offset, 0, 1 << 30);
    if (!api_jstr(body, "witness", witness, sizeof witness) || !*witness) { api_http(c, 200, "{\"error\":\"witness: a source's witness, as its recipe names it\"}"); return; }
    if (!fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    char err[256];
    PGresult *q = db_call_try(pg, LP_SQL_WITNESS_TRUST_ID_ORDERED, NULL, err, sizeof err);
    if (!q) { unavailable(c); return; }
    lp_vec(lp_id) trunks = { 0 };
    { Reader *names = reader_new(pg);
      for (int r = 0; r < PQntuples(q); r++) {
          lp_id first[2]; const lp_id *w = col_id(q, r, 0);
          char *nm = reader_parts(names, w, first, 2) ? reader_text(names, &first[0], 256) : NULL;
          if (nm && !strcmp(nm, witness)) lp_push(&trunks, *w);
          free(nm);
      }
      reader_free(names); }
    PQclear(q);

    Load L = { 0 }; L.rd = reader_new(pg);
    walk_trunks_records(pg, trunks.v, trunks.n, &L);
    games_load(pg, &L);
    size_t *idx = ordered(&L); lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"witness\":"); emit_str(&o, witness);
    lp_buf_fmt(&o, ",\"total\":%zu,\"offset\":%d,\"games\":", L.n, offset);
    emit_page(&o, pg, &L, idx, offset, limit, 0);
    lp_buf_byte(&o, '}');
    api_reply_buf(c, 200, &o);
    free(idx); load_free(&L); lp_vec_free(&trunks);
}

static void emit_tag_kv(lp_buf *o, int *first, const char *name, const char *val){
    if (!val) return;
    lp_buf_fmt(o, "%s{\"name\":", *first ? "" : ",");
    *first = 0;
    emit_str(o, name);
    lp_buf_cstr(o, ",\"value\":");
    emit_str(o, val);
    lp_buf_byte(o, '}');
}
static void emit_tag_id(lp_buf *o, Reader *rd, int *first, const char *name, const lp_id *id, int has){
    if (!has) return;
    char *t = reader_text(rd, id, 4096);
    if (t) emit_tag_kv(o, first, name, t);
    free(t);
}

/* POST /v1/chess_game {id} */
void on_chess_game(int c, const char *body){
    char hexin[64];
    if (!api_jstr(body, "id", hexin, sizeof hexin) || !api_valid_id(hexin)) { api_http(c, 200, "{\"error\":\"id: a record's ID\"}"); return; }
    if (!fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }
    lp_id id; lp_id_unhex(hexin, &id);
    { int nh = 0; Hold *h = paths_of(pg, &id, 1, &nh); holds_free(h, nh); if (!nh) { api_http(c, 200, "{\"error\":\"id: no record\"}"); return; } }

    Load L = { 0 }; L.rd = reader_new(pg);
    Game *g = game_add(&L, &id);
    games_load_mode(pg, &L, 2);
    g = &L.g[0];
    size_t one = 0; Paths lines; lines_read(pg, &L, &one, 1, &lines);
    Replay r = { 0 };
    if (g->replays) game_replay(pg, &L, &lines, g, &r);

    lp_buf o = { 0 }; char hex[33];
    api_hex_id(&g->rec, hex); lp_buf_fmt(&o, "{\"id\":\"%s\",\"line\":", hex);
    if (g->has_line) { api_hex_id(&g->line, hex); lp_buf_fmt(&o, "\"%s\"", hex); } else lp_buf_cstr(&o, "null");

    /* Synthesize standard PGN tags at the read edge from the occurrence's structured slots. */
    const char *result = result_str(g);
    char *dt = date_text(L.rd, g), *tc = tc_text(L.rd, g);
    lp_buf_cstr(&o, ",\"tags\":[");
    int first_tag = 1;
    emit_tag_id(&o, L.rd, &first_tag, "Event", &g->event, g->has_event);
    emit_tag_id(&o, L.rd, &first_tag, "Site", &g->site, g->has_site);
    if (dt) emit_tag_kv(&o, &first_tag, "Date", dt);
    emit_tag_id(&o, L.rd, &first_tag, "Round", &g->round, g->has_round);
    emit_tag_id(&o, L.rd, &first_tag, "White", &g->seat[0].name, g->seat[0].has_name);
    emit_tag_id(&o, L.rd, &first_tag, "Black", &g->seat[1].name, g->seat[1].has_name);
    if (result) emit_tag_kv(&o, &first_tag, "Result", result);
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

    emit_opt_id(&o, L.rd, "white", &g->seat[0].name, g->seat[0].has_name);
    emit_opt_id(&o, L.rd, "black", &g->seat[1].name, g->seat[1].has_name);
    lp_buf_cstr(&o, ",\"result\":"); emit_str(&o, result);
    lp_buf_cstr(&o, ",\"date\":"); emit_str(&o, dt);
    emit_opt_id(&o, L.rd, "event", &g->event, g->has_event);
    emit_opt_id(&o, L.rd, "eco", &g->eco, g->has_eco);
    free(dt); free(tc);

    char **clock = calloc(r.n ? r.n : 1, sizeof(char *));
    if (r.complete) clocks_read(pg, L.rd, g, clock, r.n);
    lp_buf_cstr(&o, ",\"start_fen\":"); emit_str(&o, *r.start ? r.start : NULL);
    lp_buf_cstr(&o, ",\"movetext\":"); if (r.complete) emit_movetext(&o, &r, result); else lp_buf_cstr(&o, "null");
    lp_buf_fmt(&o, ",\"complete\":%s,\"plies\":[", r.complete ? "true" : "false");
    for (size_t i = 0; i < r.n; i++) {
        const Ply *p = &r.p[i]; api_hex_id(&p->position, hex);
        lp_buf_fmt(&o, "%s{\"ply\":%zu,\"san\":\"%s\",\"uci\":\"%s\",\"fen\":\"%s\",\"white_moved\":%s,\"position\":\"%s\",\"clock\":",
                   i ? "," : "", i + 1, p->san, p->uci, p->fen, p->white_moved ? "true" : "false", hex);
        emit_str(&o, clock[i]); lp_buf_byte(&o, '}');
        free(clock[i]);
    }
    lp_buf_cstr(&o, "]}");
    api_reply_buf(c, 200, &o);
    free(clock); free(r.p); paths_free(&lines); load_free(&L);
}
