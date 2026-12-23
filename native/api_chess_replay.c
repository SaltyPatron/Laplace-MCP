#include "api_chess_internal.h"

static void uci_of(const Bd *b, const Mv *m, int c960, char *out){
    Bd tmp = *b;
    tmp.c960 = (uint8_t)(c960 != 0);
    lp_chess_move_uci(m, &tmp, out);
}
static void fen_full(const Bd *b, int half, int full, char *out){
    size_t n = lp_chess_fen_of(b, out);
    snprintf(out + n, LP_CHESS_FEN + 24 - n, " %d %d", half, full);
}

/* Decode non-standard start board P0 from either flat [ps_0..ps_{k-1}, side, castling, ep, ...]
 * or legacy 4-child [board, side, castling, ep, ...] DAG node.
 * NOTE: lp_chess_paths_add_ids reallocates p->v, so copy IDs out before adding new paths and re-resolve Verts* afterward. */
static int decode_position_db(PGconn *pg, Reader *rd, const lp_id *pos_id, const LpChessLaw *law, Bd *b){
    Paths p; lp_chess_paths_init(&p);
    lp_chess_paths_add_ids(pg, pos_id, 1, &p);
    const Verts *k = lp_chess_path_at(&p, pos_id);
    if (!k || k->n < 4 || k->n > 70) { lp_chess_paths_free(&p); return 0; }
    size_t k_n = k->n;
    lp_id k_ids[70]; memcpy(k_ids, k->id, sizeof(lp_id) * k_n);
    size_t si = k_n; int64_t side = -1;
    for (size_t i = 1; i + 2 < k_n; i++) {
        int64_t cp = lp_tier0_codepoint(T0, &k_ids[i]);
        if (cp == 'w' || cp == 'b') { si = i; side = cp; break; }
    }
    if (si == k_n || si + 3 > k_n || k_n > si + 6) { lp_chess_paths_free(&p); return 0; }

    lp_id *ps_ids = NULL; size_t ps_n = 0;
    if (si == 1) {
        lp_id lvl1[3] = { k_ids[0], k_ids[2], k_ids[3] };
        lp_chess_paths_add_ids(pg, lvl1, 3, &p);
        const Verts *b0 = lp_chess_path_at(&p, &k_ids[0]);
        if (!b0 || b0->n < 2) { lp_chess_paths_free(&p); return 0; }
        /* Legacy 4-child board node vs flat single-piece position */
        if (b0->n == 2 && lp_tier0_codepoint(T0, &b0->id[0]) >= 0) {
            ps_n = 1;
            ps_ids = malloc(sizeof(lp_id));
            if (!ps_ids) { lp_chess_paths_free(&p); return 0; }
            ps_ids[0] = k_ids[0];
        } else {
            ps_n = b0->n;
            ps_ids = malloc(sizeof(lp_id) * ps_n);
            if (!ps_ids) { lp_chess_paths_free(&p); return 0; }
            memcpy(ps_ids, b0->id, sizeof(lp_id) * ps_n);
            lp_chess_paths_add_ids(pg, ps_ids, ps_n, &p);
        }
    } else {
        ps_n = si;
        ps_ids = malloc(sizeof(lp_id) * ps_n);
        if (!ps_ids) { lp_chess_paths_free(&p); return 0; }
        memcpy(ps_ids, k_ids, sizeof(lp_id) * ps_n);
        lp_id tail[2] = { k_ids[si + 1], k_ids[si + 2] };
        lp_chess_paths_add_ids(pg, ps_ids, ps_n, &p);
        lp_chess_paths_add_ids(pg, tail, 2, &p);
    }

    lp_vec(lp_id) sqs = { 0 };
    for (size_t i = 0; i < ps_n; i++) {
        const Verts *two = lp_chess_path_at(&p, &ps_ids[i]);
        if (!two || two->n != 2) { lp_vec_free(&sqs); free(ps_ids); lp_chess_paths_free(&p); return 0; }
        lp_push(&sqs, two->id[1]);
    }
    lp_chess_paths_add_ids(pg, sqs.v, sqs.n, &p);
    lp_vec_free(&sqs);

    const Verts *cm = lp_chess_path_at(&p, &k_ids[si + 1]), *epv = lp_chess_path_at(&p, &k_ids[si + 2]);
    if (!cm || cm->n != 2) { free(ps_ids); lp_chess_paths_free(&p); return 0; }

    memset(b, 0, sizeof *b);
    b->side = side == 'b';
    b->ep = -1;
    b->law = law;
    b->c960 = (uint8_t)(law && law->c960);
    for (size_t i = 0; i < ps_n; i++) {
        const Verts *two = lp_chess_path_at(&p, &ps_ids[i]);
        const Verts *sq = two ? lp_chess_path_at(&p, &two->id[1]) : NULL;
        if (!two || !sq || sq->n != 2) { free(ps_ids); lp_chess_paths_free(&p); return 0; }
        int64_t pc = lp_tier0_codepoint(T0, &two->id[0]);
        int64_t fch = lp_tier0_codepoint(T0, &sq->id[0]), rch = lp_tier0_codepoint(T0, &sq->id[1]);
        const char *w = pc > 0 && pc < 128 && pc != '.' ? strchr(PIECES, toupper((int)pc)) : NULL;
        if (!w || fch < 'a' || fch > 'h' || rch < '1' || rch > '8') { free(ps_ids); lp_chess_paths_free(&p); return 0; }
        b->sq[(rch - '1') * 8 + (fch - 'a')] = (int8_t)((w - PIECES) * (isupper((int)pc) ? 1 : -1));
    }
    free(ps_ids);
    for (int c = 0; c < 2; c++) {
        unsigned m = 0;
        if (!lp_chess_uint_from_reader(rd, &cm->id[c], &m)) { lp_chess_paths_free(&p); return 0; }
        int ks = king_sq(b, c);
        for (int f = 0; f < 8; f++) if ((m & (0x80u >> f)) && !(ks >= 0 && (ks & 7) == f)) b->rights[c] |= (uint8_t)(1u << f);
    }
    if (epv && epv->n == 2) {
        int64_t ef = lp_tier0_codepoint(T0, &epv->id[0]), er = lp_tier0_codepoint(T0, &epv->id[1]);
        if (ef >= 'a' && ef <= 'h' && er >= '1' && er <= '8') b->ep = (int8_t)((ef - 'a') + 8 * (er - '1'));
    }
    for (size_t i = si + 3; i < k_n; i++) {
        char *xt = reader_text(rd, &k_ids[i], 128);
        if (!xt || !*xt) { free(xt); lp_chess_paths_free(&p); return 0; }
        size_t xl = strlen(xt);
        if (xt[0] == '+') {
            unsigned wc = 0, bc = 0;
            if (sscanf(xt, "+%u+%u", &wc, &bc) != 2 || wc >= 256 || bc >= 256) { free(xt); lp_chess_paths_free(&p); return 0; }
            b->checks[0] = (uint8_t)wc; b->checks[1] = (uint8_t)bc;
        } else if (strspn(xt, "QRBNPqrbnp") == xl) {
            for (size_t j = 0; j < xl; j++) {
                int kind = (int)(strchr(PIECES, toupper((unsigned char)xt[j])) - PIECES);
                b->hand[islower((unsigned char)xt[j]) ? 1 : 0][kind]++;
            }
        } else {
            if (xl % 2) { free(xt); lp_chess_paths_free(&p); return 0; }
            for (size_t j = 0; j < xl; j += 2) {
                if (xt[j] < 'a' || xt[j] > 'h' || xt[j + 1] < '1' || xt[j + 1] > '8') { free(xt); lp_chess_paths_free(&p); return 0; }
                b->promoted |= (uint64_t)1 << ((xt[j] - 'a') + 8 * (xt[j + 1] - '1'));
            }
        }
        free(xt);
    }
    lp_chess_paths_free(&p);
    return 1;
}

