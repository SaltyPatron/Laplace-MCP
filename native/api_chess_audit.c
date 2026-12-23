/* Multi-plane chess game audit & career analytical engine:
 *   Plane 1: Content-addressed identity (BLAKE3 positions, moves, game lines, records)
 *   Plane 2: Partition-pruned 256-bit structural form masks (uncompensated blunders vs verified
 *            sacrifices, tactical punishment rate, phase-by-phase discipline, GIN salience novelty,
 *            and full opening repertoire via process-wide opening index)
 *   Plane 3: 4D B^4 trajectory geometry (career win/loss centroids, style dispersion, geodesic
 *            GiST nomination + exact Fréchet/DTW/Hausdorff Grandmaster kinship)
 *   Plane 4: Exact Syzygy 3-4-5 WDL/DTZ tablebase verification, substrate Glicko-2 continuation
 *            consensus alignment, clock dynamics, and multi-witness cross-corpus testimony.
 * Zero classical evaluation heuristics. Zero hardcoded player/bot filters. */
#include "api_chess_internal.h"
#include "chess_tablebase.h"
#include <math.h>

/* ---- Frozen Word-1 / Word-2 bit layout (manifest/banks.tsv + slots/chess_*.tsv) ---- */
static inline unsigned w1_phase(uint64_t w1){ return (unsigned)(w1 & 7ULL); }
static inline int w1_state(uint64_t w1, int slot){ return (int)((w1 >> (3 + slot)) & 1ULL); }
static inline int w1_white(uint64_t w1, int slot){ return (int)((w1 >> (16 + slot)) & 1ULL); }
static inline int w1_black(uint64_t w1, int slot){ return (int)((w1 >> (40 + slot)) & 1ULL); }
static inline int w1_side(uint64_t w1, int is_white, int slot){
    return is_white ? w1_white(w1, slot) : w1_black(w1, slot);
}

static const char *phase_name(unsigned ph){
    switch (ph) {
        case 1: return "opening";
        case 2: return "middlegame";
        case 3: return "endgame";
        case 4: return "syzygy_7";
        case 5: return "syzygy_5";
        case 6: return "endgame_pawn";
        case 7: return "endgame_minor";
        default: return "unknown";
    }
}

static int phase_bucket(unsigned ph){
    if (ph == 1u) return 0; /* opening */
    if (ph == 2u) return 1; /* middlegame */
    if (ph >= 3u) return 2; /* endgame / syzygy */
    return 1;
}

typedef struct { uint64_t w1, w2; } MaskWords;

/* Partition-pruned binary fetch of 256-bit masks via contract LP_SQL_CHESS_MASKS_TIER. */
static void fetch_masks_batch_tier(PGconn *pg, const lp_id *ids, size_t n,
                                   int tier_min, int tier_max, lp_idmap *out){
    const size_t CHUNK = 16384;
    int16_t tlo = tier_min >= 0 ? (int16_t)tier_min : 0;
    int16_t thi = tier_max >= tlo ? (int16_t)tier_max : 32767;
    for (size_t off = 0; off < n; off += CHUNK) {
        size_t take = (n - off < CHUNK) ? (n - off) : CHUNK;
        Args args = { 0 };
        arg_ids(&args, ids + off, take);
        arg_i16(&args, tlo);
        arg_i16(&args, thi);
        char err[128] = "";
        PGresult *q = db_call_try(pg, LP_SQL_CHESS_MASKS_TIER, &args, err, sizeof err);
        args_free(&args);
        if (!q) continue;
        if (PQresultStatus(q) == PGRES_TUPLES_OK) {
            int nr = PQntuples(q);
            for (int r = 0; r < nr; r++) {
                if (PQgetisnull(q, r, 0) || PQgetisnull(q, r, 1)) continue;
                if (PQgetlength(q, r, 0) != 16 || PQgetlength(q, r, 1) != 32) continue;
                lp_id eid = *col_id(q, r, 0);
                uint64_t words[4];
                memcpy(words, PQgetvalue(q, r, 1), 32);
                MaskWords mw = { words[1], words[2] };
                bool fr;
                size_t at = lp_idmap_put(out, &eid, &fr);
                MaskWords *dst = (MaskWords *)lp_idmap_at(out, at);
                if (fr) *dst = mw;
                else { dst->w1 |= mw.w1; dst->w2 |= mw.w2; }
            }
        }
        PQclear(q);
    }
}

/* Partition-pruned binary fetch of EWKB paths via contract LP_SQL_CHESS_PATHS_TIER. */
static void fetch_paths_tier_binary(PGconn *pg, const lp_id *ids, size_t n,
                                    int tier_min, int tier_max, Paths *out){
    if (!out->at) lp_chess_paths_init(out);
    if (!n) return;
    lp_idmap *seen = lp_idmap_new();
    lp_vec(lp_id) uniq = { 0 };
    for (size_t i = 0; i < n; i++) {
        if (lp_chess_is_cp(&ids[i]) || lp_idmap_find(out->at, &ids[i]) >= 0) continue;
        bool fr; lp_idmap_put(seen, &ids[i], &fr);
        if (fr) lp_push(&uniq, ids[i]);
    }
    lp_idmap_free(seen);
    if (!uniq.n) { lp_vec_free(&uniq); return; }

    int16_t tlo = (int16_t)tier_min, thi = (int16_t)tier_max;
    const size_t CHUNK = 8192;
    for (size_t off = 0; off < uniq.n; off += CHUNK) {
        size_t take = (uniq.n - off < CHUNK) ? (uniq.n - off) : CHUNK;
        Args args = { 0 };
        arg_ids(&args, uniq.v + off, take);
        arg_i16(&args, tlo);
        arg_i16(&args, thi);
        char err[128] = "";
        PGresult *q = db_call_try(pg, LP_SQL_CHESS_PATHS_TIER, &args, err, sizeof err);
        args_free(&args);
        if (!q) continue;
        if (PQresultStatus(q) == PGRES_TUPLES_OK) {
            int nr = PQntuples(q);
            if (nr > 0) {
                out->v = realloc(out->v, (out->n + (size_t)nr) * sizeof(Verts));
                for (int r = 0; r < nr; r++) {
                    if (PQgetisnull(q, r, 0) || PQgetisnull(q, r, 1)) continue;
                    if (PQgetlength(q, r, 0) != 16) continue;
                    lp_id eid = *col_id(q, r, 0);
                    bool fr; size_t s = lp_idmap_put(out->at, &eid, &fr);
                    if (!fr) continue;
                    *(int *)lp_idmap_at(out->at, s) = (int)out->n;
                    out->v[out->n++] = lp_chess_verts_of((const uint8_t *)PQgetvalue(q, r, 1),
                                                         (size_t)PQgetlength(q, r, 1));
                }
            }
        }
        PQclear(q);
    }
    lp_vec_free(&uniq);
}

static void fetch_line_paths_binary(PGconn *pg, const lp_id *ids, size_t n, Paths *out){
    lp_chess_paths_init(out);
    fetch_paths_tier_binary(pg, ids, n, 4, 4, out);
}

/* Partition-pruned binary Elo + has_clocks hydration for game records (skips dates/events/variants). */
static void fetch_game_elos_fast(PGconn *pg, Reader *rd, const lp_id *recs, size_t n,
                                 int *w_elo_out, int *b_elo_out, int *has_clk_out){
    if (!n) return;
    Paths p = { 0 }; lp_chess_paths_init(&p);
    fetch_paths_tier_binary(pg, recs, n, 5, 7, &p);

    lp_vec(lp_id) q = { 0 };
    lp_id *meta_id = calloc(n, sizeof(lp_id));
    uint8_t *has_meta = calloc(n, 1);
    for (size_t i = 0; i < n; i++) {
        const Verts *v = lp_chess_path_at(&p, &recs[i]);
        if (!v || v->n < 2) continue;
        if (v->n >= 3 && !lp_chess_cp_is(&v->id[2], '-')) has_clk_out[i] = 1;
        if (v->said[1] == LP_SAID_TUPLE || v->said[1] == LP_SAID_METADATA) {
            meta_id[i] = v->id[1]; has_meta[i] = 1; lp_push(&q, v->id[1]);
        } else if (v->said[0] == LP_SAID_TUPLE || v->said[0] == LP_SAID_METADATA) {
            meta_id[i] = v->id[0]; has_meta[i] = 1; lp_push(&q, v->id[0]);
        }
    }
    fetch_paths_tier_binary(pg, q.v, q.n, 4, 6, &p); q.n = 0;

    lp_id *pair_id = calloc(n, sizeof(lp_id));
    uint8_t *has_pair = calloc(n, 1);
    for (size_t i = 0; i < n; i++) {
        if (!has_meta[i]) continue;
        const Verts *mv = lp_chess_path_at(&p, &meta_id[i]);
        if (!mv || mv->n != 10 || lp_chess_cp_is(&mv->id[0], '-')) continue;
        pair_id[i] = mv->id[0]; has_pair[i] = 1; lp_push(&q, mv->id[0]);
    }
    fetch_paths_tier_binary(pg, q.v, q.n, 3, 5, &p); q.n = 0;

    for (size_t i = 0; i < n; i++) {
        if (!has_pair[i]) continue;
        const Verts *pv = lp_chess_path_at(&p, &pair_id[i]);
        if (pv && pv->n == 2) { lp_push(&q, pv->id[0]); lp_push(&q, pv->id[1]); }
    }
    fetch_paths_tier_binary(pg, q.v, q.n, 2, 4, &p); lp_vec_free(&q);

    lp_id *w_eid = calloc(n, sizeof(lp_id));
    lp_id *b_eid = calloc(n, sizeof(lp_id));
    uint8_t *hw = calloc(n, 1), *hb = calloc(n, 1);
    lp_idmap *elo_ids = lp_idmap_new();
    for (size_t i = 0; i < n; i++) {
        if (!has_pair[i]) continue;
        const Verts *pv = lp_chess_path_at(&p, &pair_id[i]);
        if (!pv || pv->n != 2) continue;
        for (int s = 0; s < 2; s++) {
            const Verts *sv = lp_chess_path_at(&p, &pv->id[s]);
            if (!sv || (sv->n != 2 && sv->n != 3)) continue;
            size_t ei = sv->n == 3 ? 2 : 1;
            if (lp_chess_cp_is(&sv->id[ei], '-')) continue;
            if (s == 0) { w_eid[i] = sv->id[ei]; hw[i] = 1; }
            else        { b_eid[i] = sv->id[ei]; hb[i] = 1; }
            lp_idmap_put(elo_ids, &sv->id[ei], NULL);
        }
    }
    if (lp_idmap_count(elo_ids))
        reader_prefetch(rd, lp_idmap_keys(elo_ids), lp_idmap_count(elo_ids), 16);
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        if (hw[i] && lp_chess_uint_from_reader(rd, &w_eid[i], &v)) w_elo_out[i] = (int)v;
        if (hb[i] && lp_chess_uint_from_reader(rd, &b_eid[i], &v)) b_elo_out[i] = (int)v;
    }
    lp_idmap_free(elo_ids);
    free(w_eid); free(b_eid); free(hw); free(hb);
    free(pair_id); free(has_pair); free(meta_id); free(has_meta);
    lp_chess_paths_free(&p);
}

static void fetch_salience_batch(PGconn *pg, const lp_id *ids, size_t n, int64_t *df_out, double *bits_out){
    for (size_t i = 0; i < n; i++) { df_out[i] = 0; bits_out[i] = 0.0; }
    const size_t CHUNK = 4096;
    for (size_t off = 0; off < n; off += CHUNK) {
        size_t take = (n - off < CHUNK) ? (n - off) : CHUNK;
        int nout = 0;
        LpSalienceRow *rows = salience_df_of(pg, ids + off, (int)take, &nout);
        for (int r = 0; r < nout; r++) {
            int ord = rows[r].ord;
            if (ord < 1 || (size_t)ord > take) continue;
            size_t idx = off + (size_t)(ord - 1);
            df_out[idx] = rows[r].df;
            bits_out[idx] = rows[r].info_bits;
        }
        free(rows);
    }
}

/* ---- Plane 3: Fast GiST 4D Geodesic Nomination + Exact Fréchet/DTW/Hausdorff Curves ---- */
typedef struct {
    lp_id rec_id, line_id;
    char white[128], black[128], result[16], date[24], eco[16];
    int white_elo, black_elo, plies, titled;
    double geodesic, frechet, dtw, hausdorff;
} TwinGame;

static int twin_cmp(const void *a, const void *b){
    const TwinGame *x = (const TwinGame *)a, *y = (const TwinGame *)b;
    if (x->titled != y->titled) return y->titled - x->titled;
    double dx = x->frechet >= 0.0 ? x->frechet : x->geodesic;
    double dy = y->frechet >= 0.0 ? y->frechet : y->geodesic;
    if (dx != dy) return dx < dy ? -1 : 1;
    return memcmp(x->rec_id.b, y->rec_id.b, 16);
}

/* Uses fast geodesic GiST nomination (frechet_k=0 -> ~70ms instead of 1,300ms!) then resolves
 * matching tier=4 game records and computes exact 4D Fréchet/DTW/Hausdorff on the finalists. */
