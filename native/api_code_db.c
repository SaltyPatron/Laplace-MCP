#define _GNU_SOURCE
#include "api_internal.h"

/* ---- code from the database (Laplace-MCP#9): what an ingested source's files hold, read off the containment.
 * A file is a trunk [metadata, content]; a recipe with a grammar records its content as the syntax tree, so the nodes
 * above a name are its enclosing expressions, statements and declarations, and above them the file. Nothing is read
 * from a working tree: the path is the file's own pathname record, the text and lines are the recorded content. */
/* Read the metadata branch only. Fetch a whole level for all candidate files
 * before visiting the next one. Realizing file bodies to discover paths is
 * expensive and skips the metadata that actually identifies a source. */
typedef struct {
    lp_id record, path, name;
    int have_record, have_path, have_name;
} FileLocation;

char **api_cw_file_names(Reader *rd, const lp_id *files, size_t count) {
    lp_id pathname, filename, packaging;
    lp_text_id(TX, "pathname", 8, &pathname);
    lp_text_id(TX, "filename", 8, &filename);
    lp_text_id(TX, "packaging", 9, &packaging);
    FileLocation *loc = calloc(count ? count : 1, sizeof *loc);
    char **paths = calloc(count ? count : 1, sizeof *paths);
    lp_vec(lp_id) level = {0}, keys = {0}, values = {0};
    reader_prefetch_direct(rd, files, count);
    for (size_t i = 0; i < count; ++i) {
        loc[i].have_record = reader_parts(rd, files + i, &loc[i].record, 1) == 1;
        if (loc[i].have_record) lp_push(&level, loc[i].record);
    }
    /* file_close wraps the OS record once when a product has packaging. */
    while (level.n) {
        reader_prefetch_direct(rd, level.v, level.n);
        keys.n = 0;
        for (size_t i = 0; i < level.n; ++i) {
            size_t n = reader_parts(rd, level.v+i, NULL, 0);
            if (!n) continue;
            lp_vec_reserve(&keys, keys.n + n);
            keys.n += reader_parts(rd, level.v+i, keys.v+keys.n, n);
        }
        reader_prefetch_direct(rd, keys.v, keys.n);
        level.n = 0;
        for (size_t i = 0; i < count; ++i) {
            FileLocation *f = loc+i;
            if (!f->have_record) continue;
            f->have_record = 0;
            lp_id pair[3], first;
            size_t n = reader_parts(rd, &f->record, NULL, 0);
            if (!n) continue;
            lp_vec_reserve(&keys, n);
            reader_parts(rd, &f->record, keys.v, n);
            first = keys.v[0];
            bool wrapped = false;
            for (size_t j = 0; j < n; ++j) {
                if (reader_parts(rd, keys.v+j, pair, 3) != 2) continue;
                if (lp_id_eq(pair, &pathname)) { f->path = pair[1]; f->have_path = 1; }
                if (lp_id_eq(pair, &filename)) { f->name = pair[1]; f->have_name = 1; }
                if (lp_id_eq(pair, &packaging)) wrapped = true;
            }
            if (wrapped && !f->have_name && !f->have_path && !lp_id_eq(&first, &f->record)) {
                f->record = first;
                f->have_record = 1;
                lp_push(&level, first);
            } else if (f->have_path) lp_push(&values, f->path);
            else if (f->have_name) lp_push(&values, f->name);
        }
    }
    reader_prefetch(rd, values.v, values.n, 0);
    for (size_t i = 0; i < count; ++i) {
        FileLocation *f = loc+i;
        if (!f->have_path) { paths[i] = f->have_name ? reader_text(rd, &f->name, 0) : strdup(""); continue; }
        size_t n = f->have_name && lp_id_eq(&f->path, &f->name) ? 0 : reader_parts(rd, &f->path, NULL, 0);
        lp_vec_reserve(&keys, n ? n : 1);
        if (n) reader_parts(rd, &f->path, keys.v, n);
        else { keys.v[0] = f->path; n = 1; }
        lp_buf out = {0};
        for (size_t j = 0; j < n; ++j) {
            char *part = reader_text(rd, keys.v+j, 0);
            lp_buf_byte(&out, '/');
            lp_buf_cstr(&out, part);
            free(part);
        }
        lp_buf_byte(&out, 0);
        paths[i] = (char *)out.b;
    }
    lp_vec_free(&values);
    lp_vec_free(&keys);
    lp_vec_free(&level);
    free(loc);
    return paths;
}