/* Distinguish a multi-position line [P0, P1, ..., Pn] from a 0-ply single position P0 = [board, 'w'|'b', castling, ep]. */
static const Verts *line_verts(const Paths *p, const Game *g){
    const Verts *v = lp_chess_path_at(p, &g->line);
    if (!v || v->n < 2) return NULL;
    for (size_t i = 0; i < v->n; i++) if (v->said[i] != 0 || lp_chess_is_cp(&v->id[i])) return NULL;
    return v;
}

void lp_chess_game_replay_boards(PGconn *pg, const Load *L, const Paths *lines, const Game *g, Replay *r, Bd **boards_out){
    memset(r, 0, sizeof *r);
    if (boards_out) *boards_out = NULL;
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
            if (lp_chess_uint_from_reader(L->rd, &cp[0], &hv)) half = (int)hv;
            if (lp_chess_uint_from_reader(L->rd, &cp[1], &fv) && fv >= 1) full = (int)fv;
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
    Bd *bds = boards_out ? calloc(moves + 1, sizeof(Bd)) : NULL;
    if (bds) bds[0] = b;
    for (size_t i = 0; i < moves; i++) {
        const lp_id *next = &lv->id[i + 1];
        Mv all[LP_CHESS_MOVES]; int na = 0;
        int k = lp_chess_find_transition(&b, next, all, &na);
        if (k < 0) { if (bds) *boards_out = bds; return; }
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
        if (bds) bds[r->n] = b;
    }
    r->complete = (r->n == moves);
    if (bds) *boards_out = bds;
}
void lp_chess_game_replay(PGconn *pg, const Load *L, const Paths *lines, const Game *g, Replay *r){
    lp_chess_game_replay_boards(pg, L, lines, g, r, NULL);
}