static size_t find_4d_twins_fast(PGconn *pg, const lp_id *anchor_rec, const lp_id *anchor_line,
                                 const double *centroid_override, int max_out, int want_exact_curves,
                                 TwinGame *out){
    if ((!anchor_line && !centroid_override) || max_out <= 0) return 0;
    double c4[4] = { 0, 0, 0, 0 };
    if (centroid_override) {
        memcpy(c4, centroid_override, sizeof c4);
    } else {
        uint8_t has_c = 0;
        coords_of(pg, anchor_line, 1, c4, &has_c);
        if (!has_c) return 0;
    }

    Args na = { 0 };
    arg_f64_bin(&na, c4[0]);
    arg_f64_bin(&na, c4[1]);
    arg_f64_bin(&na, c4[2]);
    arg_f64_bin(&na, c4[3]);
    char nerr[128] = "";
    PGresult *q = db_call_try(pg, LP_SQL_CHESS_NEIGHBORS4D_GEODESIC, &na, nerr, sizeof nerr);
    args_free(&na);
    if (!q) return 0;
    lp_id cand_lines[24];
    double cand_geo[24];
    int ncand = 0;
    if (PQresultStatus(q) == PGRES_TUPLES_OK) {
        int nr = PQntuples(q);
        for (int r = 0; r < nr && ncand < 24; r++) {
            if (PQgetisnull(q, r, 0) || PQgetlength(q, r, 0) != 16) continue;
            lp_id lid;
            memcpy(lid.b, PQgetvalue(q, r, 0), 16);
            if (anchor_line && lp_id_eq(&lid, anchor_line)) continue;
            cand_lines[ncand] = lid;
            cand_geo[ncand] = PQgetisnull(q, r, 1) ? 0.0 : col_f64(q, r, 1);
            ncand++;
        }
    }
    PQclear(q);
    if (!ncand) return 0;

    int nh = 0;
    int hub[48] = { 0 };
    Hold *h = holds_capped(pg, cand_lines, ncand, 4, 0, 2, hub, &nh);
    Load TL = { 0 };
    TL.rd = reader_new(pg);
    lp_idmap *seen_rec = lp_idmap_new();
    int rec_to_cand[64];
    size_t nrec = 0;
    for (int k = 0; k < nh && nrec < 64; k++) {
        if (h[k].claim || h[k].src < 0 || h[k].src >= ncand) continue;
        if (anchor_rec && lp_id_eq(&h[k].entity, anchor_rec)) continue;
        bool fr; lp_idmap_put(seen_rec, &h[k].entity, &fr);
        if (!fr) continue;
        lp_chess_game_add(&TL, &h[k].entity);
        rec_to_cand[nrec++] = h[k].src;
    }
    holds_free(h, nh);
    lp_idmap_free(seen_rec);
    if (!nrec) { lp_chess_load_free(&TL); return 0; }

    lp_chess_games_load_mode(pg, &TL, 2);
    Paths pl = { 0 };
    {
        lp_vec(lp_id) want_l = { 0 };
        for (size_t i = 0; i < TL.n; i++) if (TL.g[i].has_line) lp_push(&want_l, TL.g[i].line);
        fetch_line_paths_binary(pg, want_l.v, want_l.n, &pl);
        lp_vec_free(&want_l);
    }
    lp_idmap *rec_masks = lp_idmap_sized(sizeof(MaskWords));
    {
        lp_vec(lp_id) rids = { 0 };
        for (size_t i = 0; i < TL.n; i++) lp_push(&rids, TL.g[i].rec);
        fetch_masks_batch_tier(pg, rids.v, rids.n, 5, 7, rec_masks);
        lp_vec_free(&rids);
    }

    TwinGame tmp[64];
    size_t nt = 0;
    lp_idmap *seen_line = lp_idmap_new();
    for (size_t i = 0; i < TL.n && nt < 64; i++) {
        const Game *g = &TL.g[i];
        if (!g->has_meta || !g->has_line || !g->seat[0].has_name || !g->seat[1].has_name) continue;
        bool fr; lp_idmap_put(seen_line, &g->line, &fr);
        if (!fr) continue;
        int ci = rec_to_cand[i];
        TwinGame *t = &tmp[nt++];
        memset(t, 0, sizeof *t);
        t->rec_id = g->rec;
        t->line_id = g->line;
        t->geodesic = cand_geo[ci];
        t->frechet = -1.0;
        t->dtw = -1.0;
        t->hausdorff = -1.0;
        char *wn = reader_text(TL.rd, &g->seat[0].name, 120);
        char *bn = reader_text(TL.rd, &g->seat[1].name, 120);
        snprintf(t->white, sizeof t->white, "%s", wn ? wn : "");
        snprintf(t->black, sizeof t->black, "%s", bn ? bn : "");
        free(wn); free(bn);
        unsigned we = 0, be = 0;
        if (g->seat[0].has_elo && lp_chess_uint_from_reader(TL.rd, &g->seat[0].elo, &we)) t->white_elo = (int)we;
        if (g->seat[1].has_elo && lp_chess_uint_from_reader(TL.rd, &g->seat[1].elo, &be)) t->black_elo = (int)be;
        const char *rs = lp_chess_result_str(g);
        snprintf(t->result, sizeof t->result, "%s", rs ? rs : "*");
        char *dt = lp_chess_date_text(TL.rd, g);
        if (dt) { snprintf(t->date, sizeof t->date, "%s", dt); free(dt); }
        if (g->has_eco) {
            char *ec = reader_text(TL.rd, &g->eco, 12);
            if (ec) { snprintf(t->eco, sizeof t->eco, "%s", ec); free(ec); }
        }
        const Verts *lv = lp_chess_path_at(&pl, &g->line);
        t->plies = (lv && lv->n > 1) ? (int)(lv->n - 1) : 0;
        int64_t ms = lp_idmap_find(rec_masks, &g->rec);
        if (ms >= 0) {
            const MaskWords *mw = (const MaskWords *)lp_idmap_at(rec_masks, (size_t)ms);
            uint32_t gf = (uint32_t)((mw->w2 >> 14) & 0x3FFFFu);
            t->titled = (gf >> 17) & 1;
        }
        if (!t->titled && (t->white_elo >= 2500 || t->black_elo >= 2500)) t->titled = 1;
    }
    lp_idmap_free(seen_line);
    lp_idmap_free(rec_masks);
    lp_chess_paths_free(&pl);
    lp_chess_load_free(&TL);

    if (nt > 1) lp_sort(tmp, nt, sizeof(TwinGame), twin_cmp);
    size_t keep = nt < (size_t)max_out ? nt : (size_t)max_out;
    for (size_t i = 0; i < keep; i++) {
        out[i] = tmp[i];
        if (want_exact_curves && anchor_line) {
            Args ca = { 0 };
            arg_raw(&ca, anchor_line->b, 16);
            arg_raw(&ca, out[i].line_id.b, 16);
            char cerr[128] = "";
            PGresult *cq = db_call_try(pg, LP_SQL_CHESS_COMPARE_CURVES4D, &ca, cerr, sizeof cerr);
            args_free(&ca);
            if (cq && PQresultStatus(cq) == PGRES_TUPLES_OK && PQntuples(cq) >= 1) {
                if (!PQgetisnull(cq, 0, 0)) out[i].frechet = col_f64(cq, 0, 0);
                if (!PQgetisnull(cq, 0, 1)) out[i].dtw = col_f64(cq, 0, 1);
                if (!PQgetisnull(cq, 0, 2)) out[i].hausdorff = col_f64(cq, 0, 2);
            }
            if (cq) PQclear(cq);
        }
        if (out[i].frechet < 0.0) out[i].frechet = out[i].geodesic;
    }
    if (keep > 1 && want_exact_curves && anchor_line) lp_sort(out, keep, sizeof(TwinGame), twin_cmp);
    return keep;
}

/* ---- Plane 4: Multi-Witness Cross-Corpus Knowledge Bridge ---- */
typedef struct {
    char term[64];
    char relation[48];
    char witness[96];
    lp_id claim_id, obj_id;
    double rating;
    int stood;
} CorpusBridge;

static void collect_cross_corpus_bridges(PGconn *pg, Reader *rd, const char *const *terms, size_t nterms,
                                         lp_buf *o){
    lp_buf_cstr(o, "[");
    if (!nterms || !TX) { lp_buf_byte(o, ']'); return; }
    lp_id tids[14];
    const char *tnames[14];
    int nt = 0;
    for (size_t i = 0; i < nterms && nt < 14; i++) {
        if (!terms[i] || !*terms[i]) continue;
        if (lp_text_id(TX, terms[i], strlen(terms[i]), &tids[nt])) {
            tnames[nt] = terms[i];
            nt++;
        }
    }
    if (!nt) { lp_buf_byte(o, ']'); return; }

    static const char *const REL_NAMES[] = {
        "definition", "opening name", "hypernym", "synonym", "related word",
        "pronunciation", "HasSubEvent", "ObjectUse", "CapableOf", "UsedFor"
    };
    enum { N_RELS = (int)(sizeof(REL_NAMES) / sizeof(REL_NAMES[0])) };
    lp_id rel_ids[N_RELS];
    int rel_ok[N_RELS];
    for (int r = 0; r < N_RELS; r++)
        rel_ok[r] = lp_text_id(TX, REL_NAMES[r], strlen(REL_NAMES[r]), &rel_ids[r]);

    lp_id eng_id = { { 0 } }, enwiki_id = { { 0 } }, label_rel = { { 0 } }, wiki_rel = { { 0 } }, p9838_rel = { { 0 } };
    int has_eng    = lp_text_id(TX, "eng", 3, &eng_id);
    int has_enwiki = lp_text_id(TX, "enwiki", 6, &enwiki_id);
    int has_label  = lp_text_id(TX, "label", 5, &label_rel);
    int has_wiki   = lp_text_id(TX, "wikipedia", 9, &wiki_rel);
    int has_p9838  = lp_text_id(TX, "P9838", 5, &p9838_rel);

    CorpusBridge found[40];
    size_t nf = 0;
    lp_idmap *text_want = lp_idmap_new();
    lp_idmap *seen_obj = lp_idmap_new();

    /* ---- Hop A: Wikidata Chess via [Q-id, "label", [eng, term]] AND [Q-id, "P9838", ECO] ---- */
    lp_id qids[32];
    int qid_term[32];
    int nq = 0;
    lp_idmap *seen_q = lp_idmap_new();
    if (has_eng && has_label) {
        lp_id eng_pairs[14];
        for (int i = 0; i < nt; i++) {
            lp_id pair[2] = { eng_id, tids[i] };
            lp_id_compose(pair, 2, &eng_pairs[i]);
        }
        int nh = 0;
        Hold *h = holds_both(pg, eng_pairs, nt, &label_rel, &nh);
        int per_t[14] = { 0 };
        for (int k = 0; k < nh && nq < 32; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nt || per_t[h[k].src] >= 2) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (!lp_id_eq(&part[1], &label_rel) || !lp_id_eq(&part[2], &eng_pairs[h[k].src])) continue;
            bool fr; lp_idmap_put(seen_q, &part[0], &fr);
            if (!fr) continue;
            qids[nq] = part[0]; qid_term[nq] = h[k].src; per_t[h[k].src]++; nq++;
        }
        holds_free(h, nh);
    }
    if (has_p9838 && nq < 32) {
        int nh = 0;
        Hold *h = holds_both(pg, tids, nt, &p9838_rel, &nh);
        int per_t[14] = { 0 };
        for (int k = 0; k < nh && nq < 32; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nt || per_t[h[k].src] >= 2) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (!lp_id_eq(&part[1], &p9838_rel) || !lp_id_eq(&part[2], &tids[h[k].src])) continue;
            bool fr; lp_idmap_put(seen_q, &part[0], &fr);
            if (!fr) continue;
            qids[nq] = part[0]; qid_term[nq] = h[k].src; per_t[h[k].src]++; nq++;
        }
        holds_free(h, nh);
    }
    lp_idmap_free(seen_q);

    /* Resolve English Wikidata definitions ([Q-id, "definition", [eng, text]]) & enwiki sitelinks */
    if (nq > 0 && rel_ok[0] && has_eng) {
        int nh = 0;
        Hold *h = holds_both(pg, qids, nq, &rel_ids[0], &nh);
        lp_vec(lp_id) lv_ids = { 0 };
        int *h_idx = malloc((nh ? (size_t)nh : 1) * sizeof(int));
        int n_cand = 0;
        for (int k = 0; k < nh; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nq) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (!lp_id_eq(&part[0], &qids[h[k].src]) || !lp_id_eq(&part[1], &rel_ids[0])) continue;
            lp_push(&lv_ids, part[2]);
            h_idx[n_cand++] = k;
        }
        Paths lvp = { 0 }; lp_chess_paths_init(&lvp);
        if (lv_ids.n) fetch_paths_tier_binary(pg, lv_ids.v, lv_ids.n, 2, 4, &lvp);
        int per_t[14] = { 0 };
        for (int ci = 0; ci < n_cand && nf < 40; ci++) {
            const Verts *v = lp_chess_path_at(&lvp, &lv_ids.v[ci]);
            if (!v || v->n != 2 || !lp_id_eq(&v->id[0], &eng_id)) continue;
            int k = h_idx[ci];
            int ti = qid_term[h[k].src];
            if (per_t[ti] >= 1) continue;
            bool fr; lp_idmap_put(seen_obj, &v->id[1], &fr);
            if (!fr) continue;
            per_t[ti]++;
            CorpusBridge *cb = &found[nf++];
            memset(cb, 0, sizeof *cb);
            snprintf(cb->term, sizeof cb->term, "%s", tnames[ti]);
            snprintf(cb->relation, sizeof cb->relation, "Wikidata definition");
            cb->claim_id = h[k].entity;
            cb->obj_id = v->id[1];
            cb->rating = h[k].stood ? h[k].r.rating : 0.0;
            cb->stood = h[k].stood;
            lp_idmap_put(text_want, &v->id[1], NULL);
        }
        lp_chess_paths_free(&lvp);
        lp_vec_free(&lv_ids);
        free(h_idx);
        holds_free(h, nh);
    }
    if (nq > 0 && has_wiki && has_enwiki && nf < 40) {
        int nh = 0;
        Hold *h = holds_both(pg, qids, nq, &wiki_rel, &nh);
        lp_vec(lp_id) sv_ids = { 0 };
        int *h_idx = malloc((nh ? (size_t)nh : 1) * sizeof(int));
        int n_cand = 0;
        for (int k = 0; k < nh; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nq) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (!lp_id_eq(&part[0], &qids[h[k].src]) || !lp_id_eq(&part[1], &wiki_rel)) continue;
            lp_push(&sv_ids, part[2]);
            h_idx[n_cand++] = k;
        }
        Paths svp = { 0 }; lp_chess_paths_init(&svp);
        if (sv_ids.n) fetch_paths_tier_binary(pg, sv_ids.v, sv_ids.n, 2, 4, &svp);
        int per_t[14] = { 0 };
        for (int ci = 0; ci < n_cand && nf < 40; ci++) {
            const Verts *v = lp_chess_path_at(&svp, &sv_ids.v[ci]);
            if (!v || v->n != 2 || !lp_id_eq(&v->id[0], &enwiki_id)) continue;
            int k = h_idx[ci];
            int ti = qid_term[h[k].src];
            if (per_t[ti] >= 1) continue;
            bool fr; lp_idmap_put(seen_obj, &v->id[1], &fr);
            if (!fr) continue;
            per_t[ti]++;
            CorpusBridge *cb = &found[nf++];
            memset(cb, 0, sizeof *cb);
            snprintf(cb->term, sizeof cb->term, "%s", tnames[ti]);
            snprintf(cb->relation, sizeof cb->relation, "Wikipedia (en)");
            cb->claim_id = h[k].entity;
            cb->obj_id = v->id[1];
            cb->rating = h[k].stood ? h[k].r.rating : 0.0;
            cb->stood = h[k].stood;
            lp_idmap_put(text_want, &v->id[1], NULL);
        }
        lp_chess_paths_free(&svp);
        lp_vec_free(&sv_ids);
        free(h_idx);
        holds_free(h, nh);
    }

    /* ---- Hop B: Direct definitions, Roget/ConceptNet/Wiktionary relations & 2-hop CILI/WordNet ---- */
    lp_id concepts[64];
    int concept_term[64];
    int nc = 0;
    lp_idmap *seen_concept = lp_idmap_new();
    if (rel_ok[0]) {
        int nh = 0;
        Hold *h = holds_both(pg, tids, nt, &rel_ids[0], &nh);
        int per_term_d[14] = { 0 };
        for (int k = 0; k < nh && nf < 40; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nt || per_term_d[h[k].src] >= 1) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (!lp_id_eq(&part[0], &tids[h[k].src]) || !lp_id_eq(&part[1], &rel_ids[0])) continue;
            bool fr; lp_idmap_put(seen_obj, &part[2], &fr);
            if (!fr) continue;
            per_term_d[h[k].src]++;
            CorpusBridge *cb = &found[nf++];
            memset(cb, 0, sizeof *cb);
            snprintf(cb->term, sizeof cb->term, "%s", tnames[h[k].src]);
            snprintf(cb->relation, sizeof cb->relation, "definition");
            cb->claim_id = h[k].entity;
            cb->obj_id = part[2];
            cb->rating = h[k].stood ? h[k].r.rating : 0.0;
            cb->stood = h[k].stood;
            lp_idmap_put(text_want, &part[2], NULL);
        }
        holds_free(h, nh);
    }
    {
        int nh = 0;
        int hub[28] = { 0 };
        Hold *h = holds_capped(pg, tids, nt, 160, 1, 1, hub, &nh);
        int per_term_c[14] = { 0 }, per_term_r[14] = { 0 };
        for (int k = 0; k < nh; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nt) continue;
            lp_id part[4];
            size_t np = lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 4);
            if (np == 2 && lp_id_eq(&part[1], &tids[h[k].src]) && per_term_c[h[k].src] < 3 && nc < 64) {
                bool fr; lp_idmap_put(seen_concept, &part[0], &fr);
                if (fr) {
                    concepts[nc] = part[0];
                    concept_term[nc] = h[k].src;
                    per_term_c[h[k].src]++;
                    nc++;
                }
            } else if (np == 3 && nf < 40 && per_term_r[h[k].src] < 2) {
                int matched_r = -1;
                for (int r = 1; r < N_RELS; r++)
                    if (rel_ok[r] && lp_id_eq(&part[1], &rel_ids[r])) { matched_r = r; break; }
                if (matched_r >= 0) {
                    int subj_match = lp_id_eq(&part[0], &tids[h[k].src]);
                    int obj_match  = (matched_r != 1) && lp_id_eq(&part[2], &tids[h[k].src]);
                    if (subj_match || obj_match) {
                        const lp_id *other = subj_match ? &part[2] : &part[0];
                        bool fr; lp_idmap_put(seen_obj, other, &fr);
                        if (fr) {
                            per_term_r[h[k].src]++;
                            CorpusBridge *cb = &found[nf++];
                            memset(cb, 0, sizeof *cb);
                            snprintf(cb->term, sizeof cb->term, "%s", tnames[h[k].src]);
                            snprintf(cb->relation, sizeof cb->relation, "%s", REL_NAMES[matched_r]);
                            cb->claim_id = h[k].entity;
                            cb->obj_id = *other;
                            cb->rating = h[k].stood ? h[k].r.rating : 0.0;
                            cb->stood = h[k].stood;
                            lp_idmap_put(text_want, other, NULL);
                        }
                    }
                }
            }
        }
        holds_free(h, nh);
    }
    lp_idmap_free(seen_concept);

    /* Hop 2: resolve definitions on CILI/WordNet concepts linked to our observed chess terms. */
    if (nc > 0 && rel_ok[0] && nf < 40) {
        int nh = 0;
        Hold *h = holds_both(pg, concepts, nc, &rel_ids[0], &nh);
        int per_term_def[14] = { 0 };
        for (int k = 0; k < nh && nf < 40; k++) {
            if (!h[k].claim || h[k].src < 0 || h[k].src >= nc) continue;
            int ti = concept_term[h[k].src];
            if (per_term_def[ti] >= 1) continue;
            lp_id part[3];
            if (lp_path_ids(h[k].path, (size_t)h[k].path_len, part, 3) != 3) continue;
            if (!lp_id_eq(&part[0], &concepts[h[k].src]) || !lp_id_eq(&part[1], &rel_ids[0])) continue;
            bool fr; lp_idmap_put(seen_obj, &part[2], &fr);
            if (!fr) continue;
            per_term_def[ti]++;
            CorpusBridge *cb = &found[nf++];
            memset(cb, 0, sizeof *cb);
            snprintf(cb->term, sizeof cb->term, "%s", tnames[ti]);
            snprintf(cb->relation, sizeof cb->relation, "definition (via CILI)");
            cb->claim_id = h[k].entity;
            cb->obj_id = part[2];
            cb->rating = h[k].stood ? h[k].r.rating : 0.0;
            cb->stood = h[k].stood;
            lp_idmap_put(text_want, &part[2], NULL);
        }
        holds_free(h, nh);
    }
    lp_idmap_free(seen_obj);

    if (!nf) { lp_idmap_free(text_want); lp_buf_byte(o, ']'); return; }

    /* Resolve top witness per claim via walk.h attested() (contract LP_SQL_ATTESTED). */
    typedef struct { lp_id wit; double trust, score; } TopWit;
    lp_idmap *claim_wit = lp_idmap_sized(sizeof(TopWit));
    {
        lp_id cids[40];
        for (size_t i = 0; i < nf; i++) cids[i] = found[i].claim_id;
        int natt = 0;
        Attested *att = attested(pg, cids, (int)nf, &natt, NULL);
        for (int k = 0; k < natt; k++) {
            if (!att[k].witness) continue;
            bool fr = false;
            size_t at = lp_idmap_put(claim_wit, &att[k].claim, &fr);
            TopWit *tw = (TopWit *)lp_idmap_at(claim_wit, at);
            if (fr || att[k].trust > tw->trust || (att[k].trust == tw->trust && att[k].score > tw->score)) {
                tw->wit = att[k].trunk;
                tw->trust = att[k].trust;
                tw->score = att[k].score;
            }
        }
        free(att);
    }

    if (lp_idmap_count(text_want))
        reader_prefetch(rd, lp_idmap_keys(text_want), lp_idmap_count(text_want), 320);
    lp_idmap_free(text_want);

    int emitted = 0;
    for (size_t i = 0; i < nf; i++) {
        char *txt = reader_text(rd, &found[i].obj_id, 300);
        if (!txt || !*txt) { free(txt); continue; }
        char wit_name[96] = "Substrate witness";
        int64_t wi = lp_idmap_find(claim_wit, &found[i].claim_id);
        if (wi >= 0) {
            const lp_id *wid = &((const TopWit *)lp_idmap_at(claim_wit, (size_t)wi))->wit;
            lp_id wparts[2];
            if (reader_parts(rd, wid, wparts, 2) >= 1) {
                char *wn = reader_text(rd, &wparts[0], 90);
                if (wn && *wn) snprintf(wit_name, sizeof wit_name, "%s", wn);
                free(wn);
            }
        }
        char chex[33];
        api_hex_id(&found[i].claim_id, chex);
        if (emitted++) lp_buf_byte(o, ',');
        lp_buf_cstr(o, "{\"plane\":4,\"term\":"); lp_chess_emit_str(o, found[i].term);
        lp_buf_cstr(o, ",\"relation\":"); lp_chess_emit_str(o, found[i].relation);
        lp_buf_cstr(o, ",\"witness\":"); lp_chess_emit_str(o, wit_name);
        lp_buf_cstr(o, ",\"text\":"); lp_chess_emit_str(o, txt);
        lp_buf_fmt(o, ",\"claim_id\":\"%s\"", chex);
        if (found[i].stood) lp_buf_fmt(o, ",\"rating\":%.1f", found[i].rating);
        else lp_buf_cstr(o, ",\"rating\":null");
        lp_buf_byte(o, '}');
        free(txt);
    }
    lp_idmap_free(claim_wit);
    lp_buf_byte(o, ']');
}

