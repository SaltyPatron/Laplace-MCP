#define _GNU_SOURCE
#include "api_internal.h"

/* ---- code_callers and code_callees (Laplace-MCP#27), read off the same containment code_where walks. A place the
 * name stands (a path up from it that is not a claim) is a chain of nodes below its file, each where it stands in the
 * file's recorded text. A node that starts on a declaration's line of the file's outline and holds that declaration's
 * name in its first line, before the place, is that declaration's node: the innermost one is what holds the place. */
static const char *cc_word(const char *base, const char *from, const char *end, const char *name) {
    size_t nl = strlen(name);
    for (const char *p = from; nl && p + nl <= end; p++)
        if (!memcmp(p, name, nl) && (p == base || !fo_word(p[-1])) && !fo_word(p[nl])) return p;
    return NULL;
}
PGconn *api_cc_db(int c) {
    PGconn *pg = api_db();
    if (!pg) api_reply_error(c, 503, "database", api_db_error());
    return pg;
}
/* cc_word advances in source order, so equal lines are adjacent. */
typedef lp_vec(size_t) CcLines;
static void cc_line(CcLines *cl, size_t line) {
    if (!cl->n || cl->v[cl->n-1] != line) lp_push(cl, line);
}
static void cc_lines_json(lp_buf *out, const CcLines *cl) {
    lp_buf_cstr(out, "\"at\":[");
    for (size_t z = 0; z < cl->n; z++) lp_buf_fmt(out, "%s%zu", z ? "," : "", cl->v[z]);
    lp_buf_byte(out, ']');
}

/* code_callers: the declarations whose code uses the name, each with the lines it does at; a use outside every
 * declaration is its file's top level. A declaration's own name (its head) is not a use of it. */
void on_code_callers(int c, const char *body) {
    const char *name = api_input_text(body, "query");
    const char *under = api_optional_text(c,body,"path");
    if (!under) return;
    if (!name) { api_reply_error(c, 400, "query must be nonempty", NULL); return; }
    int limit = 50;
    if (api_jvalue(body,"limit") && (!api_jint(body,"limit",&limit) || limit<1)) {
        api_reply_error(c,400,"limit must be a positive integer",NULL); return;
    }
    lp_ref trunk;
    if (!api_name_entity(name, &trunk, NULL, 0, NULL)) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_cc_db(c);
    if (!pg) return;
    uint64_t t0 = os_monotonic_ns();
    HeldUp d;
    held_up(pg, &trunk.id, 1, HELD_CONTENT, -1, INT32_MAX, &d);
    int cut = d.cut;
    Reader *rd = reader_new(pg);
    lp_buf out = { 0 }, top = { 0 };
    size_t files = 0;
    lp_buf_cstr(&out, "{\"name\":");
    lp_json_str(&out, name, strlen(name));
    lp_buf_cstr(&out, ",\"database\":");
    lp_json_str(&out, PQdb(pg), strlen(PQdb(pg)));
    lp_buf_cstr(&out, ",\"callers\":[");
    int shown = 0, ntop = 0;
    for (size_t i = 0; i < d.n; i++) {
        if (!d.node[i].file) continue;
        char *path = api_cw_file_name(rd, &d.node[i].id);
        if (under[0] && !strstr(path, under)) { free(path); continue; }
        FoDecl *dl = NULL;
        char *text = NULL;
        size_t tl = 0, nd = fo_outline(pg, rd, &d.node[i].id, &dl, &text, &tl);
        if (!text) { free(path); cut = 1; continue; }
        CcLines *by = calloc(nd + 1, sizeof *by), alone = {0};
        const char *nm = text;
        while ((nm = cc_word(text, nm, text + tl, name))) {
            size_t position = (size_t)(nm - text);
            long q = fo_holder(dl, nd, position);
            if (q < 0 || dl[q].name_at != position)
                cc_line(q >= 0 ? &by[q] : &alone, cw_lines(text, position));
            nm += strlen(name);
        }
        char fh[33];
        api_hex_id(&d.node[i].id, fh);
        int any = 0;
        for (size_t q = 0; q < nd; q++) {
            if (!by[q].n) continue;
            if (shown == limit) { cut=1; any=1; break; }
            lp_buf_fmt(&out, "%s{\"name\":", shown ? "," : "");
            lp_json_str(&out, dl[q].name, strlen(dl[q].name));
            lp_buf_cstr(&out, ",\"kind\":");
            lp_json_str(&out, dl[q].kind, strlen(dl[q].kind));
            lp_buf_cstr(&out, ",\"path\":");
            lp_json_str(&out, path, strlen(path));
            lp_buf_fmt(&out, ",\"file\":\"%s\",\"line\":%zu,", fh, dl[q].line);
            cc_lines_json(&out, &by[q]);
            lp_buf_byte(&out, '}');
            shown++;
            any = 1;
        }
        if (alone.n) {
            lp_buf_fmt(&top, "%s{\"path\":", ntop ? "," : "");
            lp_json_str(&top, path, strlen(path));
            lp_buf_fmt(&top, ",\"file\":\"%s\",", fh);
            cc_lines_json(&top, &alone);
            lp_buf_byte(&top, '}');
            ntop++;
        }
        if (any || alone.n) files++;
        for (size_t q=0; q<nd; q++) lp_vec_free(&by[q]);
        lp_vec_free(&alone);
        free(by);
        fo_free(dl, nd);
        free(text);
        free(path);
    }
    lp_buf_cstr(&out, "],\"top_level\":[");
    if (top.n) lp_buf_put(&out, top.b, top.n);
    lp_buf_fmt(&out, "],\"files\":%zu,\"shown\":%d,\"cut\":%s,\"ms\":%.3f}", files, shown, cut ? "true" : "false", (double)(os_monotonic_ns() - t0) / 1e6);
    lp_buf_free(&top);
    reader_free(rd);
    held_up_free(&d);
    api_reply_buf(c, 200, &out);
}

