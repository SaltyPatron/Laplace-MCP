#include "api_chess_internal.h"
#include <unicode/uchar.h>

lp_id lp_chess_T_FIDE;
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

int lp_chess_fide_ready(void){
    static int done = 0;
    if (done) return 1;
    if (!TX) return 0;
    if (!lp_text_id(TX, "FIDE", 4, &lp_chess_T_FIDE)) return 0;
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
void lp_chess_fide_profile_free(FideProfile *p){
    free(p->name);
    free(p->federation);
    for (size_t i = 0; i < p->aliases.n; i++) free(p->aliases.v[i].name);
    lp_vec_free(&p->aliases);
    memset(p, 0, sizeof *p);
}
int lp_chess_alias_cmp(const void *a, const void *b){
    const FideAlias *x = (const FideAlias *)a, *y = (const FideAlias *)b;
    if (x->games != y->games) return x->games > y->games ? -1 : 1;
    if (x->kind != y->kind) return x->kind < y->kind ? -1 : 1;
    const char *nx = x->name ? x->name : "", *ny = y->name ? y->name : "";
    return strcmp(nx, ny);
}

static int utf8_lower_copy(const char *s, size_t len, char *out, size_t out_cap, size_t *out_len){
    int changed = 0;
    size_t pos = 0, w = 0;
    while (pos < len) {
        uint32_t cp = 0;
        size_t before = pos;
        if (!lp_utf8_next((const uint8_t *)s, len, &pos, &cp)) {
            if (w + 1 >= out_cap) return 0;
            out[w++] = s[before];
            pos = before + 1;
            continue;
        }
        UChar32 low = u_tolower((UChar32)cp);
        if ((uint32_t)low != cp) changed = 1;
        uint8_t enc[4];
        size_t elen = lp_utf8_put((uint32_t)low, enc);
        if (w + elen >= out_cap) return 0;
        memcpy(out + w, enc, elen);
        w += elen;
    }
    out[w] = '\0';
    if (out_len) *out_len = w;
    return changed;
}
static int utf8_has_upper(const char *s){
    if (!s) return 0;
    size_t len = strlen(s), pos = 0;
    while (pos < len) {
        uint32_t cp = 0;
        if (!lp_utf8_next((const uint8_t *)s, len, &pos, &cp)) { pos++; continue; }
        if (u_isupper((UChar32)cp)) return 1;
    }
    return 0;
}
static int utf8_ieq(const char *a, const char *b){
    if (!a || !b) return 0;
    size_t la = strlen(a), lb = strlen(b), pa = 0, pb = 0;
    while (pa < la && pb < lb) {
        uint32_t ca = 0, cb = 0;
        if (!lp_utf8_next((const uint8_t *)a, la, &pa, &ca)) return 0;
        if (!lp_utf8_next((const uint8_t *)b, lb, &pb, &cb)) return 0;
        if (u_foldCase((UChar32)ca, U_FOLD_CASE_DEFAULT) != u_foldCase((UChar32)cb, U_FOLD_CASE_DEFAULT))
            return 0;
    }
    return pa == la && pb == lb;
}
static int utf8_upper_copy(const char *s, size_t len, char *out, size_t out_cap, size_t *out_len){
    int changed = 0;
    size_t pos = 0, w = 0;
    while (pos < len) {
        uint32_t cp = 0;
        size_t before = pos;
        if (!lp_utf8_next((const uint8_t *)s, len, &pos, &cp)) {
            if (w + 1 >= out_cap) return 0;
            out[w++] = s[before];
            pos = before + 1;
            continue;
        }
        UChar32 up = u_toupper((UChar32)cp);
        if ((uint32_t)up != cp) changed = 1;
        uint8_t enc[4];
        size_t elen = lp_utf8_put((uint32_t)up, enc);
        if (w + elen >= out_cap) return 0;
        memcpy(out + w, enc, elen);
        w += elen;
    }
    out[w] = '\0';
    if (out_len) *out_len = w;
    return changed;
}
static int utf8_title_copy(const char *s, size_t len, char *out, size_t out_cap, size_t *out_len){
    int changed = 0, next_up = 1;
    size_t pos = 0, w = 0;
    while (pos < len) {
        uint32_t cp = 0;
        size_t before = pos;
        if (!lp_utf8_next((const uint8_t *)s, len, &pos, &cp)) {
            if (w + 1 >= out_cap) return 0;
            out[w++] = s[before];
            pos = before + 1;
            next_up = 1;
            continue;
        }
        UChar32 c = (UChar32)cp;
        UChar32 out_c = next_up ? u_toupper(c) : u_tolower(c);
        if ((uint32_t)out_c != cp) changed = 1;
        next_up = (cp == '-' || cp == '_' || cp == ' ' || cp == '.');
        uint8_t enc[4];
        size_t elen = lp_utf8_put((uint32_t)out_c, enc);
        if (w + elen >= out_cap) return 0;
        memcpy(out + w, enc, elen);
        w += elen;
    }
    out[w] = '\0';
    if (out_len) *out_len = w;
    return changed;
}
static void push_unique_id(ChessIdVec *out, const lp_id *id){
    for (size_t i = 0; i < out->n; i++)
        if (lp_id_eq(&out->v[i], id)) return;
    lp_push(out, *id);
}
/* Deterministic local case-variant handle IDs (exact, lowercase, uppercase, segment-titlecase)
 * computed in microseconds with zero full-roster scans. Callers can pass these directly into
 * GIN seat probes (laplace_chess_player / lp_chess_resolve_fide_links). */
void lp_chess_collect_case_variant_handles(PGconn *pg, const char *probe, ChessIdVec *out){
    (void)pg;
    if (!TX || !probe || !*probe) return;
    size_t len = strlen(probe);
    if (len > 256) return;
    lp_id pid;
    if (lp_text_id(TX, probe, len, &pid)) push_unique_id(out, &pid);

    size_t cap = len * 4 + 4, vlen = 0;
    char *buf = lp_alloc(cap);
    if (utf8_lower_copy(probe, len, buf, cap, &vlen) && lp_text_id(TX, buf, vlen, &pid))
        push_unique_id(out, &pid);
    if (utf8_upper_copy(probe, len, buf, cap, &vlen) && lp_text_id(TX, buf, vlen, &pid))
        push_unique_id(out, &pid);
    if (utf8_title_copy(probe, len, buf, cap, &vlen) && lp_text_id(TX, buf, vlen, &pid))
        push_unique_id(out, &pid);
    lp_free(buf);
}

/* Resolve each name in names[0..nnames-1] to a UNIQUE FIDE node ["FIDE", digits] via attested
 * 3-part identity claims ("FIDE registered player name", "Chess.com username", "Lichess username").
 * Names shared by >1 distinct FIDE node remain unlinked (has_fide = 0; never fabricated merges). */
void lp_chess_resolve_fide_links(PGconn *pg, Reader *rd, const lp_id *names, size_t nnames, int load_titles, FideLink *out){
    memset(out, 0, sizeof(FideLink) * (nnames ? nnames : 1));
    if (!nnames) return;
    const lp_id rels[3] = { T_FIDE_NAME, T_CHESSCOM_USER, T_LICHESS_USER };
    typedef struct { int src; lp_id fnode; } CandHit;
    lp_vec(CandHit) hits = { 0 };
    lp_vec(lp_id) cand_fnodes = { 0 };
    lp_idmap *cand_seen = lp_idmap_new();

    lp_vec(lp_id) online_names = { 0 };
    lp_vec(int) online_src = { 0 };
    if (rd) reader_prefetch(rd, names, nnames, 128);
    for (size_t i = 0; i < nnames; i++) {
        lp_push(&online_names, names[i]);
        lp_push(&online_src, (int)i);
        if (rd) {
            char *tx = reader_text(rd, &names[i], 0);
            if (tx) {
                size_t tl = strlen(tx);
                if (tl > 0) {
                    size_t cap = tl * 4 + 1, low_len = 0;
                    char *low = lp_alloc(cap);
                    lp_id low_id;
                    if (utf8_lower_copy(tx, tl, low, cap, &low_len) &&
                        lp_text_id(TX, low, low_len, &low_id) &&
                        !lp_id_eq(&low_id, &names[i])) {
                        lp_push(&online_names, low_id);
                        lp_push(&online_src, (int)i);
                    }
                    lp_free(low);
                }
                free(tx);
            }
        }
    }

    for (int r = 0; r < 3; r++) {
        const lp_id *qnames = (r == 0) ? names : online_names.v;
        size_t qn = (r == 0) ? nnames : online_names.n;
        int nh = 0;
        Hold *h = lp_chess_holds_claims_req(pg, qnames, (int)qn, &rels[r], -1, 0, 0, NULL, &nh);
        for (int k = 0; k < nh; k++) {
            if (!h[k].claim || h[k].src < 0 || (size_t)h[k].src >= qn) continue;
            Verts v = lp_chess_verts_of(h[k].path, (size_t)h[k].path_len);
            if (v.n == 3 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && v.said[1] == 0 && v.said[2] == 0
                && lp_id_eq(&v.id[1], &rels[r]) && lp_id_eq(&v.id[2], &qnames[h[k].src])) {
                int orig_src = (r == 0) ? h[k].src : online_src.v[h[k].src];
                lp_push(&hits, ((CandHit){ orig_src, v.id[0] }));
                bool fr; lp_idmap_put(cand_seen, &v.id[0], &fr);
                if (fr) lp_push(&cand_fnodes, v.id[0]);
            }
            lp_chess_verts_free(&v);
        }
        holds_free(h, nh);
    }
    lp_vec_free(&online_names);
    lp_vec_free(&online_src);
    lp_idmap_free(cand_seen);
    if (!cand_fnodes.n) { lp_vec_free(&hits); lp_vec_free(&cand_fnodes); return; }

    Paths fp; lp_chess_paths_read(pg, cand_fnodes.v, cand_fnodes.n, &fp);
    lp_idmap *valid_fn = lp_idmap_sized(sizeof(lp_id)); /* fnode -> digits_id */
    lp_vec(lp_id) digit_ids = { 0 };
    for (size_t i = 0; i < cand_fnodes.n; i++) {
        const Verts *fv = lp_chess_path_at(&fp, &cand_fnodes.v[i]);
        if (fv && fv->n == 2 && lp_id_eq(&fv->id[0], &lp_chess_T_FIDE)) {
            bool fr; size_t at = lp_idmap_put(valid_fn, &cand_fnodes.v[i], &fr);
            if (fr) {
                *(lp_id *)lp_idmap_at(valid_fn, at) = fv->id[1];
                lp_push(&digit_ids, fv->id[1]);
            }
        }
    }
    lp_chess_paths_free(&fp);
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
        int ok = lp_chess_parse_uint_str(dt, &num) && num > 0;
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
            Hold *h = lp_chess_holds_claims_req(pg, u_fnodes.v, (int)u_fnodes.n, NULL, -1, 1, 1, NULL, &nh);
            for (int k = 0; k < nh; k++) {
                if (!h[k].claim || h[k].src < 0 || (size_t)h[k].src >= u_fnodes.n) continue;
                Verts v = lp_chess_verts_of(h[k].path, (size_t)h[k].path_len);
                if (v.n == 2 && (v.said[0] == 0 || v.said[0] == LP_SAID_TUPLE) && v.said[1] == 0
                    && lp_id_eq(&v.id[0], &u_fnodes.v[h[k].src])) {
                    int ti = fide_title_index(&v.id[1]);
                    if (ti >= 0) fide_best_update(&best_title[h[k].src], &h[k], &v.id[1], ti);
                }
                lp_chess_verts_free(&v);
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
int lp_chess_load_fide_profile(PGconn *pg, Reader *rd, const lp_id *fnode, const char *fide_digits, FideProfile *prof){
    memset(prof, 0, sizeof *prof);
    int nh = 0;
    Hold *h = lp_chess_holds_claims_req(pg, fnode, 1, NULL, -1, 1, 1, NULL, &nh);
    if (!nh) { holds_free(h, nh); return 0; }

    FideBest b_fed = { 0 }, b_std = { 0 }, b_rapid = { 0 }, b_blitz = { 0 }, b_byear = { 0 };
    FideBest b_title = { 0 }, b_sex = { 0 }, b_flag = { 0 };
    lp_strmap *alias_idx = lp_strmap_sized(sizeof(int));

    for (int k = 0; k < nh; k++) {
        if (!h[k].claim) continue;
        Verts v = lp_chess_verts_of(h[k].path, (size_t)h[k].path_len);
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

                if (is_alias && !lp_chess_cp_is(val, '?') && !lp_chess_cp_is(val, '-')) {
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
        lp_chess_verts_free(&v);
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
    { unsigned u = 0; if (b_byear.has && lp_chess_uint_from_reader(rd, &b_byear.val, &u) && u > 0) { prof->has_birth_year = 1; prof->birth_year = (int)u; } }
    { unsigned u = 0; if (b_std.has && lp_chess_uint_from_reader(rd, &b_std.val, &u) && u > 0) { prof->has_standard = 1; prof->standard = (int)u; } }
    { unsigned u = 0; if (b_rapid.has && lp_chess_uint_from_reader(rd, &b_rapid.val, &u) && u > 0) { prof->has_rapid = 1; prof->rapid = (int)u; } }
    { unsigned u = 0; if (b_blitz.has && lp_chess_uint_from_reader(rd, &b_blitz.val, &u) && u > 0) { prof->has_blitz = 1; prof->blitz = (int)u; } }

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
    /* Collapse ASCII-case-equivalent online handles (e.g. MagnusCarlsen vs magnuscarlsen
     * on Chess.com/Lichess) into one canonical alias row; on_chess_player still queries
     * all case variants in the database and aggregates their game counts onto this row. */
    size_t out_n = 0;
    for (size_t i = 0; i < prof->aliases.n; i++) {
        FideAlias cur = prof->aliases.v[i];
        int merged = 0;
        if (cur.kind != ALIAS_FIDE && cur.name && *cur.name) {
            for (size_t j = 0; j < out_n; j++) {
                FideAlias *dst = &prof->aliases.v[j];
                if (dst->kind != cur.kind || !dst->name || !utf8_ieq(dst->name, cur.name)) continue;
                int cu = utf8_has_upper(cur.name), du = utf8_has_upper(dst->name);
                int better = 0;
                if (cu != du) better = cu > du;
                else if (cur.stood != dst->stood) better = cur.stood > dst->stood;
                else if (cur.stood && cur.rating != dst->rating) better = cur.rating > dst->rating;
                else if (cur.stood && cur.matches != dst->matches) better = cur.matches > dst->matches;
                else better = strcmp(cur.name, dst->name) < 0;
                if (better) {
                    free(dst->name);
                    *dst = cur;
                } else {
                    free(cur.name);
                }
                merged = 1;
                break;
            }
        }
        if (!merged) prof->aliases.v[out_n++] = cur;
    }
    prof->aliases.n = out_n;
    return 1;
}

static void emit_opt_int(lp_buf *o, const char *key, int has, int val){
    if (has) lp_buf_fmt(o, ",\"%s\":%d", key, val);
    else lp_buf_fmt(o, ",\"%s\":null", key);
}
void lp_chess_emit_fide_profile_json(lp_buf *o, const FideProfile *fide){
    if (!fide || !fide->valid) {
        lp_buf_cstr(o, ",\"fide\":null,\"aliases\":[]");
        return;
    }
    lp_buf_cstr(o, ",\"fide\":{\"id\":"); lp_chess_emit_str(o, fide->id[0] ? fide->id : NULL);
    lp_buf_cstr(o, ",\"name\":"); lp_chess_emit_str(o, fide->name);
    lp_buf_cstr(o, ",\"title\":"); lp_chess_emit_str(o, fide->title);
    lp_buf_cstr(o, ",\"federation\":"); lp_chess_emit_str(o, fide->federation);
    lp_buf_cstr(o, ",\"sex\":"); lp_chess_emit_str(o, fide->sex);
    lp_buf_cstr(o, ",\"flag\":"); lp_chess_emit_str(o, fide->flag);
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
        lp_chess_emit_str(o, a->name);
        lp_buf_fmt(o, ",\"kind\":\"%s\",\"games\":%ld}", alias_kind_str(a->kind), a->games);
    }
    lp_buf_byte(o, ']');
}