/* ---- Shared motif & trajectory analysis helpers ---- */
typedef struct {
    int forks, pins, skewers, discovered, checks, king_ring, back_rank;
    int passed_pawn, promo_threat, open_rook, seventh_rook, bishop_pair, connected_rooks, king_exposed;
} SideMotifCounts;

typedef struct {
    int moves, hanging, blunders, sacrifices, craft;
} PhaseStats;

static void tally_side_motifs(uint64_t w1, int is_white, SideMotifCounts *m){
    if (w1_side(w1, is_white, 9))  m->forks++;
    if (w1_side(w1, is_white, 10)) m->pins++;
    if (w1_side(w1, is_white, 11)) m->skewers++;
    if (w1_side(w1, is_white, 12)) m->discovered++;
    if (w1_side(w1, is_white, 8))  m->checks++;
    if (w1_side(w1, is_white, 13)) m->king_ring++;
    if (w1_side(w1, is_white, 15)) m->back_rank++;
    if (w1_side(w1, is_white, 6))  m->passed_pawn++;
    if (w1_side(w1, is_white, 7))  m->promo_threat++;
    if (w1_side(w1, is_white, 17)) m->open_rook++;
    if (w1_side(w1, is_white, 18)) m->seventh_rook++;
    if (w1_side(w1, is_white, 5))  m->bishop_pair++;
    if (w1_side(w1, is_white, 21)) m->connected_rooks++;
    if (w1_side(w1, is_white, 22)) m->king_exposed++;
}

static void emit_motif_counts(lp_buf *o, const SideMotifCounts *m){
    lp_buf_fmt(o,
        "{\"forks\":%d,\"pins\":%d,\"skewers\":%d,\"discovered_attacks\":%d,"
        "\"checks\":%d,\"king_ring_attacks\":%d,\"back_rank_threats\":%d,"
        "\"passed_pawn_plies\":%d,\"promo_threats\":%d,\"open_file_rook_plies\":%d,"
        "\"seventh_rank_rook_plies\":%d,\"bishop_pair_plies\":%d,\"connected_rooks_plies\":%d,"
        "\"king_exposed_plies\":%d}",
        m->forks, m->pins, m->skewers, m->discovered,
        m->checks, m->king_ring, m->back_rank,
        m->passed_pawn, m->promo_threat, m->open_rook,
        m->seventh_rook, m->bishop_pair, m->connected_rooks, m->king_exposed);
}

static void emit_phase_stats(lp_buf *o, const PhaseStats *p){
    lp_buf_fmt(o,
        "{\"moves\":%d,\"hanging\":%d,\"blunders\":%d,\"sacrifices\":%d,"
        "\"hanging_rate\":%.4f,\"blunder_rate\":%.4f,\"craft_density\":%.3f}",
        p->moves, p->hanging, p->blunders, p->sacrifices,
        p->moves ? (double)p->hanging / p->moves : 0.0,
        p->moves ? (double)p->blunders / p->moves : 0.0,
        p->moves ? (double)p->craft / p->moves : 0.0);
}

static int piece_count_bd(const Bd *b){
    int n = 0;
    for (int s = 0; s < 64; s++) if (b->sq[s]) n++;
    return n;
}

static int material_lead_of(uint64_t w1, int side_white){
    int sa = w1_side(w1, side_white, 23);
    int oa = w1_side(w1, !side_white, 23);
    return sa ? 1 : (oa ? -1 : 0);
}

/* Classify whether a hanging piece left by `mover_white` at ply `k` (1..nply) was:
 *   +1 = Verified Forcing Sacrifice (strict multi-ply material deficit during a forcing attack
 *        that converts to checkmate or swings back to winning within 6 plies — excludes 1-ply trades)
 *   -1 = Verified Uncompensated Blunder (material worsens within 2 plies or stays down without forcing mate)
 *    0 = Unpunished tactical slip (opponent didn't convert; still recorded as hanging_left) */
static int classify_hanging_ply(const uint64_t *w1_arr, size_t nply, size_t k, int mover_white){
    uint64_t wk = w1_arr[k];
    int forcing = w1_side(wk, mover_white, 8) || w1_side(wk, mover_white, 13)
               || w1_side(wk, mover_white, 15) || w1_side(wk, mover_white, 12);
    int lead_before = (k > 1) ? material_lead_of(w1_arr[k - 1], mover_white) : 0;
    int lead_now = material_lead_of(wk, mover_white);
    int lead_k1 = (k + 1 <= nply) ? material_lead_of(w1_arr[k + 1], mover_white) : lead_now;
    int lead_k2 = (k + 2 <= nply) ? material_lead_of(w1_arr[k + 2], mover_white) : lead_k1;
    /* True sacrifice: mover is strictly down material AFTER opponent's reply (k+1 AND k+2, not a 1-ply trade!),
     * launched a forcing attack, and either delivers checkmate or turns the lead strictly positive within 8 plies. */
    if (forcing && lead_k1 < 0 && lead_k2 < 0) {
        size_t win_end = (k + 8 <= nply) ? (k + 8) : nply;
        for (size_t j = k + 2; j <= win_end; j++) {
            if ((w1_state(w1_arr[j], 4) && ((j % 2 == 1) == mover_white)) ||
                (j >= k + 3 && material_lead_of(w1_arr[j], mover_white) > 0))
                return 1;
        }
    }
    /* Immediate mate threat on next own move while hanging a piece (genuine mating sacrifice) */
    if (forcing && lead_now <= 0 && k + 2 <= nply && w1_state(w1_arr[k + 2], 4)) return 1;

    int lead_after = lead_now;
    if (lead_k1 < lead_after) lead_after = lead_k1;
    if (lead_k2 < lead_after) lead_after = lead_k2;
    if (lead_after < lead_before || (lead_after < 0 && !forcing)) return -1;
    return 0;
}

/* Did `punisher_white` punish an opponent hanging piece left at ply `k` on ply `k+1`? */
static int punished_hanging_ply(const uint64_t *w1_arr, size_t nply, size_t k, int punisher_white){
    if (k + 1 > nply) return 0;
    int lead_before = material_lead_of(w1_arr[k], punisher_white);
    int lead_next = material_lead_of(w1_arr[k + 1], punisher_white);
    if (lead_next > lead_before) return 1;
    if (w1_state(w1_arr[k + 1], 4)) return 1; /* checkmate on next move! */
    /* If opponent's hanging piece disappeared on ply k+1 while punisher stayed ahead or checked */
    if (!w1_side(w1_arr[k + 1], !punisher_white, 14) && (lead_next > 0 || w1_side(w1_arr[k + 1], punisher_white, 8)))
        return 1;
    return 0;
}

static void emit_ply_motifs(lp_buf *o, uint64_t w1, int mover_white){
    static const struct { int slot; const char *name; } M[] = {
        { 9, "fork" }, { 10, "pin" }, { 11, "skewer" }, { 12, "discovered_attack" },
        { 8, "check" }, { 13, "king_ring_attack" }, { 15, "back_rank_threat" },
        { 6, "passed_pawn" }, { 7, "promo_threat" }, { 18, "seventh_rank_rook" },
        { 17, "open_file_rook" }, { 5, "bishop_pair" }
    };
    lp_buf_byte(o, '[');
    int first = 1;
    if (w1_state(w1, 4)) { lp_buf_cstr(o, "\"checkmate\""); first = 0; }
    else if (w1_state(w1, 5)) { lp_buf_cstr(o, "\"stalemate\""); first = 0; }
    for (size_t i = 0; i < sizeof(M) / sizeof(M[0]); i++) {
        if (w1_side(w1, mover_white, M[i].slot)) {
            lp_buf_fmt(o, "%s\"%s\"", first ? "" : ",", M[i].name);
            first = 0;
        }
    }
    if (w1_side(w1, !mover_white, 22))
        lp_buf_fmt(o, "%s\"opp_king_exposed\"", first ? "" : ",");
    lp_buf_byte(o, ']');
}

/* ---- Plane 4: Batched substrate Glicko-2 continuation consensus across in-theory plies ---- */
typedef struct {
    int probed;
    int64_t played_games, best_games;
    double played_rating, best_rating;
    int played_rank;          /* 1 = top consensus move, 2..N, or 0 if unattested */
    char best_san[16];
} PlyConsensus;

/* One batched GIN probe over rated tier=4 game lines holding the game's in-theory positions
 * (pos_df >= 2). Aggregates Glicko-2 standings per legal continuation from mover's perspective. */
static void probe_game_consensus_batch(PGconn *pg, const Bd *boards, const lp_id *pos_ids,
                                       const int64_t *pos_df, size_t nply, PlyConsensus *out_arr){
    if (!boards || !pos_ids || !nply) return;
    size_t max_p = nply < 24 ? nply : 24;
    lp_id parents[24];
    size_t parent_ply[24];
    int np = 0;
    for (size_t i = 1; i <= max_p && np < 18; i++) {
        if (pos_df[i - 1] < 2) continue;
        parents[np] = pos_ids[i - 1];
        parent_ply[np] = i;
        np++;
    }
    if (!np) return;

    int nh = 0;
    int hub[48] = { 0 };
    Hold *h = holds_capped(pg, parents, np, 300, 1, 1, hub, &nh);
    if (!nh) { holds_free(h, nh); return; }

    /* Group returned holds by parent slot (h is sorted, but scan cleanly by h[k].src) */
    for (int pi = 0; pi < np; pi++) {
        size_t ply = parent_ply[pi];
        const Bd *before = &boards[ply - 1];
        int white_to_move = (before->side == 0);
        Mv all[LP_CHESS_MOVES];
        int nall = lp_chess_gen(before, all);
        if (nall <= 0 || nall > 256) continue;

        lp_idmap *child_idx = lp_idmap_sized(sizeof(int));
        char child_san[256][16];
        int played_idx = -1;
        for (int m = 0; m < nall; m++) {
            Bd nb = *before;
            lp_chess_make(&nb, &all[m]);
            lp_id cid;
            lp_chess_id_position(&nb, &cid);
            int chk = lp_chess_in_check(&nb, nb.side);
            lp_chess_san_of(before, &all[m], all, nall, chk, child_san[m]);
            bool fr; size_t sl = lp_idmap_put(child_idx, &cid, &fr);
            if (fr) *(int *)lp_idmap_at(child_idx, sl) = m;
            if (lp_id_eq(&cid, &pos_ids[ply])) played_idx = m;
        }

        int64_t g_cnt[256] = { 0 };
        double r_sum[256] = { 0 };
        int64_t r_wt[256] = { 0 };
        for (int k = 0; k < nh; k++) {
            if (h[k].src != pi || !h[k].stood || h[k].tier != 4) continue;
            Verts v = lp_chess_verts_of(h[k].path, (size_t)h[k].path_len);
            if (v.n >= 2) {
                for (size_t vi = 0; vi + 1 < v.n; vi++) {
                    if (!lp_id_eq(&v.id[vi], &parents[pi])) continue;
                    int64_t csl = lp_idmap_find(child_idx, &v.id[vi + 1]);
                    if (csl >= 0) {
                        int ci = *(const int *)lp_idmap_at(child_idx, (size_t)csl);
                        int64_t w = h[k].matches > 0 ? h[k].matches : 1;
                        double sr = white_to_move ? h[k].r.rating : (3000.0 - h[k].r.rating);
                        g_cnt[ci] += w;
                        r_sum[ci] += sr * (double)w;
                        r_wt[ci]  += w;
                    }
                    break;
                }
            }
            lp_chess_verts_free(&v);
        }
        lp_idmap_free(child_idx);

        int best_i = -1;
        double best_r = -1e9;
        for (int m = 0; m < nall; m++) {
            if (r_wt[m] <= 0) continue;
            double avg_r = r_sum[m] / (double)r_wt[m];
            if (best_i < 0 || avg_r > best_r || (avg_r == best_r && g_cnt[m] > g_cnt[best_i])) {
                best_i = m; best_r = avg_r;
            }
        }
        if (best_i >= 0) {
            PlyConsensus *pc = &out_arr[ply];
            pc->probed = 1;
            pc->best_games = g_cnt[best_i];
            pc->best_rating = best_r;
            snprintf(pc->best_san, sizeof pc->best_san, "%s", child_san[best_i]);
            if (played_idx >= 0 && r_wt[played_idx] > 0) {
                pc->played_games = g_cnt[played_idx];
                pc->played_rating = r_sum[played_idx] / (double)r_wt[played_idx];
                int rank = 1;
                for (int m = 0; m < nall; m++) {
                    if (m == played_idx || r_wt[m] <= 0) continue;
                    double mr = r_sum[m] / (double)r_wt[m];
                    if (mr > pc->played_rating || (mr == pc->played_rating && g_cnt[m] > pc->played_games))
                        rank++;
                }
                pc->played_rank = rank;
            }
        }
    }
    holds_free(h, nh);
}