/* code_callees: what a declaration calls. Its code is its node (the outermost node starting on the line of a
 * declaration of the name in a file's outline that holds the name there). A callee is a name in that code followed by
 * "(" that a code recipe declared in a file the database holds: a typed declaration claim said by that file's record of
 * claims, or as its one record; each with its kind and every distinct declaring file. A name called that nothing declares
 * (a library's, a language's) is listed apart, in outside. */
typedef struct { char *name, *kind; lp_idmap *files; } CeCand;
static void ce_file(CeCand *x, const char *kind, const lp_id *file) {
    if (!x->kind) x->kind = strdup(kind);
    if (!x->files) x->files = lp_idmap_new();
    lp_idmap_put(x->files,file,NULL);
}
void on_code_callees(int c, const char *body) {
    const char *name = api_input_text(body, "query");
    const char *under = api_optional_text(c,body,"path");
    if (!under) return;
    if (!name) { api_reply_error(c, 400, "query must be nonempty", NULL); return; }
    lp_ref trunk;
    if (!api_name_entity(name, &trunk, NULL, 0, NULL)) { api_http(c, 500, "{\"error\":\"tier0\"}"); return; }
    PGconn *pg = api_cc_db(c);
    if (!pg) return;
    uint64_t t0 = os_monotonic_ns();
    HeldUp d;
    held_up(pg, &trunk.id, 1, HELD_CONTENT, -1, INT32_MAX, &d);
    int cut = d.cut;
    Reader *rd = reader_new(pg);
    /* the definitions: each its file, its outline entry and its code; the names each calls, by candidate index */
    typedef struct { size_t node; char *path, *kind; size_t line; long line1; lp_vec(size_t) calls; } CeDef;
    lp_vec(CeDef) defs = {0};
    lp_idmap *cand = lp_idmap_new();
    lp_vec(CeCand) cs = { 0 };
    for (size_t i = 0; i < d.n; i++) {
        if (!d.node[i].file) continue;
        char *path = api_cw_file_name(rd, &d.node[i].id);
        if (under[0] && !strstr(path, under)) { free(path); continue; }
        FoDecl *dl = NULL;
        char *text = NULL, *whole = NULL;
        size_t tl = 0, nd = fo_outline(pg, rd, &d.node[i].id, &dl, &text, &tl);
        if (!text) { free(path); cut = 1; continue; }
        whole = text; text = NULL;
        for (size_t q = 0; q < nd; q++) {
            if (strcmp(dl[q].name, name) || dl[q].start == SIZE_MAX) continue;
            const char *s = whole + dl[q].start, *e = s + dl[q].length;
            CeDef *df = lp_vec_add(&defs);
            memset(df, 0, sizeof *df);
            df->node = i;
            df->path = strdup(path);
            df->kind = strdup(dl[q].kind);
            df->line = dl[q].line;
            df->line1 = (long)cw_lines(whole, (size_t)(e-whole)) - (e>s && e[-1]=='\n');
            for (const char *p = s; p < e; p++) {          /* each name followed by "(" */
                if (!(isalpha((unsigned char)*p) || *p == '_' || (unsigned char)*p >= 0x80) || (p > whole && fo_word(p[-1]))) continue;
                const char *w = p;
                while (p < e && fo_word(*p)) p++;
                const char *a = p;
                while (a < e && (*a == ' ' || *a == '\t' || *a == '\r' || *a == '\n')) a++;
                if (a >= e || *a != '(') { p--; continue; }
                size_t wl = (size_t)(p - w);
                p--;
                if (wl == strlen(name) && !memcmp(w, name, wl)) continue;
                lp_id id;
                if (!lp_text_id(TX, w, wl, &id)) { cut=1; continue; }
                bool fresh;
                size_t ci = lp_idmap_put(cand, &id, &fresh);
                if (fresh) {
                    CeCand x = {0};
                    x.name = lp_alloc(wl+1);
                    memcpy(x.name,w,wl);
                    x.name[wl]=0;
                    lp_push(&cs,x);
                }
                int have = 0;
                for (size_t z = 0; z < df->calls.n; z++) if (df->calls.v[z] == ci) have = 1;
                if (!have) lp_push(&df->calls, ci);
            }
        }
        fo_free(dl, nd);
        free(text);
        free(whole);
        free(path);
    }
    /* Resolve all candidate names together: a name is declared where a code recipe said the claim
     * [declaration, "declared identifier", name], declaration = [kind, source]. The claims that hold each name are read
     * from the container index at once (holders of each name that also hold the relation); each such claim is walked up to the files that say it, 64 claims a walk. */
    size_t ncand = lp_idmap_count(cand);
    lp_id declared;
    if (ncand && lp_text_id(TX, "declared identifier", strlen("declared identifier"), &declared)) {
        int nh = 0;
        Hold *h = holds_both(pg, lp_idmap_keys(cand), (int)ncand, &declared, &nh);
        lp_vec(lp_id) claims = { 0 }, decls = { 0 };
        lp_vec(size_t) owner = { 0 };
        lp_vec(lp_vertex) vx = { 0 };
        for (int j = 0; j < nh; j++) {
            size_t nv = lp_path_vertices(h[j].path, (size_t)h[j].path_len, NULL, 0);
            if (nv != 3 || h[j].src < 0) continue;
            lp_vec_reserve(&vx, nv);
            lp_path_vertices(h[j].path, (size_t)h[j].path_len, vx.v, nv);
            if (memcmp(vx.v[1].id.b, declared.b, 16) || memcmp(vx.v[2].id.b, lp_idmap_keys(cand)[h[j].src].b, 16)) continue;
            lp_push(&claims, h[j].entity);
            lp_push(&decls, vx.v[0].id);
            lp_push(&owner, (size_t)h[j].src);
        }
        holds_free(h, nh);
        lp_vec_free(&vx);
        reader_prefetch(rd, decls.v, decls.n, 128);
        /* SQL keys_mask assigns one bit per input position. Consume all
         * windows, accumulating files in the same per-name set. */
        const size_t bits = sizeof(uint64_t) * CHAR_BIT;
        for (size_t at = 0; at < claims.n; at += bits) {
            size_t count = claims.n - at < bits ? claims.n - at : bits;
            HeldUp up;
            held_up(pg, claims.v + at, (int)count, HELD_CONTENT, -1, INT32_MAX, &up);
            cut |= up.cut;
            for (size_t i = 0; i < up.n; i++) {
                if (!up.node[i].file) continue;
                for (size_t b = 0; b < count; b++) {
                    if (!(up.node[i].keys >> b & 1)) continue;
                    lp_id two[2];
                    char *kind = reader_parts(rd, &decls.v[at + b], two, 2) == 2 ? reader_text(rd, &two[0], 120) : strdup("");
                    ce_file(&cs.v[owner.v[at + b]], kind, &up.node[i].id);
                    free(kind);
                }
            }
            held_up_free(&up);
        }
        lp_vec_free(&claims);
        lp_vec_free(&decls);
        lp_vec_free(&owner);
    }
    lp_buf out = { 0 };
    lp_buf_cstr(&out, "{\"name\":");
    lp_json_str(&out, name, strlen(name));
    lp_buf_cstr(&out, ",\"database\":");
    lp_json_str(&out, PQdb(pg), strlen(PQdb(pg)));
    lp_buf_cstr(&out, ",\"definitions\":[");
    for (size_t f = 0; f < defs.n; f++) {
        CeDef *df = &defs.v[f];
        char fh[33];
        api_hex_id(&d.node[df->node].id, fh);
        lp_buf_fmt(&out, "%s{\"path\":", f ? "," : "");
        lp_json_str(&out, df->path, strlen(df->path));
        lp_buf_fmt(&out, ",\"file\":\"%s\",\"kind\":", fh);
        lp_json_str(&out, df->kind, strlen(df->kind));
        lp_buf_fmt(&out, ",\"line0\":%zu,\"line1\":%ld,\"callees\":[", df->line, df->line1);
        int n = 0;
        for (size_t z = 0; z < df->calls.n; z++) {
            CeCand *x = &cs.v[df->calls.v[z]];
            if (!lp_idmap_count(x->files)) continue;
            lp_buf_fmt(&out, "%s{\"name\":", n++ ? "," : "");
            lp_json_str(&out, x->name, strlen(x->name));
            lp_buf_cstr(&out, ",\"kind\":");
            lp_json_str(&out, x->kind ? x->kind : "", strlen(x->kind ? x->kind : ""));
            lp_buf_fmt(&out, ",\"declared_in\":%zu,\"files\":[", lp_idmap_count(x->files));
            for (size_t k = 0; k < lp_idmap_count(x->files); k++) {
                char *pth = api_cw_file_name(rd, lp_idmap_key(x->files,k)), xh[33];
                api_hex_id(lp_idmap_key(x->files,k), xh);
                lp_buf_fmt(&out, "%s{\"path\":", k ? "," : "");
                lp_json_str(&out, pth, strlen(pth));
                lp_buf_fmt(&out, ",\"file\":\"%s\"}", xh);
                free(pth);
            }
            lp_buf_cstr(&out, "]}");
        }
        lp_buf_cstr(&out, "],\"outside\":[");
        n = 0;
        for (size_t z = 0; z < df->calls.n; z++) {
            CeCand *x = &cs.v[df->calls.v[z]];
            if (lp_idmap_count(x->files)) continue;
            if (n++) lp_buf_byte(&out, ',');
            lp_json_str(&out, x->name, strlen(x->name));
        }
        lp_buf_cstr(&out, "]}");
        free(df->path);
        free(df->kind);
        lp_vec_free(&df->calls);
    }
    lp_buf_fmt(&out, "],\"cut\":%s,\"ms\":%.3f}", cut ? "true" : "false", (double)(os_monotonic_ns() - t0) / 1e6);
    lp_vec_free(&defs);
    for (size_t z = 0; z < cs.n; z++) { lp_idmap_free(cs.v[z].files); lp_free(cs.v[z].name); free(cs.v[z].kind); }
    lp_vec_free(&cs);
    lp_idmap_free(cand);
    reader_free(rd);
    held_up_free(&d);
    api_reply_buf(c, 200, &out);
}