char *api_cw_file_name(Reader *rd, const lp_id *file) {
    char **paths = api_cw_file_names(rd, file, 1);
    char *path = paths[0];
    free(paths);
    return path;
}

size_t cw_lines(const char *text, size_t upto) {
    size_t l = 1;
    for (size_t i = 0; i < upto && text[i]; i++) if (text[i] == '\n') l++;
    return l;
}

typedef struct { size_t file; int defines, occ; char *path; } CwFile;
static int cw_file_cmp(const void *a, const void *b) {
    const CwFile *x = a, *y = b;
    if (x->defines != y->defines) return y->defines - x->defines;
    if (x->occ != y->occ) return y->occ - x->occ;
    return strcmp(x->path, y->path);
}

/* ---- file_outline: what a file declares, from the database. The file is found by its name: up from the name through
 * the OS's record of it (its metadata) to the trunk whose first vertex is that record, and its pathname ends in the path
 * asked for (or the file is named by its ID, as code_where returns it). What a code recipe says of a file is a record
 * of typed declaration claims, one a declaration, in the file's order (or one claim, its own record). Each is at the first
 * line at or after the one before it where its name stands as a word in the file's recorded text. */
static int fo_hex(const char *s, lp_id *id) {
    if (strlen(s) != 32) return 0;
    for (int b = 0; b < 16; b++) {
        unsigned v;
        if (sscanf(s + b * 2, "%2x", &v) != 1) return 0;
        id->b[b] = (uint8_t)v;
    }
    return 1;
}
/* What a file says, read a level at a time: the vertices of the file and of every record and holds node below it, each
 * level one paths_of read for all of its nodes, never a statement a node. Text leaves are not descended. */
typedef struct { lp_idmap *at; lp_vec(lp_vertex) v; lp_vec(size_t) first, count; } FoTree;
static int fo_role(uint32_t said) { return said == LP_SAID_CLAIM || said == LP_SAID_RECORD || said == LP_SAID_HOLDS; }
static const lp_vertex *fo_tree_get(const FoTree *t, const lp_id *id, size_t *n) {
    int64_t i = lp_idmap_find(t->at, id);
    if (i < 0) { *n = 0; return NULL; }
    *n = t->count.v[i];
    return t->v.v + t->first.v[i];
}
/* The trees of several files read together: each level is one paths_of read for every file's nodes at that level. */
static void fo_trees(PGconn *pg, const lp_id *files, size_t nfiles, FoTree *t) {
    memset(t, 0, sizeof *t);
    t->at = lp_idmap_new();
    lp_idmap *front = lp_idmap_new();
    for (size_t f = 0; f < nfiles; f++) lp_idmap_put(front, &files[f], NULL);
    lp_vec(lp_vertex) vx = { 0 };
    while (lp_idmap_count(front)) {
        int nh = 0;
        Hold *h = paths_of(pg, lp_idmap_keys(front), (int)lp_idmap_count(front), &nh);
        lp_idmap *next = lp_idmap_new();
        for (int j = 0; j < nh; j++) {
            bool fresh;
            lp_idmap_put(t->at, &h[j].entity, &fresh);
            if (!fresh) continue;
            size_t nv = lp_path_vertices(h[j].path, (size_t)h[j].path_len, NULL, 0);
            lp_vec_reserve(&vx, nv);
            lp_path_vertices(h[j].path, (size_t)h[j].path_len, vx.v, nv);
            lp_push(&t->first, t->v.n);
            lp_push(&t->count, nv);
            for (size_t k = 0; k < nv; k++) {
                lp_push(&t->v, vx.v[k]);
                if ((vx.v[k].said == LP_SAID_RECORD || vx.v[k].said == LP_SAID_HOLDS) && lp_idmap_find(t->at, &vx.v[k].id) < 0)
                    lp_idmap_put(next, &vx.v[k].id, NULL);
            }
        }
        holds_free(h, nh);
        lp_idmap_free(front);
        front = next;
    }
    lp_idmap_free(front);
    lp_vec_free(&vx);
}
static void fo_tree(PGconn *pg, const lp_id *file, FoTree *t) { fo_trees(pg, file, 1, t); }
static void fo_tree_free(FoTree *t) { lp_idmap_free(t->at); lp_vec_free(&t->v); lp_vec_free(&t->first); lp_vec_free(&t->count); }
int fo_word(char c) { return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80; }
typedef struct { lp_id *v; size_t n, cap; } FoClaims;
/* Content trunks may contain arbitrarily nested blocks of records. Follow
 * their explicit roles, preserving source order; never descend text leaves. */