/* ============================================================================
 * POST /v1/chess_game_audit { "id": "<32-hex>" }
 * ============================================================================ */
void on_chess_game_audit(int c, const char *body){
    char hexin[64];
    if (!api_jstr(body, "id", hexin, sizeof hexin) || !api_valid_id(hexin)) {
        api_http(c, 400, "{\"error\":\"id: a game record's 32-hex ID\"}");
        return;
    }
    if (!lp_chess_fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }
    lp_id id; lp_id_unhex(hexin, &id);
    {
        int nh = 0; Hold *h = paths_of(pg, &id, 1, &nh); holds_free(h, nh);
        if (!nh) { api_http(c, 404, "{\"error\":\"id: no record\"}"); return; }
    }

    lp_chess_opening_book_ensure(pg);

    Load L = { 0 }; L.rd = reader_new(pg);
    Game *g = lp_chess_game_add(&L, &id);
    lp_chess_games_load_mode(pg, &L, 2);
    g = &L.g[0];
    Paths lines = { 0 };
    if (g->has_line) fetch_line_paths_binary(pg, &g->line, 1, &lines);

    Replay r = { 0 };
    Bd *boards = NULL;
    if (g->replays) lp_chess_game_replay_boards(pg, &L, &lines, g, &r, &boards);

    int term_slot = -1, speed_slot = -1, strength_slot = -1;
    uint32_t game_flags = 0;
    lp_chess_read_record_mask_slots(pg, &g->rec, &term_slot, &speed_slot, &strength_slot, &game_flags);

    size_t nply = r.n;
    int *clk_ds = calloc(nply ? nply : 1, sizeof(int));
    if (r.complete && nply) lp_chess_clocks_read_ds(pg, L.rd, g, clk_ds, nply);

    lp_id *pos_ids = calloc(nply + 1, sizeof(lp_id));
    if (boards) {
        lp_chess_id_position(&boards[0], &pos_ids[0]);
        for (size_t i = 0; i < nply; i++) pos_ids[i + 1] = r.p[i].position;
    }
    int64_t *pos_df = calloc(nply + 1, sizeof(int64_t));
    double *pos_bits = calloc(nply + 1, sizeof(double));
    if (boards && nply > 0) fetch_salience_batch(pg, pos_ids, nply + 1, pos_df, pos_bits);

    int opening_ply = -1;
    const LpOpeningEntry *deep_op = (boards && nply > 0)
        ? lp_chess_opening_deepest(pos_ids, nply + 1, &opening_ply)
        : NULL;

    /* Game line's own Glicko-2 standing in consensus */
    lp_rating line_r = { 0 }; int64_t line_matches = 0; uint8_t has_line_r = 0;
    if (g->has_line) standings_ids_of(pg, &g->line, 1, &line_r, &line_matches, &has_line_r);

    uint64_t *w1_arr = calloc(nply + 1, sizeof(uint64_t));
    double *rad4 = calloc(nply + 1, sizeof(double));
    double *step4 = calloc(nply + 1, sizeof(double));
    int *tb_cov = calloc(nply + 1, sizeof(int));
    int *tb_wdl = calloc(nply + 1, sizeof(int));
    int *tb_dtz = calloc(nply + 1, sizeof(int));
    int *tb_drop = calloc(nply + 1, sizeof(int));
    int *think_ds = calloc(nply ? nply : 1, sizeof(int));
    int *hang_class = calloc(nply + 1, sizeof(int));
    int *punished_arr = calloc(nply + 1, sizeof(int));
    PlyConsensus *cons_arr = calloc(nply + 1, sizeof(PlyConsensus));
    for (size_t i = 0; i < (nply ? nply : 1); i++) think_ds[i] = -1;

    LpTablebase *tb = lp_tablebase_shared();
    double prev_c[4] = { 0, 0, 0, 0 };
    int has_prev_c = 0;
    double sum_rad = 0.0, min_rad = 2.0, max_step = 0.0, total_len4 = 0.0;
    int max_step_ply = 0, rad_cnt = 0;

    if (boards) {
        for (size_t i = 0; i <= nply; i++) {
            lp_mask256 fm = lp_chess_board_form_mask(&boards[i]);
            w1_arr[i] = fm.w[1];
            lp_coord co;
            if (lp_chess_coord_position(&boards[i], &co, NULL)) {
                double c4[4] = {
                    (double)co.m[0] / LP_FIXED_ONE, (double)co.m[1] / LP_FIXED_ONE,
                    (double)co.m[2] / LP_FIXED_ONE, (double)co.m[3] / LP_FIXED_ONE
                };
                double rad = sqrt(c4[0]*c4[0] + c4[1]*c4[1] + c4[2]*c4[2] + c4[3]*c4[3]);
                rad4[i] = rad;
                sum_rad += rad;
                if (rad < min_rad) min_rad = rad;
                rad_cnt++;
                if (has_prev_c) {
                    double dx = c4[0]-prev_c[0], dy = c4[1]-prev_c[1], dz = c4[2]-prev_c[2], dm = c4[3]-prev_c[3];
                    double st = sqrt(dx*dx + dy*dy + dz*dz + dm*dm);
                    step4[i] = st;
                    total_len4 += st;
                    if (st > max_step) { max_step = st; max_step_ply = (int)i; }
                }
                memcpy(prev_c, c4, sizeof prev_c);
                has_prev_c = 1;
            }
            if (tb && piece_count_bd(&boards[i]) <= 5) {
                int wdl = 0, dtz = 0;
                if (lp_tablebase_dtz(tb, &boards[i], &wdl, &dtz)) {
                    tb_cov[i] = 1; tb_wdl[i] = wdl; tb_dtz[i] = dtz;
                }
            }
        }
    }

    /* Plane 4: One batched substrate Glicko-2 continuation probe over rated tier=4 lines */
    int cons_probed = 0, w_top1 = 0, b_top1 = 0, w_top3 = 0, b_top3 = 0, w_cons_n = 0, b_cons_n = 0;
    double w_cons_sum = 0.0, b_cons_sum = 0.0;
    if (boards && nply > 0) {
        probe_game_consensus_batch(pg, boards, pos_ids, pos_df, nply, cons_arr);
        for (size_t i = 1; i <= nply; i++) {
            if (!cons_arr[i].probed) continue;
            cons_probed++;
            if (cons_arr[i].played_rank > 0) {
                if (r.p[i - 1].white_moved) {
                    w_cons_n++; w_cons_sum += cons_arr[i].played_rating;
                    if (cons_arr[i].played_rank == 1) w_top1++;
                    if (cons_arr[i].played_rank <= 3) w_top3++;
                } else {
                    b_cons_n++; b_cons_sum += cons_arr[i].played_rating;
                    if (cons_arr[i].played_rank == 1) b_top1++;
                    if (cons_arr[i].played_rank <= 3) b_top3++;
                }
            }
        }
    }

    int w_moves = 0, b_moves = 0, w_hang = 0, b_hang = 0;
    int w_blunders = 0, b_blunders = 0, w_sacs = 0, b_sacs = 0;
    int w_punished = 0, b_punished = 0;
    int w_ahead = 0, b_ahead = 0, eq_plies = 0, lead_changes = 0, last_lead = 0;
    int eg_plies = 0, syz_plies = 0, tac_plies = 0, tb_drops_w = 0, tb_drops_b = 0;
    int novelty_ply = 0;
    double sum_bits = 0.0, peak_bits = 0.0;
    SideMotifCounts wm = { 0 }, bm = { 0 };
    PhaseStats w_ph[3] = { { 0 } }, b_ph[3] = { { 0 } };
    long long w_think_sum = 0, b_think_sum = 0, w_tac_think_sum = 0, b_tac_think_sum = 0;
    int w_think_n = 0, b_think_n = 0, w_tac_think_n = 0, b_tac_think_n = 0;
    int w_min_clk = INT_MAX, b_min_clk = INT_MAX, w_tt = 0, b_tt = 0;
    int last_w_clk = -1, last_b_clk = -1;

    for (size_t i = 1; i <= nply; i++) {
        uint64_t w1 = w1_arr[i];
        int wmvd = r.p[i - 1].white_moved;
        int pb = phase_bucket(w1_phase(w1));
        PhaseStats *ps = wmvd ? &w_ph[pb] : &b_ph[pb];
        ps->moves++;
        if (wmvd) {
            w_moves++;
            if (w1_white(w1, 14)) {
                w_hang++; ps->hanging++;
                int hc = classify_hanging_ply(w1_arr, nply, i, 1);
                hang_class[i] = hc;
                if (hc < 0) { w_blunders++; ps->blunders++; }
                else if (hc > 0) { w_sacs++; ps->sacrifices++; }
                if (punished_hanging_ply(w1_arr, nply, i, 0)) { b_punished++; punished_arr[i] = 1; }
            }
            tally_side_motifs(w1, 1, &wm);
        } else {
            b_moves++;
            if (w1_black(w1, 14)) {
                b_hang++; ps->hanging++;
                int hc = classify_hanging_ply(w1_arr, nply, i, 0);
                hang_class[i] = hc;
                if (hc < 0) { b_blunders++; ps->blunders++; }
                else if (hc > 0) { b_sacs++; ps->sacrifices++; }
                if (punished_hanging_ply(w1_arr, nply, i, 1)) { w_punished++; punished_arr[i] = 1; }
            }
            tally_side_motifs(w1, 0, &bm);
        }
        int lead = material_lead_of(w1, 1);
        if (lead > 0) w_ahead++;
        else if (lead < 0) b_ahead++;
        else eq_plies++;
        if (lead != 0 && last_lead != 0 && lead != last_lead) lead_changes++;
        if (lead != 0) last_lead = lead;

        unsigned ph = w1_phase(w1);
        if (ph >= 3u) eg_plies++;
        if (ph == 4u || ph == 5u) syz_plies++;
        int is_sharp = w1_white(w1, 9) || w1_black(w1, 9) || w1_white(w1, 10) || w1_black(w1, 10)
                    || w1_white(w1, 11) || w1_black(w1, 11) || w1_white(w1, 12) || w1_black(w1, 12)
                    || w1_white(w1, 13) || w1_black(w1, 13) || w1_white(w1, 14) || w1_black(w1, 14);
        if (is_sharp) tac_plies++;

        if (tb_cov[i - 1] && tb_cov[i]) {
            int before_for_mover = tb_wdl[i - 1];
            int after_for_mover = -tb_wdl[i];
            if ((before_for_mover > 0 && after_for_mover <= 0) || (before_for_mover == 0 && after_for_mover < 0)) {
                tb_drop[i] = 1;
                if (wmvd) tb_drops_w++; else tb_drops_b++;
            }
        }
        if (!novelty_ply && pos_df[i] <= 1) novelty_ply = (int)i;
        sum_bits += pos_bits[i];
        if (pos_bits[i] > peak_bits) peak_bits = pos_bits[i];

        int ck = clk_ds[i - 1];
        if (ck >= 0) {
            if (wmvd) {
                if (ck < w_min_clk) w_min_clk = ck;
                if (ck < 300) w_tt++;
                if (last_w_clk >= 0) {
                    int td = last_w_clk - ck; if (td < 0) td = 0;
                    think_ds[i - 1] = td; w_think_sum += td; w_think_n++;
                    if (is_sharp) { w_tac_think_sum += td; w_tac_think_n++; }
                }
                last_w_clk = ck;
            } else {
                if (ck < b_min_clk) b_min_clk = ck;
                if (ck < 300) b_tt++;
                if (last_b_clk >= 0) {
                    int td = last_b_clk - ck; if (td < 0) td = 0;
                    think_ds[i - 1] = td; b_think_sum += td; b_think_n++;
                    if (is_sharp) { b_tac_think_sum += td; b_tac_think_n++; }
                }
                last_b_clk = ck;
            }
        }
    }

    int final_w_ahead = nply > 0 ? w1_white(w1_arr[nply], 23) : 0;
    int final_b_ahead = nply > 0 ? w1_black(w1_arr[nply], 23) : 0;
    int board_mate = nply > 0 ? w1_state(w1_arr[nply], 4) : 0;
    int board_stale = nply > 0 ? w1_state(w1_arr[nply], 5) : 0;
    int is_untimed = (speed_slot < 0 && !g->has_clocks);
    int is_flag_while_down = (term_slot == 7) &&
        ((g->res_cp == '1' && final_b_ahead) || (g->res_cp == '0' && final_w_ahead));
    int comeback_plies = (g->res_cp == '1') ? b_ahead : (g->res_cp == '0' ? w_ahead : 0);

    /* Plane 3: Fast geodesic GiST nomination + exact 4D Fréchet/DTW/Hausdorff twins */
    TwinGame twins[6];
    size_t ntwins = g->has_line ? find_4d_twins_fast(pg, &g->rec, &g->line, NULL, 6, 1, twins) : 0;

    /* Plane 4: Observed chess concepts + opening name for cross-corpus testimony */
    const char *bridge_terms[14];
    size_t nbt = 0;
    char eco_buf[16] = "";
    if (deep_op && deep_op->name[0]) bridge_terms[nbt++] = deep_op->name;
    if (g->has_eco) {
        char *ec = reader_text(L.rd, &g->eco, 12);
        if (ec && *ec) { snprintf(eco_buf, sizeof eco_buf, "%s", ec); bridge_terms[nbt++] = eco_buf; }
        free(ec);
    }
    if (board_mate || term_slot == 0) bridge_terms[nbt++] = "checkmate";
    if (w_sacs + b_sacs > 0) bridge_terms[nbt++] = "sacrifice";
    if (wm.forks + bm.forks > 0) bridge_terms[nbt++] = "fork";
    if (wm.pins + bm.pins > 0) bridge_terms[nbt++] = "pin";
    if (wm.skewers + bm.skewers > 0) bridge_terms[nbt++] = "skewer";
    if (wm.passed_pawn + bm.passed_pawn > 0) bridge_terms[nbt++] = "passed pawn";
    if (eg_plies > 0) bridge_terms[nbt++] = "endgame";
    if (wm.bishop_pair + bm.bishop_pair > 0) bridge_terms[nbt++] = "bishop";
    if (wm.seventh_rook + bm.seventh_rook > 0) bridge_terms[nbt++] = "rook";
    if (board_stale || term_slot == 3) bridge_terms[nbt++] = "stalemate";

    /* Emit JSON */
    lp_buf o = { 0 };
    char hex[33];
    api_hex_id(&g->rec, hex);
    lp_buf_fmt(&o, "{\"id\":\"%s\",\"line\":", hex);
    if (g->has_line) { api_hex_id(&g->line, hex); lp_buf_fmt(&o, "\"%s\"", hex); } else lp_buf_cstr(&o, "null");

    unsigned we = 0, be = 0;
    int has_we = g->seat[0].has_elo && lp_chess_uint_from_reader(L.rd, &g->seat[0].elo, &we);
    int has_be = g->seat[1].has_elo && lp_chess_uint_from_reader(L.rd, &g->seat[1].elo, &be);
    char *dt = lp_chess_date_text(L.rd, g);
    char *tc = lp_chess_tc_text(L.rd, g);
    const char *res_s = lp_chess_result_str(g);
    const char *term_s = lp_chess_termination_label(term_slot);
    const char *spd_s = lp_chess_speed_label(speed_slot);

    lp_buf_cstr(&o, ",\"summary\":{");
    lp_buf_cstr(&o, "\"result\":"); lp_chess_emit_str(&o, res_s);
    lp_chess_emit_opt_id(&o, L.rd, "white", &g->seat[0].name, g->seat[0].has_name);
    lp_chess_emit_opt_id(&o, L.rd, "black", &g->seat[1].name, g->seat[1].has_name);
    if (has_we) lp_buf_fmt(&o, ",\"white_elo\":%u", we); else lp_buf_cstr(&o, ",\"white_elo\":null");
    if (has_be) lp_buf_fmt(&o, ",\"black_elo\":%u", be); else lp_buf_cstr(&o, ",\"black_elo\":null");
    lp_buf_cstr(&o, ",\"date\":"); lp_chess_emit_str(&o, dt);
    lp_chess_emit_opt_id(&o, L.rd, "event", &g->event, g->has_event);
    lp_chess_emit_opt_id(&o, L.rd, "eco", &g->eco, g->has_eco);
    lp_buf_cstr(&o, ",\"opening_name\":"); lp_chess_emit_str(&o, (deep_op && deep_op->name[0]) ? deep_op->name : NULL);
    lp_buf_cstr(&o, ",\"opening_eco\":"); lp_chess_emit_str(&o, (deep_op && deep_op->eco[0]) ? deep_op->eco : NULL);
    lp_buf_fmt(&o, ",\"book_plies\":%d", opening_ply >= 0 ? opening_ply : 0);
    lp_buf_cstr(&o, ",\"time_control\":"); lp_chess_emit_str(&o, tc);
    lp_buf_cstr(&o, ",\"termination\":"); lp_chess_emit_str(&o, term_s);
    lp_buf_cstr(&o, ",\"speed\":"); lp_chess_emit_str(&o, spd_s);
    lp_buf_fmt(&o,
        ",\"plies\":%zu,\"white_moves\":%d,\"black_moves\":%d,"
        "\"white_hanging_left\":%d,\"black_hanging_left\":%d,"
        "\"white_hanging_rate\":%.4f,\"black_hanging_rate\":%.4f,"
        "\"white_blunders\":%d,\"black_blunders\":%d,"
        "\"white_blunder_rate\":%.4f,\"black_blunder_rate\":%.4f,"
        "\"white_sacrifices\":%d,\"black_sacrifices\":%d,"
        "\"white_punish_rate\":%.4f,\"black_punish_rate\":%.4f,"
        "\"white_plies_ahead\":%d,\"black_plies_ahead\":%d,\"equal_plies\":%d,"
        "\"lead_changes\":%d,\"comeback_plies\":%d,"
        "\"tactical_plies\":%d,\"endgame_plies\":%d,\"syzygy_plies\":%d,"
        "\"syzygy_drops_white\":%d,\"syzygy_drops_black\":%d,"
        "\"novelty_ply\":%d,\"mean_salience_bits\":%.2f,\"peak_salience_bits\":%.2f,",
        nply, w_moves, b_moves,
        w_hang, b_hang,
        w_moves ? (double)w_hang / w_moves : 0.0,
        b_moves ? (double)b_hang / b_moves : 0.0,
        w_blunders, b_blunders,
        w_moves ? (double)w_blunders / w_moves : 0.0,
        b_moves ? (double)b_blunders / b_moves : 0.0,
        w_sacs, b_sacs,
        b_hang ? (double)w_punished / b_hang : 1.0,
        w_hang ? (double)b_punished / w_hang : 1.0,
        w_ahead, b_ahead, eq_plies,
        lead_changes, comeback_plies,
        tac_plies, eg_plies, syz_plies,
        tb_drops_w, tb_drops_b,
        novelty_ply,
        nply ? sum_bits / (double)nply : 0.0, peak_bits);
    lp_buf_cstr(&o, "\"white_motifs\":"); emit_motif_counts(&o, &wm);
    lp_buf_cstr(&o, ",\"black_motifs\":"); emit_motif_counts(&o, &bm);
    lp_buf_cstr(&o, ",\"phase_discipline\":{\"white\":{\"opening\":"); emit_phase_stats(&o, &w_ph[0]);
    lp_buf_cstr(&o, ",\"middlegame\":"); emit_phase_stats(&o, &w_ph[1]);
    lp_buf_cstr(&o, ",\"endgame\":"); emit_phase_stats(&o, &w_ph[2]);
    lp_buf_cstr(&o, "},\"black\":{\"opening\":"); emit_phase_stats(&o, &b_ph[0]);
    lp_buf_cstr(&o, ",\"middlegame\":"); emit_phase_stats(&o, &b_ph[1]);
    lp_buf_cstr(&o, ",\"endgame\":"); emit_phase_stats(&o, &b_ph[2]);
    lp_buf_cstr(&o, "}}");
    lp_buf_fmt(&o,
        ",\"consensus_alignment\":{\"plane\":4,\"theory_plies_probed\":%d,"
        "\"white_top1\":%d,\"white_top3\":%d,\"white_rated_moves\":%d,\"white_avg_rating\":%.1f,"
        "\"black_top1\":%d,\"black_top3\":%d,\"black_rated_moves\":%d,\"black_avg_rating\":%.1f,"
        "\"line_rating\":",
        cons_probed,
        w_top1, w_top3, w_cons_n, w_cons_n ? w_cons_sum / w_cons_n : 0.0,
        b_top1, b_top3, b_cons_n, b_cons_n ? b_cons_sum / b_cons_n : 0.0);
    if (has_line_r) lp_buf_fmt(&o, "%.1f,\"line_matches\":%" PRId64 "}", line_r.rating, line_matches);
    else lp_buf_cstr(&o, "null,\"line_matches\":0}");
    lp_buf_fmt(&o,
        ",\"clock_stats\":{\"has_clocks\":%s,"
        "\"white_avg_think_ds\":%.1f,\"black_avg_think_ds\":%.1f,"
        "\"white_tactical_think_ds\":%.1f,\"black_tactical_think_ds\":%.1f,"
        "\"white_min_clk_ds\":%d,\"black_min_clk_ds\":%d,"
        "\"time_trouble_plies_white\":%d,\"time_trouble_plies_black\":%d}",
        g->has_clocks ? "true" : "false",
        w_think_n ? (double)w_think_sum / w_think_n : 0.0,
        b_think_n ? (double)b_think_sum / b_think_n : 0.0,
        w_tac_think_n ? (double)w_tac_think_sum / w_tac_think_n : 0.0,
        b_tac_think_n ? (double)b_tac_think_sum / b_tac_think_n : 0.0,
        w_min_clk == INT_MAX ? -1 : w_min_clk,
        b_min_clk == INT_MAX ? -1 : b_min_clk,
        w_tt, b_tt);
    lp_buf_fmt(&o,
        ",\"geometry_4d\":{\"plane\":3,\"mean_radius\":%.5f,\"min_radius\":%.5f,"
        "\"max_step_4d\":%.5f,\"max_step_ply\":%d,\"total_path_length_4d\":%.5f}",
        rad_cnt ? sum_rad / rad_cnt : 0.0,
        rad_cnt ? min_rad : 0.0,
        max_step, max_step_ply, total_len4);
    lp_buf_fmt(&o,
        ",\"quality_flags\":{\"is_untimed\":%s,\"is_short\":%s,\"is_flag_win_while_down\":%s,"
        "\"board_checkmate\":%s,\"board_stalemate\":%s,\"titled_game\":%s}}",
        is_untimed ? "true" : "false",
        nply < 20 ? "true" : "false",
        is_flag_while_down ? "true" : "false",
        board_mate ? "true" : "false",
        board_stale ? "true" : "false",
        ((game_flags >> 17) & 1u) ? "true" : "false");

    free(dt); free(tc);

    /* Per-ply multi-plane telemetry */
    lp_buf_cstr(&o, ",\"plies\":[");
    for (size_t i = 1; i <= nply; i++) {
        uint64_t w1 = w1_arr[i];
        int wmvd = r.p[i - 1].white_moved;
        int lh = wmvd ? w1_white(w1, 14) : w1_black(w1, 14);
        int mat = material_lead_of(w1, 1);
        if (i > 1) lp_buf_byte(&o, ',');
        lp_buf_fmt(&o,
            "{\"ply\":%zu,\"san\":\"%s\",\"white_moved\":%s,\"phase\":\"%s\","
            "\"material\":%d,\"left_hanging\":%s,\"blunder\":%s,\"sacrifice\":%s,\"punished\":%s,"
            "\"df\":%" PRId64 ",\"salience_bits\":%.2f,"
            "\"radius_4d\":%.5f,\"step_4d\":%.5f,\"clock_ds\":%d,\"think_ds\":%d,",
            i, r.p[i - 1].san, wmvd ? "true" : "false", phase_name(w1_phase(w1)),
            mat, lh ? "true" : "false",
            hang_class[i] < 0 ? "true" : "false",
            hang_class[i] > 0 ? "true" : "false",
            punished_arr[i] ? "true" : "false",
            pos_df[i], pos_bits[i],
            rad4[i], step4[i], clk_ds[i - 1], think_ds[i - 1]);
        if (tb_cov[i]) lp_buf_fmt(&o, "\"syzygy_wdl\":%d,\"syzygy_dtz\":%d,\"syzygy_drop\":%s,",
                                  tb_wdl[i], tb_dtz[i], tb_drop[i] ? "true" : "false");
        else lp_buf_cstr(&o, "\"syzygy_wdl\":null,\"syzygy_dtz\":null,\"syzygy_drop\":false,");
        if (cons_arr[i].probed) {
            lp_buf_fmt(&o, "\"consensus\":{\"rank\":%d,\"games\":%" PRId64 ",\"rating\":%.1f,\"best_san\":",
                       cons_arr[i].played_rank, cons_arr[i].played_games, cons_arr[i].played_rating);
            lp_chess_emit_str(&o, cons_arr[i].best_san);
            lp_buf_fmt(&o, ",\"best_games\":%" PRId64 ",\"best_rating\":%.1f},",
                       cons_arr[i].best_games, cons_arr[i].best_rating);
        } else {
            lp_buf_cstr(&o, "\"consensus\":null,");
        }
        lp_buf_cstr(&o, "\"motifs\":");
        emit_ply_motifs(&o, w1, wmvd);
        lp_buf_byte(&o, '}');
    }
    lp_buf_byte(&o, ']');

    /* Plane 3: 4D trajectory twins */
    lp_buf_cstr(&o, ",\"twins\":[");
    for (size_t i = 0; i < ntwins; i++) {
        char rhex[33], lhex[33];
        api_hex_id(&twins[i].rec_id, rhex);
        api_hex_id(&twins[i].line_id, lhex);
        if (i) lp_buf_byte(&o, ',');
        lp_buf_fmt(&o, "{\"plane\":3,\"id\":\"%s\",\"line\":\"%s\",\"white\":", rhex, lhex);
        lp_chess_emit_str(&o, twins[i].white);
        lp_buf_cstr(&o, ",\"black\":"); lp_chess_emit_str(&o, twins[i].black);
        lp_buf_fmt(&o, ",\"white_elo\":%d,\"black_elo\":%d,\"result\":", twins[i].white_elo, twins[i].black_elo);
        lp_chess_emit_str(&o, twins[i].result);
        lp_buf_cstr(&o, ",\"date\":"); lp_chess_emit_str(&o, twins[i].date[0] ? twins[i].date : NULL);
        lp_buf_cstr(&o, ",\"eco\":"); lp_chess_emit_str(&o, twins[i].eco[0] ? twins[i].eco : NULL);
        lp_buf_fmt(&o, ",\"plies\":%d,\"titled\":%s,\"geodesic_4d\":%.5f,\"frechet_4d\":%.5f",
                   twins[i].plies, twins[i].titled ? "true" : "false", twins[i].geodesic, twins[i].frechet);
        if (twins[i].dtw >= 0.0) lp_buf_fmt(&o, ",\"dtw_4d\":%.5f,\"hausdorff_4d\":%.5f", twins[i].dtw, twins[i].hausdorff);
        else lp_buf_cstr(&o, ",\"dtw_4d\":null,\"hausdorff_4d\":null");
        lp_buf_byte(&o, '}');
    }
    lp_buf_byte(&o, ']');

    /* Plane 4: Multi-witness cross-corpus testimony */
    lp_buf_cstr(&o, ",\"cross_corpus\":");
    collect_cross_corpus_bridges(pg, L.rd, bridge_terms, nbt, &o);
    lp_buf_byte(&o, '}');

    api_reply_buf(c, 200, &o);

    free(clk_ds); free(pos_ids); free(pos_df); free(pos_bits);
    free(w1_arr); free(rad4); free(step4);
    free(tb_cov); free(tb_wdl); free(tb_dtz); free(tb_drop); free(think_ds);
    free(hang_class); free(punished_arr); free(cons_arr);
    free(boards); free(r.p);
    lp_chess_paths_free(&lines);
    lp_chess_load_free(&L);
}