void lp_chess_emit_movetext(lp_buf *o, const Replay *r, const char *result){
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
    lp_chess_emit_str(o, (const char *)s.b);
    lp_buf_free(&s);
}

void lp_chess_lines_read(PGconn *pg, const Load *L, const size_t *page, size_t n, Paths *p){
    lp_vec(lp_id) want = { 0 };
    for (size_t i = 0; i < n; i++) if (L->g[page[i]].has_line) lp_push(&want, L->g[page[i]].line);
    lp_chess_paths_read(pg, want.v, want.n, p);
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
void lp_chess_clocks_read_ds(PGconn *pg, Reader *rd, const Game *g, int *out_ds, size_t nply){
    for (size_t i = 0; i < nply; i++) out_ds[i] = -1;
    if (!g->has_clocks || !nply) return;
    if (nply == 1) {
        unsigned ds = 0;
        if (!lp_chess_cp_is(&g->clocks, '-') && lp_chess_uint_from_reader(rd, &g->clocks, &ds)) out_ds[0] = (int)ds;
        return;
    }
    Paths cp; lp_chess_paths_read(pg, &g->clocks, 1, &cp);
    const Verts *cv = lp_chess_path_at(&cp, &g->clocks);
    if (cv && cv->n == nply) {
        lp_idmap *want = lp_idmap_new();
        for (size_t i = 0; i < nply; i++) if (!lp_chess_cp_is(&cv->id[i], '-')) lp_idmap_put(want, &cv->id[i], NULL);
        if (lp_idmap_count(want)) reader_prefetch(rd, lp_idmap_keys(want), lp_idmap_count(want), 32);
        lp_idmap_free(want);
        for (size_t i = 0; i < nply; i++) {
            unsigned ds = 0;
            if (!lp_chess_cp_is(&cv->id[i], '-') && lp_chess_uint_from_reader(rd, &cv->id[i], &ds)) out_ds[i] = (int)ds;
        }
    }
    lp_chess_paths_free(&cp);
}
void lp_chess_clocks_read(PGconn *pg, Reader *rd, const Game *g, char **out, size_t nply){
    if (!g->has_clocks || !nply) return;
    int *ds = malloc(sizeof(int) * nply);
    if (!ds) return;
    lp_chess_clocks_read_ds(pg, rd, g, ds, nply);
    for (size_t i = 0; i < nply; i++)
        if (ds[i] >= 0) out[i] = format_ds_clock((unsigned)ds[i]);
    free(ds);
}

void lp_chess_emit_row(lp_buf *o, PGconn *pg, const Load *L, const Paths *lines, const Game *g, int player){
    char hex[33]; api_hex_id(&g->rec, hex); lp_buf_fmt(o, "{\"id\":\"%s\",\"line\":", hex);
    if (g->has_line) { api_hex_id(&g->line, hex); lp_buf_fmt(o, "\"%s\"", hex); } else lp_buf_cstr(o, "null");
    lp_chess_emit_opt_id(o, L->rd, "white", &g->seat[0].name, g->seat[0].has_name);
    lp_chess_emit_opt_id(o, L->rd, "black", &g->seat[1].name, g->seat[1].has_name);
    const char *result = lp_chess_result_str(g);
    lp_buf_cstr(o, ",\"result\":"); lp_chess_emit_str(o, result);
    char *dt = lp_chess_date_text(L->rd, g); lp_buf_cstr(o, ",\"date\":"); lp_chess_emit_str(o, dt); free(dt);
    lp_chess_emit_opt_id(o, L->rd, "event", &g->event, g->has_event);
    lp_chess_emit_opt_id(o, L->rd, "eco", &g->eco, g->has_eco);
    if (player) {
        int w = g->side == 0;
        const SeatInfo *opp = &g->seat[w ? 1 : 0];
        char *opp_name = opp->has_name ? reader_text(L->rd, &opp->name, 512) : NULL;
        lp_buf_fmt(o, ",\"as_white\":%s,\"opponent\":", w ? "true" : "false"); lp_chess_emit_str(o, opp_name); free(opp_name);
        int outcome = -1;
        if (g->res_cp == '=') outcome = 1;
        else if (g->res_cp == '1') outcome = w ? 2 : 0;
        else if (g->res_cp == '0') outcome = w ? 0 : 2;
        if (outcome >= 0) lp_buf_fmt(o, ",\"outcome\":%d", outcome); else lp_buf_cstr(o, ",\"outcome\":null");
    }
    lp_buf_cstr(o, ",\"movetext\":");
    if (g->replays) {
        Replay r; lp_chess_game_replay(pg, L, lines, g, &r);
        if (r.complete) lp_chess_emit_movetext(o, &r, result); else lp_buf_cstr(o, "null");
        free(r.p);
    } else lp_buf_cstr(o, "null");
    lp_buf_byte(o, '}');
}