static void fo_collect_claims(const FoTree *tree, const lp_vertex *roots, size_t count, FoClaims *claims) {
    typedef struct { lp_id id; uint32_t role; } Pending;
    lp_vec(Pending) pending = {0};
    for (size_t i=count; i-- > 0;) {
        Pending next = {roots[i].id, roots[i].said};
        if (fo_role(next.role)) lp_push(&pending,next);
    }
    while (pending.n) {
        Pending current = pending.v[--pending.n];
        if (current.role==LP_SAID_CLAIM) { lp_push(claims,current.id); continue; }
        size_t n, marked=0;
        const lp_vertex *vertices=fo_tree_get(tree,&current.id,&n);
        for (size_t i=n; i-- > 0;) {
            Pending next = {vertices[i].id,vertices[i].said};
            if (!fo_role(next.role)) continue;
            marked++;
            for (uint32_t run=vertices[i].run ? vertices[i].run : 1; run; run--) lp_push(&pending,next);
        }
        if (!marked && current.role==LP_SAID_RECORD) lp_push(claims,current.id);
    }
    lp_vec_free(&pending);
}
/* A file's recorded text: every part but the OS's record and what is said of it (a claim, a record that is one claim);
 * a record of claims is content, its claims read as nothing. Its parts are read together. */
static char *fo_tree_text(const FoTree *tree, Reader *rd, const lp_id *file, size_t *tnp) {
    size_t nv;
    const lp_vertex *fv = fo_tree_get(tree, file, &nv);
    lp_vec(lp_id) parts = { 0 };
    lp_vec(uint32_t) runs = { 0 };
    for (size_t v = 0; v < nv; v++) {
        uint32_t sd = fv[v].said;
        if (sd == LP_SAID_METADATA || sd == LP_SAID_CLAIM) continue;
        if (sd == LP_SAID_RECORD) {
            size_t nr;
            const lp_vertex *rv = fo_tree_get(tree, &fv[v].id, &nr);
            int has = 0;
            for (size_t k = 0; k < nr; k++) if (rv[k].said == LP_SAID_CLAIM) has = 1;
            if (!has) continue;                 /* a record that is one claim says it; a record of claims is content */
        }
        lp_push(&parts, fv[v].id);
        lp_push(&runs, fv[v].run ? fv[v].run : 1);
    }
    reader_prefetch(rd, parts.v, parts.n, 0);
    size_t tn = 0, tcap = 1 << 16;
    char *text = malloc(tcap);
    text[0] = 0;
    for (size_t v = 0; v < parts.n; v++)
        for (uint32_t k = 0; k < runs.v[v]; k++) {
            char *t = reader_text(rd, &parts.v[v], (size_t)8 << 20);
            size_t l = strlen(t);
            if (tn + l + 1 > tcap) { while (tn + l + 1 > tcap) tcap *= 2; text = realloc(text, tcap); }
            memcpy(text + tn, t, l + 1);
            tn += l;
            free(t);
        }
    lp_vec_free(&parts);
    lp_vec_free(&runs);
    *tnp = tn;
    return text;
}
char *fo_text(PGconn *pg, Reader *rd, const lp_id *file, size_t *tnp) {
    FoTree tree;
    fo_tree(pg, file, &tree);
    char *text = fo_tree_text(&tree, rd, file, tnp);
    fo_tree_free(&tree);
    return text;
}
/* Several files' recorded texts from one walk of their trees: texts[i] (malloc'd) and lens[i] for files[i]. */
void fo_texts(PGconn *pg, Reader *rd, const lp_id *files, size_t n, char **texts, size_t *lens) {
    FoTree tree;
    fo_trees(pg, files, n, &tree);
    for (size_t i = 0; i < n; i++) texts[i] = fo_tree_text(&tree, rd, &files[i], &lens[i]);
    fo_tree_free(&tree);
}
/* One file's outline: its recorded text (every part but the OS's record and what is said of the file) and the claims
 * [kind, name] said of it, in the file's order, each at the first line at or after the one before it where its name
 * stands as a word in that text (line 0: it does not). file_outline answers it; code_callers and code_callees read it. */