/* ============================================================================
 * POST /v1/chess_player_audit { "name": "...", "limit": 60 }
 * ============================================================================ */
typedef struct {
    lp_id rec_id, line_id;
    char white[128], black[128], opponent[128], result[16], date[24], event[128], eco[16];
    char opening_name[160], opening_eco[16];
    int book_plies;
    int as_white, outcome; /* 2=win, 1=draw, 0=loss, -1=other */
    int self_elo, opp_elo, plies;
    int term_slot, speed_slot, has_clocks, titled;
    int self_moves, opp_moves, self_hang, opp_hang;
    int self_blunders, self_sacs, opp_punished;
    double self_hang_rate, opp_hang_rate, self_blunder_rate, punish_rate;
    int self_craft, plies_down, plies_ahead, lead_changes, eg_plies, syz_plies, tac_plies;
    double craft_density;
    int is_untimed, is_short, is_flag_while_down, wire_to_wire, competitive;
    int has_coord;
    double coord4[4], dist_from_centroid;
    int enriched, novelty_ply, pareto;
    double mean_bits, peak_bits;
    int has_twin;
    TwinGame twin;
} AuditedGame;

typedef struct {
    char key[184];
    char eco[16];
    char name[160];
    int as_white;
    int games, wins, draws, losses;
    long long opp_elo_sum, book_sum;
    int opp_elo_n;
    double hang_sum, blunder_sum;
    int rate_n;
    lp_id best_game_id;
    char best_opp[128];
    int best_opp_elo;
    double best_score_metric;
} RepEntry;

static int rep_cmp(const void *a, const void *b){
    const RepEntry *x = (const RepEntry *)a, *y = (const RepEntry *)b;
    if (x->games != y->games) return y->games - x->games;
    return strcmp(x->key, y->key);
}

/* Multi-plane masterpiece comparison (lower is better): balances verified uncompensated blunders,
 * mutual opponent rigor, game substance (plies), opposition Elo, and tactical craft — without
 * penalizing verified forcing sacrifices. */
static double masterpiece_loss_score(const AuditedGame *g){
    double bl = g->self_blunder_rate * 2.4 + g->self_hang_rate * 0.6 + g->opp_hang_rate * 0.55;
    double depth_bonus = (g->plies >= 40 ? 0.06 : (g->plies >= 28 ? 0.03 : 0.0));
    double elo_bonus = (g->opp_elo > 0 ? (double)g->opp_elo / 25000.0 : 0.0);
    double craft_bonus = (g->craft_density > 1.5 ? 0.04 : g->craft_density * 0.025)
                       + (g->self_sacs > 0 ? 0.05 : 0.0)
                       + (g->term_slot == 0 ? 0.02 : 0.0);
    return bl - depth_bonus - elo_bonus - craft_bonus;
}

static int audit_cmp_masterpiece(const void *a, const void *b){
    const AuditedGame *x = *(const AuditedGame *const *)a, *y = *(const AuditedGame *const *)b;
    int sx_sub = (x->plies >= 24 || (x->term_slot == 0 && x->plies >= 18));
    int sy_sub = (y->plies >= 24 || (y->term_slot == 0 && y->plies >= 18));
    if (sx_sub != sy_sub) return sy_sub - sx_sub;
    double sx = masterpiece_loss_score(x), sy = masterpiece_loss_score(y);
    if (sx != sy) return sx < sy ? -1 : 1;
    if (x->opp_elo != y->opp_elo) return y->opp_elo - x->opp_elo;
    if (x->plies != y->plies) return y->plies - x->plies;
    return memcmp(x->rec_id.b, y->rec_id.b, 16);
}