typedef struct { lp_id kind, name, source; } CodeDeclaration;
/* Read the recipe's typed declaration from the persisted semantic claim. */
static int code_declaration(Reader *rd, const lp_id *claim, CodeDeclaration *out) {
    lp_id parts[4], subject[3];
    if (reader_parts(rd, claim, parts, 4) != 3) return 0;
    char *relation = reader_text(rd, &parts[1], 80);
    int declaration = !strcmp(relation, "declared identifier");
    free(relation);
    if (!declaration || reader_parts(rd, &parts[0], subject, 3) != 2) return 0;
    *out = (CodeDeclaration){subject[0], parts[2], subject[1]};
    return 1;
}
void fo_free(FoDecl *d, size_t n) {
    for (size_t k = 0; k < n; k++) { free(d[k].kind); free(d[k].name); free(d[k].source); }
    free(d);
}
size_t fo_outline(PGconn *pg, Reader *rd, const lp_id *file, FoDecl **declp, char **textp, size_t *tnp) {
    FoTree tree;
    fo_tree(pg, file, &tree);
    size_t tn = 0, nv;
    char *text = fo_tree_text(&tree, rd, file, &tn);
    const lp_vertex *fv = fo_tree_get(&tree, file, &nv);
    FoClaims claims = { 0 };
    fo_collect_claims(&tree, fv, nv, &claims);
    fo_tree_free(&tree);
    FoDecl *dl = NULL;
    size_t nd = 0, at = 0, line = 1;
    for (size_t k = 0; k < claims.n; k++) {
        CodeDeclaration declaration;
        if (!code_declaration(rd, &claims.v[k], &declaration)) continue;
        char *kind = reader_text(rd, &declaration.kind, 120), *name = reader_text(rd, &declaration.name, 400);
        size_t nl = strlen(name), found = 0, fl = 0;
        for (size_t p = at, ln = line; nl && p + nl <= tn; p++) {
            if (p > at && text[p - 1] == '\n') ln++;
            if (!memcmp(text + p, name, nl) && (p == 0 || !fo_word(text[p - 1])) && !fo_word(text[p + nl])) { found = p + 1; fl = ln; break; }
        }
        dl = realloc(dl, (nd + 1) * sizeof *dl);
        char *source = reader_text(rd, &declaration.source, (size_t)8 << 20);
        size_t length = strlen(source);
        const char *begin = length ? strstr(text + (at < tn ? at : tn), source) : NULL;
        if (!begin && length) begin = strstr(text, source);
        dl[nd++] = (FoDecl){kind, name, source, found ? fl : 0, begin ? (size_t)(begin-text) : SIZE_MAX, length, found ? found-1 : SIZE_MAX};
        if (found) { at = found - 1; line = fl; }
    }
    lp_vec_free(&claims);
    *declp = dl;
    *textp = text;
    *tnp = tn;
    return nd;
}
/* Declaration spans come from recorded grammar captures, not a second parser.
 * Select the smallest declaration that contains a recorded textual position. */
long fo_holder(const FoDecl *declarations, size_t count, size_t position) {
    long best = -1;
    for (size_t i = 0; i < count; i++) {
        const FoDecl *d = &declarations[i];
        if (d->start == SIZE_MAX || position < d->start || position-d->start >= d->length) continue;
        if (best < 0 || d->length < declarations[best].length) best = (long)i;
    }
    return best;
}
void on_file_outline(int c, const char *body) {
    char want[2048] = "", fid[64] = "";
    api_jstr(body, "path", want, sizeof want);
    api_jstr(body, "file", fid, sizeof fid);
    if (!want[0] && !fid[0]) { api_http(c, 400, "{\"error\":\"path or file\"}"); return; }
    if (want[0] && fid[0]) { api_http(c, 400, "{\"error\":\"supply either path or file, not both\"}"); return; }
    PGconn *pg = api_db();
    if (!pg) {
        api_reply_error(c, 503, "database", api_db_error());
        return;
    }
    uint64_t t0 = os_monotonic_ns();
    Reader *rd = reader_new(pg);
    lp_vec(lp_id) files = { 0 };
    if (fid[0]) {
        lp_id f;
        if (!fo_hex(fid, &f)) { reader_free(rd); api_http(c, 400, "{\"error\":\"file is a 32-digit ID\"}"); return; }
        lp_push(&files, f);
    } else {
        const char *base = strrchr(want, '/');
        base = base ? base + 1 : want;
        lp_ref trunk, parts[256];
        size_t np = 0;
        if (!*base || !api_name_entity(base, &trunk, parts, 256, &np)) { reader_free(rd); api_http(c, 400, "{\"error\":\"path\"}"); return; }
        /* up from the file's name through the OS's record of it, to the trunks whose first vertex is that record */
        HeldUp up;
        held_up(pg, &trunk.id, 1, HELD_NAME, -1, 20000, &up);
        for (size_t i = 0; i < up.n; i++) {
            if (!up.node[i].file) continue;
            char *path = api_cw_file_name(rd, &up.node[i].id);
            size_t pl = strlen(path), wl = strlen(want);
            if (pl >= wl && !strcmp(path + pl - wl, want) && (pl == wl || want[0] == '/' || path[pl - wl - 1] == '/'))
                lp_push(&files, up.node[i].id);
            free(path);
        }
        held_up_free(&up);
    }
    lp_buf out = { 0 };
    lp_buf_cstr(&out, "{\"database\":");
    lp_json_str(&out, PQdb(pg), strlen(PQdb(pg)));
    lp_buf_cstr(&out, ",\"files\":[");
    for (size_t f = 0; f < files.n && f < 16; f++) {
        FoDecl *dl = NULL;
        char *text = NULL;
        size_t tn = 0, nd = fo_outline(pg, rd, &files.v[f], &dl, &text, &tn);
        char *path = api_cw_file_name(rd, &files.v[f]), fh[33];
        api_hex_id(&files.v[f], fh);
        lp_buf_fmt(&out, "%s{\"path\":", f ? "," : "");
        lp_json_str(&out, path, strlen(path));
        lp_buf_fmt(&out, ",\"file\":\"%s\",\"bytes\":%zu,\"declarations\":[", fh, tn);
        free(path);
        for (size_t k = 0; k < nd; k++) {
            lp_buf_cstr(&out, k ? ",{\"kind\":" : "{\"kind\":");
            lp_json_str(&out, dl[k].kind, strlen(dl[k].kind));
            lp_buf_cstr(&out, ",\"name\":");
            lp_json_str(&out, dl[k].name, strlen(dl[k].name));
            if (dl[k].line) lp_buf_fmt(&out, ",\"line\":%zu", dl[k].line);
            lp_buf_byte(&out, '}');
        }
        lp_buf_byte(&out, ']');
        if (api_jbool(body, "include_text", 0)) {
            lp_buf_cstr(&out, ",\"text\":");
            lp_json_str(&out, text, strlen(text));
        }
        lp_buf_byte(&out, '}');
        fo_free(dl, nd);
        free(text);
    }
    lp_buf_fmt(&out, "],\"ms\":%.3f}", (double)(os_monotonic_ns() - t0) / 1e6);
    lp_vec_free(&files);
    reader_free(rd);
    api_reply_buf(c, 200, &out);
}