static void emit_audited_game(lp_buf *o, const AuditedGame *g, const char *lens, const char *reason){
    char rhex[33], lhex[33];
    api_hex_id(&g->rec_id, rhex);
    api_hex_id(&g->line_id, lhex);
    lp_buf_fmt(o, "{\"id\":\"%s\",\"line\":\"%s\"", rhex, lhex);
    if (lens) { lp_buf_cstr(o, ",\"lens\":"); lp_chess_emit_str(o, lens); }
    if (reason) { lp_buf_cstr(o, ",\"reason\":"); lp_chess_emit_str(o, reason); }
    lp_buf_cstr(o, ",\"white\":"); lp_chess_emit_str(o, g->white);
    lp_buf_cstr(o, ",\"black\":"); lp_chess_emit_str(o, g->black);
    lp_buf_cstr(o, ",\"opponent\":"); lp_chess_emit_str(o, g->opponent);
    lp_buf_cstr(o, ",\"result\":"); lp_chess_emit_str(o, g->result);
    lp_buf_cstr(o, ",\"date\":"); lp_chess_emit_str(o, g->date[0] ? g->date : NULL);
    lp_buf_cstr(o, ",\"event\":"); lp_chess_emit_str(o, g->event[0] ? g->event : NULL);
    lp_buf_cstr(o, ",\"eco\":"); lp_chess_emit_str(o, g->opening_eco[0] ? g->opening_eco : (g->eco[0] ? g->eco : NULL));
    lp_buf_cstr(o, ",\"opening_name\":"); lp_chess_emit_str(o, g->opening_name[0] ? g->opening_name : NULL);
    lp_buf_fmt(o, ",\"book_plies\":%d", g->book_plies);
    lp_buf_cstr(o, ",\"termination\":"); lp_chess_emit_str(o, lp_chess_termination_label(g->term_slot));
    lp_buf_cstr(o, ",\"speed\":"); lp_chess_emit_str(o, lp_chess_speed_label(g->speed_slot));
    lp_buf_fmt(o,
        ",\"as_white\":%s,\"outcome\":%d,\"self_elo\":%d,\"opp_elo\":%d,\"plies\":%d,"
        "\"has_clocks\":%s,\"is_untimed\":%s,\"is_flag_while_down\":%s,\"pareto\":%s,"
        "\"self_hanging_left\":%d,\"self_hanging_rate\":%.4f,"
        "\"self_blunders\":%d,\"self_blunder_rate\":%.4f,\"self_sacrifices\":%d,"
        "\"opp_hanging_left\":%d,\"opp_hanging_rate\":%.4f,\"punish_rate\":%.4f,"
        "\"craft_count\":%d,\"craft_density\":%.3f,"
        "\"plies_down_material\":%d,\"plies_ahead_material\":%d,\"lead_changes\":%d,\"wire_to_wire\":%s,"
        "\"endgame_plies\":%d,\"syzygy_plies\":%d,\"tactical_plies\":%d,\"dist_from_centroid_4d\":%.5f",
        g->as_white ? "true" : "false", g->outcome, g->self_elo, g->opp_elo, g->plies,
        g->has_clocks ? "true" : "false", g->is_untimed ? "true" : "false",
        g->is_flag_while_down ? "true" : "false", g->pareto ? "true" : "false",
        g->self_hang, g->self_hang_rate,
        g->self_blunders, g->self_blunder_rate, g->self_sacs,
        g->opp_hang, g->opp_hang_rate, g->punish_rate,
        g->self_craft, g->craft_density,
        g->plies_down, g->plies_ahead, g->lead_changes, g->wire_to_wire ? "true" : "false",
        g->eg_plies, g->syz_plies, g->tac_plies, g->dist_from_centroid);
    if (g->enriched) {
        lp_buf_fmt(o, ",\"novelty_ply\":%d,\"mean_salience_bits\":%.2f,\"peak_salience_bits\":%.2f",
                   g->novelty_ply, g->mean_bits, g->peak_bits);
    } else {
        lp_buf_cstr(o, ",\"novelty_ply\":null,\"mean_salience_bits\":null,\"peak_salience_bits\":null");
    }
    if (g->has_twin) {
        char tr[33]; api_hex_id(&g->twin.rec_id, tr);
        lp_buf_fmt(o, ",\"gm_twin\":{\"id\":\"%s\",\"white\":", tr);
        lp_chess_emit_str(o, g->twin.white);
        lp_buf_cstr(o, ",\"black\":"); lp_chess_emit_str(o, g->twin.black);
        lp_buf_fmt(o, ",\"white_elo\":%d,\"black_elo\":%d,\"result\":", g->twin.white_elo, g->twin.black_elo);
        lp_chess_emit_str(o, g->twin.result);
        lp_buf_cstr(o, ",\"eco\":"); lp_chess_emit_str(o, g->twin.eco[0] ? g->twin.eco : NULL);
        lp_buf_fmt(o, ",\"frechet_4d\":%.5f,\"titled\":%s}", g->twin.frechet, g->twin.titled ? "true" : "false");
    } else {
        lp_buf_cstr(o, ",\"gm_twin\":null");
    }
    lp_buf_byte(o, '}');
}