/* recipe_plan: which recipe reads what, as laplace ingest --plan answers it; nothing is read into the database. */
void on_recipe_plan(int c, const char *body) {
    char what[4096] = "";
    api_jstr(body, "input", what, sizeof what);
    if (what[0] && !api_plain_arg(what)) { api_http(c, 400, "{\"error\":\"input is a source name or a path\"}"); return; }
    char *av[] = { (char *)ENGINE, "ingest", "--plan", what[0] ? what : NULL, NULL };
    api_on_engine(c, av);
}

void on_recipe_catalog(int c, const char *body) {
    (void)body;
    char *av[] = { (char *)ENGINE, "ingest", "--catalog", NULL };
    api_on_engine(c, av);
}

void on_code_where(int c, const char *body) {
    char name[2048] = "", under[512] = "";
    if ((!api_jstr(body, "query", name, sizeof name) || !name[0]) && (!api_jstr(body, "input", name, sizeof name) || !name[0])) {
        api_http(c, 400, "{\"error\":\"query\"}"); return;
    }
    api_jstr(body, "path", under, sizeof under);
    int limit=20, context=120, per=3, defs_only=api_jbool(body,"defines",0);
    api_jint(body,"limit",&limit); api_jint(body,"context",&context); api_jint(body,"occurrences",&per);
    if (limit<1) limit=1; if(limit>200) limit=200;
    if (context<20) context=20; if(context>4000) context=4000;
    if (per<0) per=0; if(per>16) per=16;
    lp_ref trunk, parts[256]; size_t np=0;
    if (!api_name_entity(name,&trunk,parts,256,&np)) { api_http(c,500,"{\"error\":\"tier0\"}"); return; }
    PGconn *pg=api_cc_db(c); if(!pg) return;
    uint64_t t0=os_monotonic_ns(); HeldUp d;
    held_up(pg,&trunk.id,1,HELD_CONTENT,-1,400000,&d);
    size_t nfiles=0; for(size_t i=0;i<d.n;i++) nfiles+=d.node[i].file;
    double walk_ms=(double)(os_monotonic_ns()-t0)/1e6;
    Reader *rd=reader_new(pg);
    typedef struct { CwFile rank; FoDecl *declarations; size_t count,length; char *text; } Found;
    Found *found=calloc(nfiles+1,sizeof *found); size_t nf=0;
    for(size_t i=0;i<d.n;i++){
        if(!d.node[i].file) continue;
        char *path=api_cw_file_name(rd,&d.node[i].id);
        if(under[0]&&!strstr(path,under)){ free(path); continue; }
        Found f={0}; f.rank.file=i; f.rank.path=path;
        f.count=fo_outline(pg,rd,&d.node[i].id,&f.declarations,&f.text,&f.length);
        for(size_t k=0;k<f.count;k++) if(!strcmp(f.declarations[k].name,name)) f.rank.defines=1;
        const char *at=f.text;
        while((at=strstr(at,name))){ f.rank.occ++; at+=strlen(name); }
        if(!f.rank.occ||(defs_only&&!f.rank.defines)){fo_free(f.declarations,f.count);free(f.text);free(path);continue;}
        found[nf++]=f;
    }
    /* CwFile is the first member: preserve definition-first ordering. */
    lp_sort(found,nf,sizeof *found,cw_file_cmp);
    char idh[33]; api_hex_id(&trunk.id,idh);
    lp_buf out={0};
    lp_buf_cstr(&out,"{\"query\":"); lp_json_str(&out,name,strlen(name));
    lp_buf_fmt(&out,",\"id\":\"%s\",\"database\":",idh); lp_json_str(&out,PQdb(pg),strlen(PQdb(pg)));
    lp_buf_fmt(&out,",\"levels\":%d,\"nodes\":%zu,\"files\":%zu,\"cut\":%s,\"hits\":[",
               d.levels,d.n,nf,d.cut?"true":"false");
    size_t shown=0;
    for(size_t f=0;f<nf&&shown<(size_t)limit;f++){
        Found *file=&found[f]; char fh[33]; api_hex_id(&d.node[file->rank.file].id,fh);
        lp_buf_fmt(&out,"%s{\"path\":",shown?",":""); lp_json_str(&out,file->rank.path,strlen(file->rank.path));
        lp_buf_fmt(&out,",\"file\":\"%s\",\"defines\":[",fh);
        int nk=0;
        for(size_t k=0;k<file->count;k++){
            FoDecl *decl=&file->declarations[k]; if(strcmp(decl->name,name)) continue;
            int duplicate=0;
            for(size_t j=0;j<k;j++) if(!strcmp(file->declarations[j].name,name)&&!strcmp(file->declarations[j].kind,decl->kind)) duplicate=1;
            if(duplicate) continue;
            if(nk++) lp_buf_byte(&out,',');
            lp_json_str(&out,decl->kind,strlen(decl->kind));
        }
        lp_buf_fmt(&out,"],\"occurrences\":%d,\"at\":[",file->rank.occ);
        const char *at=file->text; int emitted=0;
        while(emitted<per&&(at=strstr(at,name))){
            size_t position=(size_t)(at-file->text),start=position,end=position+strlen(name);
            long holder=fo_holder(file->declarations,file->count,position);
            if(holder>=0){start=file->declarations[holder].start;end=start+file->declarations[holder].length;}
            else {while(start&&file->text[start-1]!='\n')start--;while(end<file->length&&file->text[end]!='\n')end++;}
            size_t line=cw_lines(file->text,position),line0=cw_lines(file->text,start),line1=cw_lines(file->text,end)-(end>start&&file->text[end-1]=='\n');
            lp_buf_fmt(&out,"%s{\"line\":%zu,\"line0\":%zu,\"line1\":%zu,\"context\":",emitted?",":"",line,line0,line1);
            size_t bytes=end-start; if(bytes>(size_t)context) bytes=(size_t)context;
            while(bytes&&((uint8_t)file->text[start+bytes]&0xc0)==0x80)bytes--;
            lp_json_str(&out,file->text+start,bytes);
            lp_buf_cstr(&out,",\"enclosing\":");
            size_t head=strcspn(file->text+start,"\r\n");if(head>end-start)head=end-start;if(head>240)head=240;
            while(head&&((uint8_t)file->text[start+head]&0xc0)==0x80)head--;
            lp_json_str(&out,file->text+start,head);
            lp_buf_byte(&out,'}');emitted++;at+=strlen(name);
        }
        lp_buf_cstr(&out,"]}");shown++;
    }
    lp_buf_fmt(&out,"],\"shown\":%zu,\"walk_ms\":%.3f,\"ms\":%.3f}",shown,walk_ms,(double)(os_monotonic_ns()-t0)/1e6);
    for(size_t f=0;f<nf;f++){fo_free(found[f].declarations,found[f].count);free(found[f].text);free(found[f].rank.path);}
    free(found);reader_free(rd);held_up_free(&d);
    api_reply_buf(c,200,&out);
}