void on_chess_player_audit(int c, const char *body){
    const char *name = api_input_text(body, "name");
    if (!name) { api_http(c, 400, "{\"error\":\"name: player handle or FIDE ID\"}"); return; }
    int limit = 50;
    if (api_jvalue(body, "limit") && (!api_jint(body, "limit", &limit) || limit < 1 || limit > 100)) {
        api_http(c, 400, "{\"error\":\"limit must be 1..100\"}");
        return;
    }
    if (!lp_chess_fide_ready()) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    lp_id value;
    if (!lp_text_id(TX, name, strlen(name), &value)) { api_http(c, 400, "{\"error\":\"name: no text\"}"); return; }
    PGconn *pg = api_db(); if (!pg) { unavailable(c); return; }

    lp_chess_opening_book_ensure(pg);

    Reader *rd = reader_new(pg);
    FideProfile fide = { 0 };
    lp_id cand_fnode = { 0 };
    unsigned fide_q = 0;
    int is_digits = lp_chess_parse_uint_str(name, &fide_q) && fide_q > 0;
    ChessIdVec case_vars = { 0 };
    if (!is_digits) lp_chess_collect_case_variant_handles(pg, name, &case_vars);

    if (is_digits) {
        lp_id fk[2] = { lp_chess_T_FIDE, value };
        lp_id_compose(fk, 2, &cand_fnode);
        if (!lp_chess_load_fide_profile(pg, rd, &cand_fnode, name, &fide)) {
            FideLink link; lp_chess_resolve_fide_links(pg, rd, &value, 1, 0, &link);
            if (link.has_fide) lp_chess_load_fide_profile(pg, rd, &link.fnode, link.digits, &fide);
        }
    } else if (case_vars.n > 0) {
        FideLink *cl = calloc(case_vars.n, sizeof(FideLink));
        lp_chess_resolve_fide_links(pg, rd, case_vars.v, case_vars.n, 0, cl);
        for (size_t ci = 0; ci < case_vars.n; ci++)
            if (cl[ci].has_fide) { lp_chess_load_fide_profile(pg, rd, &cl[ci].fnode, cl[ci].digits, &fide); break; }
        free(cl);
    }

    lp_idmap *name_seen = lp_idmap_new();
    lp_buf arr = { 0 }; lp_buf_byte(&arr, '{');
    char hex[33];
    lp_idmap_put(name_seen, &value, NULL);
    api_hex_id(&value, hex); lp_buf_fmt(&arr, "\"\\\\x%s\"", hex);
    for (size_t ci = 0; ci < case_vars.n; ci++) {
        bool fr; lp_idmap_put(name_seen, &case_vars.v[ci], &fr);
        if (fr) { api_hex_id(&case_vars.v[ci], hex); lp_buf_fmt(&arr, ",\"\\\\x%s\"", hex); }
    }
    lp_vec_free(&case_vars);
    if (fide.valid) {
        for (size_t i = 0; i < fide.aliases.n; i++) {
            bool fr; lp_idmap_put(name_seen, &fide.aliases.v[i].name_id, &fr);
            if (fr) { api_hex_id(&fide.aliases.v[i].name_id, hex); lp_buf_fmt(&arr, ",\"\\\\x%s\"", hex); }
        }
    }
    lp_buf_byte(&arr, '}'); lp_buf_byte(&arr, 0);
    lp_idmap_free(name_seen);

    char fide_param[40] = { 0 };
    const char *fide_val = NULL;
    if (fide.valid) { api_hex_id(&fide.fnode, hex); snprintf(fide_param, sizeof fide_param, "\\x%s", hex); fide_val = fide_param; }
    else if (is_digits) { api_hex_id(&cand_fnode, hex); snprintf(fide_param, sizeof fide_param, "\\x%s", hex); fide_val = fide_param; }

    /* Fetch up to 6,000 most recent games via laplace_chess_player */
    Args cp_args = { 0 };
    arg_text(&cp_args, (const char *)arr.b);
    if (fide_val) arg_text(&cp_args, fide_val); else arg_null(&cp_args);
    arg_i32(&cp_args, 6000);
    arg_i32(&cp_args, 0);
    arg_i32(&cp_args, 0);
    char cp_err[256] = "";
    PGresult *res = db_call_try(pg, LP_SQL_CHESS_PLAYER, &cp_args, cp_err, sizeof cp_err);
    args_free(&cp_args); lp_buf_free(&arr);

    if (!res || PQresultStatus(res) != PGRES_TUPLES_OK || PQntuples(res) != 1 || PQgetisnull(res, 0, 0)) {
        if (res) PQclear(res);
        lp_chess_fide_profile_free(&fide);
        reader_free(rd);
        api_reply_error(c, 503, "database", cp_err[0] ? cp_err : api_db_error());
        return;
    }

    lp_json *j = lp_json_parse(PQgetvalue(res, 0, 0), (size_t)PQgetlength(res, 0, 0));
    PQclear(res);
    if (!j || lp_json_kind(j, LP_JSON_ROOT) != LP_JSON_OBJECT) {
        if (j) lp_json_free(j);
        lp_chess_fide_profile_free(&fide);
        reader_free(rd);
        unavailable(c);
        return;
    }

    uint32_t games_arr = lp_json_get(j, LP_JSON_ROOT, "games");
    uint32_t ng = lp_json_count(j, games_arr);
    AuditedGame *ag = calloc(ng ? ng : 1, sizeof(AuditedGame));
    size_t nag = 0;

    lp_vec(lp_id) rec_ids = { 0 }, line_ids = { 0 }, elo_recs = { 0 };
    int *ag_to_elo = malloc((ng ? ng : 1) * sizeof(int));
    for (uint32_t i = 0; i < ng; i++) {
        uint32_t gi = lp_json_item(j, games_arr, i);
        const char *id_s = lp_json_get_str(j, gi, "id", NULL);
        const char *ln_s = lp_json_get_str(j, gi, "line", NULL);
        if (!id_s || !api_valid_id(id_s) || !ln_s || !api_valid_id(ln_s)) continue;
        AuditedGame *g = &ag[nag];
        lp_id_unhex(id_s, &g->rec_id);
        lp_id_unhex(ln_s, &g->line_id);
        bool aw = false; lp_json_get_bool(j, gi, "as_white", &aw); g->as_white = aw ? 1 : 0;
        int64_t oc = -1; lp_json_get_i64(j, gi, "outcome", &oc); g->outcome = (int)oc;
        const char *s;
        if ((s = lp_json_get_str(j, gi, "white", NULL))) snprintf(g->white, sizeof g->white, "%s", s);
        if ((s = lp_json_get_str(j, gi, "black", NULL))) snprintf(g->black, sizeof g->black, "%s", s);
        if ((s = lp_json_get_str(j, gi, "opponent", NULL))) snprintf(g->opponent, sizeof g->opponent, "%s", s);
        if ((s = lp_json_get_str(j, gi, "result", NULL))) snprintf(g->result, sizeof g->result, "%s", s);
        if ((s = lp_json_get_str(j, gi, "date", NULL))) snprintf(g->date, sizeof g->date, "%s", s);
        if ((s = lp_json_get_str(j, gi, "event", NULL))) snprintf(g->event, sizeof g->event, "%s", s);
        if ((s = lp_json_get_str(j, gi, "eco", NULL))) snprintf(g->eco, sizeof g->eco, "%s", s);
        ag_to_elo[nag] = (int)elo_recs.n;
        lp_push(&elo_recs, g->rec_id);
        lp_push(&rec_ids, g->rec_id);
        lp_push(&line_ids, g->line_id);
        nag++;
    }
    lp_json_free(j);

    /* Batch 1 (partition-pruned & binary): game Elos, record masks (t5..t7), line paths (t4), line 4D coords */
    int *w_elos = calloc(elo_recs.n ? elo_recs.n : 1, sizeof(int));
    int *b_elos = calloc(elo_recs.n ? elo_recs.n : 1, sizeof(int));
    int *rec_has_clk = calloc(elo_recs.n ? elo_recs.n : 1, sizeof(int));
    if (elo_recs.n) fetch_game_elos_fast(pg, rd, elo_recs.v, elo_recs.n, w_elos, b_elos, rec_has_clk);
    lp_vec_free(&elo_recs);

    lp_idmap *rec_masks = lp_idmap_sized(sizeof(MaskWords));
    if (rec_ids.n) fetch_masks_batch_tier(pg, rec_ids.v, rec_ids.n, 5, 7, rec_masks);
    Paths line_paths = { 0 };
    if (line_ids.n) fetch_line_paths_binary(pg, line_ids.v, line_ids.n, &line_paths);

    /* Batch 1b: 4D B^4 coordinates of every game line in ONE reader call (~80ms) */
    if (line_ids.n) {
        double *coords = calloc(line_ids.n * 4, sizeof(double));
        uint8_t *has_c = calloc(line_ids.n, 1);
        coords_of(pg, line_ids.v, (int)line_ids.n, coords, has_c);
        for (size_t i = 0; i < nag; i++) {
            if (has_c[i]) {
                ag[i].has_coord = 1;
                memcpy(ag[i].coord4, &coords[i * 4], 4 * sizeof(double));
            }
        }
        free(coords); free(has_c);
    }

    /* Collect unique position IDs across all audited games */
    lp_idmap *pos_seen = lp_idmap_new();
    lp_vec(lp_id) pos_uniq = { 0 };
    for (size_t i = 0; i < nag; i++) {
        const Verts *lv = lp_chess_path_at(&line_paths, &ag[i].line_id);
        if (!lv || lv->n < 2) continue;
        for (size_t k = 1; k < lv->n; k++) {
            bool fr; lp_idmap_put(pos_seen, &lv->id[k], &fr);
            if (fr) lp_push(&pos_uniq, lv->id[k]);
        }
    }
    lp_idmap_free(pos_seen);

    /* Batch 2: Partition-pruned binary fetch of all tier=3 position 256-bit masks */
    lp_idmap *pos_masks = lp_idmap_sized(sizeof(MaskWords));
    if (pos_uniq.n) fetch_masks_batch_tier(pg, pos_uniq.v, pos_uniq.n, 3, 3, pos_masks);
    lp_vec_free(&pos_uniq);

    /* Career profile & repertoire accumulators */
    int total_wins = 0, total_losses = 0, total_draws = 0;
    int comp_wins = 0, untimed_wins = 0, flag_down_wins = 0, mate_wins = 0, comeback_wins = 0, w2w_wins = 0, syz_games = 0;
    int career_sacs = 0, career_opp_hang = 0, career_opp_punished = 0;
    double sum_self_hr = 0.0, sum_opp_hr = 0.0, sum_self_br = 0.0;
    long long sum_plies = 0;
    int hr_cnt = 0;
    int term_hist[11] = { 0 }, spd_hist[7] = { 0 };
    SideMotifCounts career_motifs = { 0 };
    PhaseStats career_phase[3] = { { 0 } };
    int best_elo_any_idx = -1, best_elo_comp_idx = -1;

    double all_c[4] = { 0 }, win_c[4] = { 0 }, loss_c[4] = { 0 };
    int all_cn = 0, win_cn = 0, loss_cn = 0;

    RepEntry *reps = NULL; size_t nrep = 0, crep = 0;
    uint64_t *w1_tmp = NULL; size_t w1_cap = 0;

    for (size_t i = 0; i < nag; i++) {
        AuditedGame *g = &ag[i];
        int ei = ag_to_elo[i];
        int we = w_elos[ei], be = b_elos[ei];
        g->self_elo = g->as_white ? we : be;
        g->opp_elo  = g->as_white ? be : we;
        g->term_slot = -1; g->speed_slot = -1;
        uint32_t game_flags = 0;
        int64_t rmi = lp_idmap_find(rec_masks, &g->rec_id);
        if (rmi >= 0) {
            const MaskWords *mw = (const MaskWords *)lp_idmap_at(rec_masks, (size_t)rmi);
            g->term_slot = (int)((mw->w2 >> 4) & 0xFu) - 1;
            g->speed_slot = (int)((mw->w2 >> 8) & 0x7u) - 1;
            game_flags = (uint32_t)((mw->w2 >> 14) & 0x3FFFFu);
            g->has_clocks = (int)((game_flags >> 15) & 1u) || rec_has_clk[ei];
            g->titled = (int)((game_flags >> 17) & 1u);
        } else {
            g->has_clocks = rec_has_clk[ei];
        }
        if (g->term_slot >= 0 && g->term_slot < 10) term_hist[g->term_slot]++; else term_hist[10]++;
        if (g->speed_slot >= 0 && g->speed_slot < 6) spd_hist[g->speed_slot]++; else spd_hist[6]++;

        if (g->has_coord) {
            for (int d = 0; d < 4; d++) all_c[d] += g->coord4[d];
            all_cn++;
            if (g->outcome == 2) { for (int d = 0; d < 4; d++) win_c[d] += g->coord4[d]; win_cn++; }
            else if (g->outcome == 0) { for (int d = 0; d < 4; d++) loss_c[d] += g->coord4[d]; loss_cn++; }
        }

        const Verts *lv = lp_chess_path_at(&line_paths, &g->line_id);
        if (!lv || lv->n < 2) continue;
        g->plies = (int)(lv->n - 1);
        sum_plies += g->plies;

        /* Instant opening resolution from process-wide OpeningBookCache (0 DB queries!) */
        int op_ply = -1;
        const LpOpeningEntry *op = lp_chess_opening_deepest(lv->id, lv->n, &op_ply);
        if (op) {
            if (op->name[0]) snprintf(g->opening_name, sizeof g->opening_name, "%s", op->name);
            if (op->eco[0]) snprintf(g->opening_eco, sizeof g->opening_eco, "%s", op->eco);
            g->book_plies = op_ply > 0 ? op_ply : 0;
        }

        if (lv->n > w1_cap) {
            w1_cap = lv->n + 64;
            w1_tmp = realloc(w1_tmp, w1_cap * sizeof(uint64_t));
        }
        w1_tmp[0] = 0;
        for (size_t k = 1; k < lv->n; k++) {
            int64_t pmi = lp_idmap_find(pos_masks, &lv->id[k]);
            w1_tmp[k] = (pmi >= 0) ? ((const MaskWords *)lp_idmap_at(pos_masks, (size_t)pmi))->w1 : 0ULL;
        }

        int last_lead = 0, final_opp_ahead = 0;
        size_t last_sac_ply = 0;
        size_t np = lv->n - 1;
        for (size_t k = 1; k <= np; k++) {
            uint64_t w1 = w1_tmp[k];
            if (!w1) continue;
            int w_moved = (k % 2 == 1);
            int self_moved = (w_moved == g->as_white);
            int pb = phase_bucket(w1_phase(w1));
            if (self_moved) {
                g->self_moves++;
                career_phase[pb].moves++;
                if (w1_side(w1, g->as_white, 14)) {
                    g->self_hang++;
                    career_phase[pb].hanging++;
                    int hc = classify_hanging_ply(w1_tmp, np, k, g->as_white);
                    if (hc < 0) { g->self_blunders++; career_phase[pb].blunders++; }
                    else if (hc > 0 && (last_sac_ply == 0 || k >= last_sac_ply + 6)) {
                        g->self_sacs++; career_sacs++; career_phase[pb].sacrifices++;
                        last_sac_ply = k;
                    }
                }
                int sc = 0;
                if (w1_side(w1, g->as_white, 9))  sc++;
                if (w1_side(w1, g->as_white, 10)) sc++;
                if (w1_side(w1, g->as_white, 11)) sc++;
                if (w1_side(w1, g->as_white, 12)) sc++;
                if (w1_side(w1, g->as_white, 13)) sc++;
                if (w1_side(w1, g->as_white, 15)) sc++;
                if (w1_side(w1, g->as_white, 6))  sc++;
                if (w1_side(w1, g->as_white, 18)) sc++;
                g->self_craft += sc;
                career_phase[pb].craft += sc;
                tally_side_motifs(w1, g->as_white, &career_motifs);
            } else {
                g->opp_moves++;
                if (w1_side(w1, !g->as_white, 14)) {
                    g->opp_hang++;
                    career_opp_hang++;
                    if (punished_hanging_ply(w1_tmp, np, k, g->as_white)) {
                        g->opp_punished++;
                        career_opp_punished++;
                    }
                }
            }
            int sa = w1_side(w1, g->as_white, 23);
            int oa = w1_side(w1, !g->as_white, 23);
            if (sa) g->plies_ahead++;
            if (oa) g->plies_down++;
            int lead = sa ? 1 : (oa ? -1 : 0);
            if (lead != 0 && last_lead != 0 && lead != last_lead) g->lead_changes++;
            if (lead != 0) last_lead = lead;
            if (k == np) final_opp_ahead = oa;

            unsigned ph = w1_phase(w1);
            if (ph >= 3u) g->eg_plies++;
            if (ph == 4u || ph == 5u) g->syz_plies++;
            if (w1_white(w1, 9) || w1_black(w1, 9) || w1_white(w1, 10) || w1_black(w1, 10)
                || w1_white(w1, 13) || w1_black(w1, 13) || w1_white(w1, 14) || w1_black(w1, 14))
                g->tac_plies++;
        }
        /* Also credit record-level sacrifice flags (slots 6..8: queen_sac/exchange_sac/minor_sac) on wins */
        if (g->outcome == 2 && ((game_flags >> 6) & 0x7u) && g->self_sacs == 0) {
            g->self_sacs++;
            career_sacs++;
        }

        g->self_hang_rate    = g->self_moves ? (double)g->self_hang / g->self_moves : 1.0;
        g->self_blunder_rate = g->self_moves ? (double)g->self_blunders / g->self_moves : 1.0;
        g->opp_hang_rate     = g->opp_moves  ? (double)g->opp_hang  / g->opp_moves  : 1.0;
        g->punish_rate       = g->opp_hang   ? (double)g->opp_punished / g->opp_hang : 1.0;
        g->craft_density     = g->self_moves ? (double)g->self_craft / g->self_moves : 0.0;
        g->is_untimed        = (g->speed_slot < 0 && !g->has_clocks);
        g->is_short          = (g->plies < 20);
        g->is_flag_while_down = (g->outcome == 2 && g->term_slot == 7 && final_opp_ahead);
        g->wire_to_wire      = (g->outcome == 2 && g->plies_down == 0 && g->plies >= 20);
        g->competitive       = (g->outcome == 2 && !g->is_short && !g->is_untimed && !g->is_flag_while_down);

        if (g->self_moves > 0 && g->opp_moves > 0) {
            sum_self_hr += g->self_hang_rate;
            sum_self_br += g->self_blunder_rate;
            sum_opp_hr  += g->opp_hang_rate;
            hr_cnt++;
        }
        if (g->syz_plies > 0) syz_games++;
        if (g->outcome == 2) {
            total_wins++;
            if (g->is_untimed) untimed_wins++;
            if (g->is_flag_while_down) flag_down_wins++;
            if (g->competitive) comp_wins++;
            if (g->term_slot == 0) mate_wins++;
            if (g->plies_down >= 15 && !g->is_flag_while_down) comeback_wins++;
            if (g->wire_to_wire) w2w_wins++;
            if (best_elo_any_idx < 0 || g->opp_elo > ag[best_elo_any_idx].opp_elo) best_elo_any_idx = (int)i;
            if (g->competitive && (best_elo_comp_idx < 0 || g->opp_elo > ag[best_elo_comp_idx].opp_elo)) best_elo_comp_idx = (int)i;
        } else if (g->outcome == 0) total_losses++;
        else if (g->outcome == 1) total_draws++;

        /* Repertoire aggregation (group by color + base opening family name before ':') */
        if (g->opening_name[0] || g->opening_eco[0]) {
            char fam[120];
            snprintf(fam, sizeof fam, "%s", g->opening_name[0] ? g->opening_name : g->opening_eco);
            char *colon = strchr(fam, ':');
            if (colon && (colon - fam) >= 4) *colon = 0;
            char rkey[184];
            snprintf(rkey, sizeof rkey, "%c|%s", g->as_white ? 'W' : 'B', fam);
            size_t ri = nrep;
            for (size_t k = 0; k < nrep; k++) {
                if (!strcmp(reps[k].key, rkey)) { ri = k; break; }
            }
            if (ri == nrep) {
                if (nrep == crep) { crep = crep ? crep * 2 : 64; reps = realloc(reps, crep * sizeof(RepEntry)); }
                RepEntry *re = &reps[nrep++];
                memset(re, 0, sizeof *re);
                snprintf(re->key, sizeof re->key, "%s", rkey);
                snprintf(re->eco, sizeof re->eco, "%s", g->opening_eco[0] ? g->opening_eco : g->eco);
                snprintf(re->name, sizeof re->name, "%s", fam);
                re->as_white = g->as_white;
                re->best_score_metric = 1e9;
            }
            RepEntry *re = &reps[ri];
            re->games++;
            if (g->outcome == 2) re->wins++;
            else if (g->outcome == 1) re->draws++;
            else if (g->outcome == 0) re->losses++;
            if (g->opp_elo > 0) { re->opp_elo_sum += g->opp_elo; re->opp_elo_n++; }
            re->book_sum += g->book_plies;
            if (g->self_moves > 0) { re->hang_sum += g->self_hang_rate; re->blunder_sum += g->self_blunder_rate; re->rate_n++; }
            if (g->competitive) {
                double m = masterpiece_loss_score(g);
                if (m < re->best_score_metric) {
                    re->best_score_metric = m;
                    re->best_game_id = g->rec_id;
                    snprintf(re->best_opp, sizeof re->best_opp, "%s", g->opponent);
                    re->best_opp_elo = g->opp_elo;
                }
            }
        }
    }
    free(w1_tmp);
    free(ag_to_elo); free(w_elos); free(b_elos); free(rec_has_clk);

    /* Finalize Career 4D Centroids & Dispersion (Plane 3) */
    double win_loss_dist4 = 0.0, mean_disp4 = 0.0;
    if (all_cn > 0) {
        for (int d = 0; d < 4; d++) all_c[d] /= all_cn;
        if (win_cn > 0) for (int d = 0; d < 4; d++) win_c[d] /= win_cn;
        if (loss_cn > 0) for (int d = 0; d < 4; d++) loss_c[d] /= loss_cn;
        if (win_cn > 0 && loss_cn > 0) {
            double s = 0;
            for (int d = 0; d < 4; d++) { double df = win_c[d] - loss_c[d]; s += df * df; }
            win_loss_dist4 = sqrt(s);
        }
        double dsum = 0;
        for (size_t i = 0; i < nag; i++) {
            if (!ag[i].has_coord) continue;
            double s = 0;
            for (int d = 0; d < 4; d++) { double df = ag[i].coord4[d] - all_c[d]; s += df * df; }
            ag[i].dist_from_centroid = sqrt(s);
            dsum += ag[i].dist_from_centroid;
        }
        mean_disp4 = dsum / all_cn;
    }

    int used_timed_filter = (comp_wins > 0);
    lp_vec(AuditedGame *) pool = { 0 };
    for (size_t i = 0; i < nag; i++) {
        AuditedGame *g = &ag[i];
        int ok = used_timed_filter ? g->competitive : (g->outcome == 2 && !g->is_short && !g->is_flag_while_down);
        if (ok) lp_push(&pool, g);
    }

    /* Exact 5-axis Pareto frontier over pool (uncompensated discipline, mutual rigor, Elo, craft, depth/resilience) */
    for (size_t i = 0; i < pool.n; i++) {
        AuditedGame *a = pool.v[i];
        double a1 = 1.0 - a->self_blunder_rate, a2 = 1.0 - a->opp_hang_rate, a3 = (double)a->opp_elo;
        double a4 = a->craft_density + (a->self_sacs > 0 ? 0.35 : 0.0);
        double a5 = (double)(a->eg_plies > a->plies_down ? a->eg_plies : a->plies_down);
        int dominated = 0;
        for (size_t k = 0; k < pool.n; k++) {
            if (k == i) continue;
            AuditedGame *b = pool.v[k];
            double b1 = 1.0 - b->self_blunder_rate, b2 = 1.0 - b->opp_hang_rate, b3 = (double)b->opp_elo;
            double b4 = b->craft_density + (b->self_sacs > 0 ? 0.35 : 0.0);
            double b5 = (double)(b->eg_plies > b->plies_down ? b->eg_plies : b->plies_down);
            if (b1 >= a1 && b2 >= a2 && b3 >= a3 && b4 >= a4 && b5 >= a5 &&
                (b1 > a1 || b2 > a2 || b3 > a3 || b4 > a4 || b5 > a5)) {
                dominated = 1;
                break;
            }
        }
        if (!dominated) a->pareto = 1;
    }

    if (pool.n > 1) lp_sort(pool.v, pool.n, sizeof(AuditedGame *), audit_cmp_masterpiece);

    AuditedGame *lens_masterpiece = pool.n > 0 ? pool.v[0] : NULL;
    AuditedGame *lens_attack = NULL, *lens_comeback = NULL, *lens_endgame = NULL;
    for (size_t i = 0; i < pool.n; i++) {
        AuditedGame *g = pool.v[i];
        int has_atk = (g->self_sacs > 0 && g->self_blunders <= 1) || (g->wire_to_wire && g->self_blunders == 0);
        if (has_atk) {
            if (!lens_attack ||
                (g->self_sacs > 0) > (lens_attack->self_sacs > 0) ||
                ((g->self_sacs > 0) == (lens_attack->self_sacs > 0) &&
                 ((g->term_slot == 0) > (lens_attack->term_slot == 0) ||
                  ((g->term_slot == 0) == (lens_attack->term_slot == 0) &&
                   (g->self_blunders < lens_attack->self_blunders ||
                    (g->self_blunders == lens_attack->self_blunders && g->craft_density > lens_attack->craft_density))))))
                lens_attack = g;
        }
        if (g->plies_down >= 10) {
            if (!lens_comeback || g->plies_down > lens_comeback->plies_down ||
                (g->plies_down == lens_comeback->plies_down && g->self_blunder_rate < lens_comeback->self_blunder_rate))
                lens_comeback = g;
        }
        if (g->eg_plies >= 12) {
            if (!lens_endgame ||
                (g->syz_plies > 0) > (lens_endgame->syz_plies > 0) ||
                ((g->syz_plies > 0) == (lens_endgame->syz_plies > 0) &&
                 (g->self_blunder_rate < lens_endgame->self_blunder_rate - 0.02 ||
                  (fabs(g->self_blunder_rate - lens_endgame->self_blunder_rate) <= 0.02 && g->eg_plies > lens_endgame->eg_plies))))
                lens_endgame = g;
        }
    }

    /* Shortlist up to 20 games for batch salience enrichment */
    lp_vec(AuditedGame *) shortlist = { 0 };
    lp_idmap *sl_seen = lp_idmap_new();
    AuditedGame *seed_lenses[4] = { lens_masterpiece, lens_attack, lens_comeback, lens_endgame };
    for (int s = 0; s < 4; s++) {
        if (!seed_lenses[s]) continue;
        bool fr; lp_idmap_put(sl_seen, &seed_lenses[s]->rec_id, &fr);
        if (fr) lp_push(&shortlist, seed_lenses[s]);
    }
    for (size_t i = 0; i < pool.n && shortlist.n < 20; i++) {
        if (!pool.v[i]->pareto) continue;
        bool fr; lp_idmap_put(sl_seen, &pool.v[i]->rec_id, &fr);
        if (fr) lp_push(&shortlist, pool.v[i]);
    }
    for (size_t i = 0; i < pool.n && shortlist.n < 20; i++) {
        bool fr; lp_idmap_put(sl_seen, &pool.v[i]->rec_id, &fr);
        if (fr) lp_push(&shortlist, pool.v[i]);
    }
    lp_idmap_free(sl_seen);

    /* Batch salience enrichment in ONE SQL call */
    {
        lp_vec(lp_id) sl_pos = { 0 };
        size_t sl_off[21] = { 0 };
        for (size_t i = 0; i < shortlist.n; i++) {
            sl_off[i] = sl_pos.n;
            const Verts *lv = lp_chess_path_at(&line_paths, &shortlist.v[i]->line_id);
            if (lv && lv->n > 1)
                for (size_t k = 1; k < lv->n; k++) lp_push(&sl_pos, lv->id[k]);
        }
        sl_off[shortlist.n] = sl_pos.n;
        if (sl_pos.n > 0) {
            int64_t *dfs = calloc(sl_pos.n, sizeof(int64_t));
            double *bits = calloc(sl_pos.n, sizeof(double));
            fetch_salience_batch(pg, sl_pos.v, sl_pos.n, dfs, bits);
            for (size_t i = 0; i < shortlist.n; i++) {
                size_t a = sl_off[i], b = sl_off[i + 1];
                AuditedGame *g = shortlist.v[i];
                double sb = 0.0, pb = 0.0;
                int np = 0;
                for (size_t k = a; k < b; k++) {
                    if (!np && dfs[k] <= 1) np = (int)(k - a + 1);
                    sb += bits[k];
                    if (bits[k] > pb) pb = bits[k];
                }
                g->enriched = 1;
                g->novelty_ply = np;
                g->mean_bits = (b > a) ? sb / (double)(b - a) : 0.0;
                g->peak_bits = pb;
            }
            free(dfs); free(bits);
        }
        lp_vec_free(&sl_pos);
    }

    /* Plane 3: Fast geodesic GiST nomination on Winning 4D Style Centroid + top 4 signature wins (~350ms total!) */
    TwinGame style_twins[6];
    size_t n_style_twins = (win_cn > 0)
        ? find_4d_twins_fast(pg, NULL, NULL, win_c, 6, 0, style_twins)
        : 0;

    size_t twin_probes = shortlist.n < 2 ? shortlist.n : 2;
    for (size_t i = 0; i < twin_probes; i++) {
        AuditedGame *g = shortlist.v[i];
        TwinGame tw[3];
        size_t nt = find_4d_twins_fast(pg, &g->rec_id, &g->line_id, NULL, 3, 1, tw);
        if (nt > 0) {
            g->has_twin = 1;
            g->twin = tw[0];
        }
    }

    AuditedGame *lens_original = NULL, *lens_gm_twin = NULL;
    for (size_t i = 0; i < shortlist.n; i++) {
        AuditedGame *g = shortlist.v[i];
        if (g->enriched && g->self_blunder_rate <= 0.12) {
            if (!lens_original || g->mean_bits > lens_original->mean_bits) lens_original = g;
        }
        if (g->has_twin) {
            if (!lens_gm_twin ||
                (g->twin.titled > lens_gm_twin->twin.titled) ||
                (g->twin.titled == lens_gm_twin->twin.titled && g->twin.frechet < lens_gm_twin->twin.frechet))
                lens_gm_twin = g;
        }
    }

    if (nrep > 1) lp_sort(reps, nrep, sizeof(RepEntry), rep_cmp);

    /* Plane 4: Career cross-corpus testimony tied to top repertoire (names + ECOs) & dominant motifs */
    const char *career_terms[12];
    size_t nct = 0;
    if (nrep > 0 && reps[0].name[0]) career_terms[nct++] = reps[0].name;
    if (nrep > 0 && reps[0].eco[0])  career_terms[nct++] = reps[0].eco;
    if (nrep > 1 && reps[1].name[0]) career_terms[nct++] = reps[1].name;
    if (nrep > 1 && reps[1].eco[0])  career_terms[nct++] = reps[1].eco;
    if (career_sacs > 0) career_terms[nct++] = "sacrifice";
    if (mate_wins > 0) career_terms[nct++] = "checkmate";
    if (career_motifs.forks > 0) career_terms[nct++] = "fork";
    if (career_motifs.pins > 0) career_terms[nct++] = "pin";
    if (career_motifs.passed_pawn > 0) career_terms[nct++] = "passed pawn";
    if (syz_games > 0) career_terms[nct++] = "endgame";

    /* Emit full JSON response */
    lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"name\":"); lp_chess_emit_str(&o, name);
    lp_chess_emit_fide_profile_json(&o, &fide);
    lp_buf_fmt(&o,
        ",\"corpus_profile\":{\"total_games\":%zu,\"wins\":%d,\"losses\":%d,\"draws\":%d,"
        "\"competitive_wins\":%d,\"used_timed_filter\":%s,\"untimed_wins\":%d,\"flag_while_down_wins\":%d,"
        "\"checkmate_wins\":%d,\"comeback_wins\":%d,\"wire_to_wire_wins\":%d,\"syzygy_games\":%d,"
        "\"verified_sacrifices\":%d,\"career_punish_rate\":%.4f,"
        "\"avg_plies\":%.1f,\"avg_self_hanging_rate\":%.4f,\"avg_self_blunder_rate\":%.4f,\"avg_opp_hanging_rate\":%.4f,"
        "\"phase_discipline\":{\"opening\":",
        nag, total_wins, total_losses, total_draws,
        comp_wins, used_timed_filter ? "true" : "false", untimed_wins, flag_down_wins,
        mate_wins, comeback_wins, w2w_wins, syz_games,
        career_sacs, career_opp_hang ? (double)career_opp_punished / career_opp_hang : 1.0,
        nag ? (double)sum_plies / (double)nag : 0.0,
        hr_cnt ? sum_self_hr / hr_cnt : 0.0,
        hr_cnt ? sum_self_br / hr_cnt : 0.0,
        hr_cnt ? sum_opp_hr / hr_cnt : 0.0);
    emit_phase_stats(&o, &career_phase[0]);
    lp_buf_cstr(&o, ",\"middlegame\":"); emit_phase_stats(&o, &career_phase[1]);
    lp_buf_cstr(&o, ",\"endgame\":"); emit_phase_stats(&o, &career_phase[2]);
    lp_buf_fmt(&o,
        "},\"style_4d\":{\"plane\":3,\"win_loss_separation\":%.5f,\"dispersion\":%.5f,\"games_mapped\":%d},\"motifs\":",
        win_loss_dist4, mean_disp4, all_cn);
    emit_motif_counts(&o, &career_motifs);
    lp_buf_fmt(&o,
        ",\"terminations\":{\"mate\":%d,\"resign\":%d,\"draw_agreement\":%d,\"stalemate\":%d,"
        "\"repetition\":%d,\"insufficient\":%d,\"fifty_move\":%d,\"time_forfeit\":%d,\"tablebase\":%d,\"unterminated\":%d,\"unknown\":%d},"
        "\"speeds\":{\"ultrabullet\":%d,\"bullet\":%d,\"blitz\":%d,\"rapid\":%d,\"classical\":%d,\"correspondence\":%d,\"untimed\":%d}}",
        term_hist[0], term_hist[1], term_hist[2], term_hist[3], term_hist[4],
        term_hist[5], term_hist[6], term_hist[7], term_hist[8], term_hist[9], term_hist[10],
        spd_hist[0], spd_hist[1], spd_hist[2], spd_hist[3], spd_hist[4], spd_hist[5], spd_hist[6]);

    /* Career 4D Style Grandmaster Kinship */
    lp_buf_cstr(&o, ",\"career_style_twins\":[");
    for (size_t i = 0; i < n_style_twins; i++) {
        char rhex[33]; api_hex_id(&style_twins[i].rec_id, rhex);
        if (i) lp_buf_byte(&o, ',');
        lp_buf_fmt(&o, "{\"id\":\"%s\",\"white\":", rhex);
        lp_chess_emit_str(&o, style_twins[i].white);
        lp_buf_cstr(&o, ",\"black\":"); lp_chess_emit_str(&o, style_twins[i].black);
        lp_buf_fmt(&o, ",\"white_elo\":%d,\"black_elo\":%d,\"result\":", style_twins[i].white_elo, style_twins[i].black_elo);
        lp_chess_emit_str(&o, style_twins[i].result);
        lp_buf_cstr(&o, ",\"eco\":"); lp_chess_emit_str(&o, style_twins[i].eco[0] ? style_twins[i].eco : NULL);
        lp_buf_fmt(&o, ",\"plies\":%d,\"titled\":%s,\"geodesic_4d\":%.5f}",
                   style_twins[i].plies, style_twins[i].titled ? "true" : "false", style_twins[i].geodesic);
    }
    lp_buf_byte(&o, ']');

    /* Opening Repertoire Matrix (top 24 families across White & Black) */
    lp_buf_cstr(&o, ",\"repertoire\":[");
    size_t nrep_out = nrep < 24 ? nrep : 24;
    for (size_t i = 0; i < nrep_out; i++) {
        const RepEntry *re = &reps[i];
        int scored = re->wins + re->draws + re->losses;
        double score = scored ? ((double)re->wins + 0.5 * re->draws) / scored : 0.0;
        if (i) lp_buf_byte(&o, ',');
        lp_buf_cstr(&o, "{\"eco\":"); lp_chess_emit_str(&o, re->eco[0] ? re->eco : NULL);
        lp_buf_cstr(&o, ",\"name\":"); lp_chess_emit_str(&o, re->name);
        lp_buf_fmt(&o,
            ",\"as_white\":%s,\"games\":%d,\"wins\":%d,\"draws\":%d,\"losses\":%d,\"score\":%.4f,"
            "\"avg_opp_elo\":%d,\"avg_hang_rate\":%.4f,\"avg_blunder_rate\":%.4f,\"avg_book_plies\":%.1f",
            re->as_white ? "true" : "false", re->games, re->wins, re->draws, re->losses, score,
            re->opp_elo_n ? (int)(re->opp_elo_sum / re->opp_elo_n) : 0,
            re->rate_n ? re->hang_sum / re->rate_n : 0.0,
            re->rate_n ? re->blunder_sum / re->rate_n : 0.0,
            re->games ? (double)re->book_sum / re->games : 0.0);
        if (re->best_score_metric < 1e8) {
            char bhex[33]; api_hex_id(&re->best_game_id, bhex);
            lp_buf_fmt(&o, ",\"best_game\":{\"id\":\"%s\",\"opponent\":", bhex);
            lp_chess_emit_str(&o, re->best_opp);
            lp_buf_fmt(&o, ",\"opp_elo\":%d}}", re->best_opp_elo);
        } else {
            lp_buf_cstr(&o, ",\"best_game\":null}");
        }
    }
    lp_buf_byte(&o, ']');

    /* Notable caveats */
    lp_buf_cstr(&o, ",\"notable_caveats\":[");
    int ncav = 0;
    if (best_elo_any_idx >= 0 && best_elo_any_idx != best_elo_comp_idx && ag[best_elo_any_idx].is_untimed) {
        char rbuf[256];
        snprintf(rbuf, sizeof rbuf, "Highest-rated opponent (%s, %d) was untimed with no clock data — excluded from competitive best-game lenses.",
                 ag[best_elo_any_idx].opponent, ag[best_elo_any_idx].opp_elo);
        emit_audited_game(&o, &ag[best_elo_any_idx], "untimed_highest_elo", rbuf);
        ncav++;
    }
    if (flag_down_wins > 0) {
        for (size_t i = 0; i < nag; i++) {
            if (ag[i].is_flag_while_down) {
                if (ncav++) lp_buf_byte(&o, ',');
                emit_audited_game(&o, &ag[i], "flag_while_down",
                    "Won on time while opponent held material advantage — kept in record but excluded from best-game lenses.");
                break;
            }
        }
    }
    lp_buf_byte(&o, ']');

    /* Six transparent signature game lenses */
    lp_buf_cstr(&o, ",\"signature_games\":[");
    int nsig = 0;
    char reason[340];
    if (lens_masterpiece) {
        if (lens_masterpiece->opp_hang >= 2) {
            snprintf(reason, sizeof reason,
                "Best multi-plane balance across %d plies vs %s (%d): %d verified blunder(s) (%.1f%%), %d forcing sacrifice(s), %.0f%% tactical punishment rate.",
                lens_masterpiece->plies, lens_masterpiece->opponent, lens_masterpiece->opp_elo,
                lens_masterpiece->self_blunders, lens_masterpiece->self_blunder_rate * 100.0,
                lens_masterpiece->self_sacs, lens_masterpiece->punish_rate * 100.0);
        } else {
            snprintf(reason, sizeof reason,
                "Best multi-plane balance across %d plies vs %s (%d): %d verified blunder(s) (%.1f%%), opponent left only %d hanging piece(s), %d craft signals.",
                lens_masterpiece->plies, lens_masterpiece->opponent, lens_masterpiece->opp_elo,
                lens_masterpiece->self_blunders, lens_masterpiece->self_blunder_rate * 100.0,
                lens_masterpiece->opp_hang, lens_masterpiece->self_craft);
        }
        emit_audited_game(&o, lens_masterpiece, "masterpiece", reason); nsig++;
    }
    if (lens_attack) {
        if (lens_attack->self_sacs > 0) {
            snprintf(reason, sizeof reason,
                "Verified tactical brilliancy: %d forcing sacrifice(s), %d verified blunder(s), %d craft signals across %d plies vs %s (%d).",
                lens_attack->self_sacs, lens_attack->self_blunders, lens_attack->self_craft,
                lens_attack->plies, lens_attack->opponent, lens_attack->opp_elo);
        } else {
            snprintf(reason, sizeof reason,
                "Wire-to-wire dominance: 0 plies ever down material, 0 verified blunders, %d craft signals across %d plies.",
                lens_attack->self_craft, lens_attack->plies);
        }
        if (nsig++) lp_buf_byte(&o, ',');
        emit_audited_game(&o, lens_attack, "cleanest_attack", reason);
    }
    if (lens_comeback) {
        snprintf(reason, sizeof reason,
            "Deepest fighting comeback: trailed in material for %d plies (%d lead changes) while punishing %.0f%% of opponent slips.",
            lens_comeback->plies_down, lens_comeback->lead_changes, lens_comeback->punish_rate * 100.0);
        if (nsig++) lp_buf_byte(&o, ',');
        emit_audited_game(&o, lens_comeback, "greatest_comeback", reason);
    }
    if (lens_endgame) {
        snprintf(reason, sizeof reason,
            "Finest endgame conversion: %d endgame plies (%d Syzygy <=7-piece plies) with %.1f%% verified blunder rate.",
            lens_endgame->eg_plies, lens_endgame->syz_plies, lens_endgame->self_blunder_rate * 100.0);
        if (nsig++) lp_buf_byte(&o, ',');
        emit_audited_game(&o, lens_endgame, "finest_endgame", reason);
    }
    if (lens_original) {
        snprintf(reason, sizeof reason,
            "Highest substrate originality in a clean win: %.2f mean self-information bits (peak %.2f), entering unique territory at ply %d.",
            lens_original->mean_bits, lens_original->peak_bits, lens_original->novelty_ply);
        if (nsig++) lp_buf_byte(&o, ',');
        emit_audited_game(&o, lens_original, "most_original", reason);
    }
    if (lens_gm_twin) {
        snprintf(reason, sizeof reason,
            "Plane 3 geometric twin: 4D B^4 Fréchet distance %.5f to %s (%d) vs %s (%d).",
            lens_gm_twin->twin.frechet, lens_gm_twin->twin.white, lens_gm_twin->twin.white_elo,
            lens_gm_twin->twin.black, lens_gm_twin->twin.black_elo);
        if (nsig++) lp_buf_byte(&o, ',');
        emit_audited_game(&o, lens_gm_twin, "gm_twin", reason);
    }
    lp_buf_byte(&o, ']');

    /* Pareto frontier & top sortable candidates */
    lp_buf_cstr(&o, ",\"pareto_frontier\":[");
    int npf = 0;
    for (size_t i = 0; i < pool.n && npf < limit; i++) {
        if (!pool.v[i]->pareto) continue;
        if (npf++) lp_buf_byte(&o, ',');
        emit_audited_game(&o, pool.v[i], NULL, NULL);
    }
    lp_buf_cstr(&o, "],\"candidates\":[");
    size_t ncand_out = pool.n < (size_t)limit ? pool.n : (size_t)limit;
    for (size_t i = 0; i < ncand_out; i++) {
        if (i) lp_buf_byte(&o, ',');
        emit_audited_game(&o, pool.v[i], NULL, NULL);
    }
    lp_buf_cstr(&o, "],\"cross_corpus\":");
    collect_cross_corpus_bridges(pg, rd, career_terms, nct, &o);
    lp_buf_byte(&o, '}');

    api_reply_buf(c, 200, &o);

    free(reps);
    lp_vec_free(&shortlist);
    lp_vec_free(&pool);
    lp_idmap_free(pos_masks);
    lp_idmap_free(rec_masks);
    lp_chess_paths_free(&line_paths);
    lp_vec_free(&rec_ids);
    lp_vec_free(&line_ids);
    free(ag);
    lp_chess_fide_profile_free(&fide);
    reader_free(rd);
}
