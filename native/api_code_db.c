#define _GNU_SOURCE
#include "api_internal.h"

/* ---- code from the database (Laplace-MCP#9): what an ingested source's files hold, read off the containment.
 * A file is a trunk [metadata, content]; a recipe with a grammar records its content as the syntax tree, so the nodes
 * above a name are its enclosing expressions, statements and declarations, and above them the file. Nothing is read
 * from a working tree: the path is the file's own pathname record, the text and lines are the recorded content. */
/* Paths come from the same packed metadata reader used by code repair.
 * Each occurrence owns its result, even when two files have the same id. */
char **api_cw_file_names(Reader *rd, const lp_id *files, size_t count) {
    ReaderFileMeta *meta = calloc(count, sizeof *meta);
    char **paths = calloc(count, sizeof *paths);
    reader_file_meta_many(rd, files, count, meta);
    for (size_t i = 0; i < count; i++) {
        if (meta[i].pathname) {
            paths[i] = meta[i].pathname;
            meta[i].pathname = NULL;
        } else if (meta[i].filename) {
            paths[i] = meta[i].filename;
            meta[i].filename = NULL;
        } else paths[i] = strdup("");
        reader_file_meta_free(meta + i);
    }
    free(meta);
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

typedef struct { lp_id file; int defines; size_t occ; char *path; } CwFile;
static int cw_file_cmp(const void *a, const void *b) {
    const CwFile *x = a, *y = b;
    if (x->defines != y->defines) return y->defines - x->defines;
    if (x->occ != y->occ) return x->occ > y->occ ? -1 : 1;
    int path = strcmp(x->path, y->path);
    return path ? path : memcmp(x->file.b, y->file.b, sizeof x->file.b);
}

/* ---- file_outline: what a file declares, from the database. The file is found by its name: up from the name through
 * the OS's record of it (its metadata) to the trunk whose first vertex is that record, and its pathname ends in the path
 * asked for (or the file is named by its ID, as code_where returns it). What a code recipe says of a file is a record
 * of typed declaration claims. Source coordinates come from the original syntax trajectory. */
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
        if (fo_role(next.role))
            for (uint32_t run=roots[i].run ? roots[i].run : 1; run; run--) lp_push(&pending,next);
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
/* file_close puts the retained syntax under the metadata child. Its sibling
 * is the recipe's product and can omit separators, project comments and add
 * typed claims. Read the metadata and tags in two shared frontiers. */
static lp_idmap *fo_syntax(const FoTree *tree, Reader *rd, const lp_id *files, size_t count) {
    lp_id packaging;
    lp_text_id(TX, "packaging", 9, &packaging);
    lp_idmap *by_file = lp_idmap_sized(sizeof(lp_id));
    Ids meta = {0}, tags = {0}, owners = {0}, syntax = {0};
    for (size_t i=0; i<count; i++) {
        size_t n;
        const lp_vertex *v = fo_tree_get(tree, files+i, &n);
        if (n && v[0].said == LP_SAID_METADATA) {
            lp_push(&meta, v[0].id);
            lp_push(&owners, files[i]);
        }
    }
    reader_prefetch_direct(rd, meta.v, meta.n);
    for (size_t i=0; i<meta.n; i++) {
        lp_id pair[2];
        if (reader_parts(rd, meta.v+i, pair, 2) == 2) {
            owners.v[tags.n] = owners.v[i];
            lp_push(&tags, pair[1]);
        }
    }
    reader_prefetch_direct(rd, tags.v, tags.n);
    for (size_t i=0; i<tags.n; i++) {
        lp_id pair[3];
        if (reader_parts(rd, tags.v+i, pair, 3) == 2 && lp_id_eq(&pair[0], &packaging)) {
            *(lp_id *)lp_idmap_get(by_file, owners.v+i, NULL) = pair[1];
            lp_push(&syntax, pair[1]);
        }
    }
    reader_prefetch(rd, syntax.v, syntax.n, 0);
    lp_vec_free(&syntax); lp_vec_free(&owners); lp_vec_free(&tags); lp_vec_free(&meta);
    return by_file;
}

/* A file without retained packaging: every part but the OS's record and what is said of it (a claim, a record that is one claim);
 * a record of claims is content, its claims read as nothing. Its parts are read together. */
static char *fo_tree_text(const FoTree *tree, Reader *rd, const lp_id *file, const lp_id *syntax, size_t *tnp) {
    if (syntax) return reader_full_text(rd, syntax, tnp);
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
            size_t l;
            char *t = reader_full_text(rd, &parts.v[v], &l);
            if (!t) {
                free(text);
                lp_vec_free(&parts); lp_vec_free(&runs);
                *tnp = 0;
                return NULL;
            }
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
    char *text;
    fo_texts(pg, rd, file, 1, &text, tnp);
    return text;
}
/* Several files' recorded texts from one walk of their trees: texts[i] (malloc'd) and lens[i] for files[i]. */
void fo_texts(PGconn *pg, Reader *rd, const lp_id *files, size_t n, char **texts, size_t *lens) {
    FoTree tree;
    fo_trees(pg, files, n, &tree);
    lp_idmap *syntax = fo_syntax(&tree, rd, files, n);
    for (size_t i = 0; i < n; i++)
        texts[i] = fo_tree_text(&tree, rd, &files[i], lp_idmap_lookup(syntax, files+i), &lens[i]);
    lp_idmap_free(syntax);
    fo_tree_free(&tree);
}
/* Traverse ordered occurrences, including runs, in the reader's already
 * realized syntax. A mention of a name in an earlier comment or proof is
 * never evidence of the declaration's location. */
static int fo_positions(Reader *rd, const lp_id *syntax, FoDecl *decl, size_t count,
                        const char *text, size_t length) {
    if (!count) return 1;
    lp_idmap *heads = lp_idmap_sized(sizeof(size_t));
    size_t *next = malloc(count * sizeof *next);
    for (size_t i=count; i-- > 0;) {
        bool fresh;
        size_t *head = lp_idmap_get(heads, &decl[i].syntax, &fresh);
        next[i] = fresh ? SIZE_MAX : *head;
        *head = i;
    }
    Ids pending = {0};
    lp_vec(size_t) active = {0};
    lp_push(&pending, *syntax);
    size_t at = 0, line = 1;
    int ok = 1;
    while (pending.n) {
        lp_id id = pending.v[--pending.n];
        while (active.n) {
            FoDecl *d = decl + active.v[active.n-1];
            if (at < d->start + d->length) break;
            active.n--;
        }
        size_t *head = lp_idmap_lookup(heads, &id);
        if (head && *head != SIZE_MAX) {
            FoDecl *d = decl + *head;
            if (d->length > length-at || memcmp(text+at,d->source,d->length)) { ok=0; break; }
            d->start = at;
            d->line = line;
            lp_push(&active, *head);
            *head = next[*head];
        }
        if (active.n) {
            FoDecl *d = decl + active.v[active.n-1];
            if (d->name_at == SIZE_MAX && lp_id_eq(&id, &d->identifier)) {
                d->name_at = at;
                d->line = line;
            }
        }
        /* Advance over the already-realized text. Runs were expanded by
         * reader_parts. Only a Unicode leaf advances the byte position. */
        int64_t leaf = lp_tier0_codepoint(T0, &id);
        if (leaf >= 0) {
            uint32_t cp;
            if (!lp_utf8_next((const uint8_t *)text, length, &at, &cp) || cp != leaf) { ok=0; break; }
            if (cp == '\n') line++;
            continue;
        }
        size_t n = reader_parts(rd, &id, NULL, 0);
        if (!n || n > SIZE_MAX-pending.n) { ok=0; break; }
        lp_vec_reserve(&pending, pending.n+n);
        lp_id *children = pending.v+pending.n;
        reader_parts(rd, &id, children, n);
        for (size_t k=0; k<n/2; k++) {
            lp_id tmp = children[k];
            children[k] = children[n-1-k];
            children[n-1-k] = tmp;
        }
        pending.n += n;
    }
    lp_vec_free(&pending);
    lp_vec_free(&active);
    lp_idmap_free(heads);
    free(next);
    return ok && at == length;
}
void fo_free(FoDecl *d, size_t n) {
    for (size_t k = 0; k < n; k++) { free(d[k].kind); free(d[k].name); free(d[k].source); }
    free(d);
}
static size_t fo_read_tree(const FoTree *tree, lp_idmap *roots, Reader *rd,
                           const lp_id *file, FoDecl **declp, char **textp, size_t *tnp,
                           lp_idmap *relations, lp_buf *readings) {
    size_t tn = 0, nv;
    const lp_id *syntax = lp_idmap_lookup(roots, file);
    char *text = fo_tree_text(tree, rd, file, syntax, &tn);
    const lp_vertex *fv = fo_tree_get(tree, file, &nv);
    FoClaims claims = { 0 };
    fo_collect_claims(tree, fv, nv, &claims);
    FoDecl *dl = calloc(claims.n ? claims.n : 1, sizeof *dl);
    size_t nd = 0;
    lp_id declared;
    lp_text_id(TX, "declared identifier", strlen("declared identifier"), &declared);
    reader_prefetch_direct(rd, claims.v, claims.n);
    Ids subjects = {0}, labels = {0};
    for (size_t k = 0; k < claims.n; k++) {
        lp_id parts[4];
        if (reader_parts(rd, claims.v+k, parts, 4) != 3) continue;
        if (lp_id_eq(parts+1, &declared)) lp_push(&subjects,parts[0]);
        if (relations && lp_idmap_find(relations, parts+1) >= 0) lp_push(&labels,parts[2]);
    }
    reader_prefetch_direct(rd, subjects.v, subjects.n);
    reader_prefetch(rd, labels.v, labels.n, 0);
    lp_vec_free(&subjects); lp_vec_free(&labels);
    for (size_t k = 0; k < claims.n; k++) {
        lp_id parts[4], subject[3];
        if (reader_parts(rd, claims.v+k, parts, 4) != 3) continue;
        if (relations && lp_idmap_find(relations, parts+1) >= 0) {
            size_t length;
            char *value = reader_full_text(rd, parts+2, &length);
            if (!value) { free(text); text=NULL; break; }
            char *label = reader_text(rd, parts+1, 0);
            if (readings->n) lp_buf_byte(readings, ',');
            lp_buf_fmt(readings, "{\"occurrence\":%zu,\"claim\":", k+1);
            lp_json_id(readings, claims.v+k);
            lp_buf_cstr(readings, ",\"subject\":"); lp_json_id(readings, parts);
            lp_buf_cstr(readings, ",\"predicate\":"); lp_json_id(readings, parts+1);
            lp_buf_cstr(readings, ",\"relation\":"); lp_json_cstr(readings, label);
            lp_buf_cstr(readings, ",\"object\":"); lp_json_id(readings, parts+2);
            lp_buf_cstr(readings, ",\"value\":"); lp_json_str(readings, value, length);
            lp_buf_byte(readings, '}');
            free(label); free(value);
        }
        if (!lp_id_eq(parts+1, &declared) || reader_parts(rd, parts, subject, 3) != 2) continue;
        FoDecl *d = &dl[nd++];
        d->subject = parts[0]; d->claim = claims.v[k]; d->syntax = subject[1]; d->identifier = parts[2];
        d->kind = reader_text(rd, subject, 0); d->name = reader_text(rd, parts+2, 0);
        d->source = reader_full_text(rd, subject+1, &d->length);
        d->start = d->name_at = SIZE_MAX;
        if (!d->source) { free(text); text=NULL; break; }
    }
    if (text && syntax && !fo_positions(rd, syntax, dl, nd, text, tn)) { free(text); text=NULL; }
    if (text && !syntax) {
        /* Unwrapped code recipes retain their source as content. Only
         * locate a name inside its complete recorded declaration. */
        size_t at = 0;
        for (size_t i=0; i<nd; i++) {
            FoDecl *d = dl+i;
            const char *begin = d->length ? strstr(text+at, d->source) : NULL;
            if (!begin) continue;
            d->start = (size_t)(begin-text);
            const char *name = NULL;
            size_t nl = strlen(d->name);
            for (size_t p=0; nl && p+nl<=d->length; p++)
                if (!memcmp(d->source+p,d->name,nl) && (!p || !fo_word(d->source[p-1])) &&
                    !fo_word(d->source[p+nl])) { name = d->source+p; break; }
            if (name) d->name_at = d->start + (size_t)(name-d->source);
            d->line = cw_lines(text, name ? d->name_at : d->start);
            at = d->start + 1;
        }
    }
    lp_vec_free(&claims);
    if (!text) { fo_free(dl, nd); nd = tn = 0; dl=NULL; }
    *declp = dl;
    *textp = text;
    *tnp = tn;
    return nd;
}
static size_t fo_read(PGconn *pg, Reader *rd, const lp_id *file, FoDecl **declp, char **textp, size_t *tnp,
                      lp_idmap *relations, lp_buf *readings) {
    FoTree tree;
    fo_tree(pg, file, &tree);
    lp_idmap *roots = fo_syntax(&tree, rd, file, 1);
    size_t n = fo_read_tree(&tree, roots, rd, file, declp, textp, tnp, relations, readings);
    lp_idmap_free(roots);
    fo_tree_free(&tree);
    return n;
}
size_t fo_outline(PGconn *pg, Reader *rd, const lp_id *file, FoDecl **declp, char **textp, size_t *tnp) {
    return fo_read(pg, rd, file, declp, textp, tnp, NULL, NULL);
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
/* Predicate selection uses the same text IDs as the recipe. Unknown
 * predicates select zero readings. A malformed list cannot widen scope. */
static int outline_relations(const char *body, lp_idmap **out) {
    lp_json *j = lp_json_parse_prefix(body, strlen(body), NULL);
    uint32_t list = lp_json_get(j, LP_JSON_ROOT, "relations");
    int ok = 1;
    if (list != LP_JSON_NONE) {
        ok = lp_json_kind(j,list) == LP_JSON_ARRAY && lp_json_count(j,list) > 0;
        *out = lp_idmap_new();
        for (uint32_t i=0; ok && i<lp_json_count(j,list); i++) {
            size_t n = 0;
            const char *s = lp_json_string(j, lp_json_item(j,list,i), &n);
            lp_id predicate;
            ok = s && n && !memchr(s,0,n) && lp_text_id(TX,s,n,&predicate);
            if (ok) lp_idmap_put(*out,&predicate,NULL);
        }
    }
    lp_json_free(j);
    return ok;
}
void on_file_outline(int c, const char *body) {
    const char *want = api_optional_text(c,body,"path");
    if (!want) return;
    char fid[33] = "";
    if (api_jvalue(body,"file") && !api_jstr(body,"file",fid,sizeof fid)) {
        api_reply_error(c,400,"file must be a 32-digit ID",NULL); return;
    }
    if (!want[0] && !fid[0]) { api_http(c, 400, "{\"error\":\"path or file\"}"); return; }
    if (want[0] && fid[0]) { api_http(c, 400, "{\"error\":\"supply either path or file, not both\"}"); return; }
    if (fid[0] && !api_valid_id(fid)) { api_http(c, 400, "{\"error\":\"file is a 32-digit ID\"}"); return; }
    lp_idmap *relations = NULL;
    if (!outline_relations(body, &relations)) {
        lp_idmap_free(relations);
        api_http(c, 400, "{\"error\":\"relations must be a nonempty array of nonempty predicate names\"}");
        return;
    }
    PGconn *pg = api_db();
    if (!pg) {
        lp_idmap_free(relations);
        api_reply_error(c, 503, "database", api_db_error());
        return;
    }
    uint64_t t0 = os_monotonic_ns();
    Reader *rd = reader_new(pg);
    lp_vec(lp_id) files = { 0 };
    bool cut=false;
    if (fid[0]) {
        lp_id f;
        lp_id_unhex(fid, &f);
        char *path = api_cw_file_name(rd, &f);
        if (*path) lp_push(&files, f);
        free(path);
    } else {
        const char *base = strrchr(want, '/');
        base = base ? base + 1 : want;
        lp_ref trunk;
        if (!*base || !api_name_entity(base, &trunk, NULL, 0, NULL)) { lp_idmap_free(relations); reader_free(rd); api_http(c, 400, "{\"error\":\"path\"}"); return; }
        /* up from the file's name through the OS's record of it, to the trunks whose first vertex is that record */
        HeldUp up;
        held_up(pg, &trunk.id, 1, HELD_NAME, -1, INT32_MAX, &up);
        cut=up.cut;
        Ids ids = {0};
        for (size_t i = 0; i < up.n; i++)
            if (up.node[i].file) lp_push(&ids, up.node[i].id);
        char **paths = api_cw_file_names(rd, ids.v, ids.n);
        for (size_t i = 0; i < ids.n; i++) {
            char *path = paths[i];
            size_t pl = strlen(path), wl = strlen(want);
            if (pl >= wl && !strcmp(path + pl - wl, want) && (pl == wl || want[0] == '/' || path[pl - wl - 1] == '/'))
                lp_push(&files, ids.v[i]);
            free(path);
        }
        free(paths);
        lp_vec_free(&ids);
        held_up_free(&up);
    }
    lp_buf out = { 0 };
    lp_buf_cstr(&out, "{\"database\":");
    lp_json_str(&out, PQdb(pg), strlen(PQdb(pg)));
    lp_buf_cstr(&out, ",\"files\":[");
    char **names = api_cw_file_names(rd, files.v, files.n);
    FoTree tree;
    fo_trees(pg, files.v, files.n, &tree);
    lp_idmap *roots = fo_syntax(&tree, rd, files.v, files.n);
    for (size_t f = 0; f < files.n; f++) {
        FoDecl *dl = NULL;
        char *text = NULL;
        lp_buf readings = {0};
        size_t tn = 0, nd = fo_read_tree(&tree, roots, rd, &files.v[f], &dl, &text, &tn, relations, &readings);
        if (!text) {
            lp_buf_free(&readings); lp_buf_free(&out); lp_idmap_free(relations);
            for (size_t j=f; j<files.n; j++) free(names[j]);
            free(names); lp_idmap_free(roots); fo_tree_free(&tree);
            lp_vec_free(&files); reader_free(rd);
            api_http(c, 422, "{\"error\":\"source or reading could not be realized completely\"}");
            return;
        }
        char *path = names[f], fh[33];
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
            lp_buf_cstr(&out, ",\"claim\":"); lp_json_id(&out, &dl[k].claim);
            lp_buf_cstr(&out, ",\"subject\":"); lp_json_id(&out, &dl[k].subject);
            lp_buf_cstr(&out, ",\"syntax\":"); lp_json_id(&out, &dl[k].syntax);
            if (dl[k].start != SIZE_MAX)
                lp_buf_fmt(&out, ",\"byte_start\":%zu,\"byte_end\":%zu", dl[k].start, dl[k].start+dl[k].length);
            if (dl[k].line) lp_buf_fmt(&out, ",\"line\":%zu", dl[k].line);
            lp_buf_byte(&out, '}');
        }
        lp_buf_byte(&out, ']');
        if (relations) {
            lp_buf_cstr(&out, ",\"readings\":[");
            if (readings.n) lp_buf_put(&out, readings.b, readings.n);
            lp_buf_byte(&out, ']');
        }
        lp_buf_free(&readings);
        if (api_jbool(body, "include_text", 0)) {
            lp_buf_cstr(&out, ",\"text\":");
            lp_json_str(&out, text, strlen(text));
        }
        lp_buf_byte(&out, '}');
        fo_free(dl, nd);
        free(text);
    }
    lp_buf_fmt(&out, "],\"truncated\":%s,\"ms\":%.3f}", cut ? "true" : "false", (double)(os_monotonic_ns() - t0) / 1e6);
    free(names); lp_idmap_free(roots); fo_tree_free(&tree);
    lp_idmap_free(relations);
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

/* Context spans can overlap. Count each newline once and use its byte
 * position to look up all three line numbers for each occurrence. */
typedef lp_vec(size_t) Newlines;
static size_t line_at(const Newlines *lines, size_t pos) {
    size_t lo=0, hi=lines->n;
    while (lo < hi) {
        size_t mid=lo+(hi-lo)/2;
        if (lines->v[mid] < pos) lo=mid+1;
        else hi=mid;
    }
    return lo+1;
}

void on_code_where(int c, const char *body) {
    const char *name=api_input_text(body,api_jvalue(body,"query")?"query":"input");
    const char *under=api_optional_text(c,body,"path");
    if (!under) return;
    if (!name) { api_reply_error(c,400,"query must be nonempty",NULL); return; }
    /* Only explicit projection options restrict a reply. A zero context or
     * occurrence count is a valid request for metadata alone. */
    int limit=-1, context=-1, per=-1, defs_only=api_jbool(body,"defines",0);
    if ((api_jvalue(body,"limit") && (!api_jint(body,"limit",&limit) || limit<1)) ||
        (api_jvalue(body,"context") && (!api_jint(body,"context",&context) || context<0)) ||
        (api_jvalue(body,"occurrences") && (!api_jint(body,"occurrences",&per) || per<0))) {
        api_reply_error(c,400,"limit must be positive, context and occurrences nonnegative",NULL);
        return;
    }
    lp_ref trunk;
    if (!api_name_entity(name,&trunk,NULL,0,NULL)) { api_http(c,500,"{\"error\":\"tier0\"}"); return; }
    PGconn *pg=api_cc_db(c); if(!pg) return;
    uint64_t t0=os_monotonic_ns(); HeldUp d;
    held_up(pg,&trunk.id,1,HELD_CONTENT,-1,INT32_MAX,&d);
    size_t nfiles=0; for(size_t i=0;i<d.n;i++) nfiles+=d.node[i].file;
    double walk_ms=(double)(os_monotonic_ns()-t0)/1e6;
    Reader *rd=reader_new(pg);
    typedef struct { CwFile rank; FoDecl *declarations; size_t count,length; char *text; } Found;
    Found *found=calloc(nfiles+1,sizeof *found); size_t nf=0;
    /* A file is eligible by its recorded path, before resolving any
     * syntax. The graph walk may supply the same term in many files. */
    Ids candidates = {0};
    for (size_t i = 0; i < d.n; i++)
        if (d.node[i].file) lp_push(&candidates, d.node[i].id);
    char **paths = api_cw_file_names(rd, candidates.v, candidates.n);
    size_t kept = 0;
    for (size_t i = 0; i < candidates.n; i++) {
        if (under[0] && !strstr(paths[i], under)) { free(paths[i]); continue; }
        candidates.v[kept] = candidates.v[i];
        paths[kept++] = paths[i];
    }
    candidates.n = kept;
    FoTree tree;
    fo_trees(pg, candidates.v, kept, &tree);
    lp_idmap *roots = fo_syntax(&tree, rd, candidates.v, kept);
    size_t name_length = strlen(name);
    for (size_t i = 0; i < kept; i++) {
        char *path = paths[i];
        Found f = {0};
        f.rank.file = candidates.v[i];
        f.rank.path = path;
        f.count = fo_read_tree(&tree, roots, rd, &candidates.v[i], &f.declarations, &f.text, &f.length, NULL, NULL);
        if (!f.text) {
            for (size_t j = i; j < kept; j++) free(paths[j]);
            for (size_t j = 0; j < nf; j++) {
                fo_free(found[j].declarations, found[j].count);
                free(found[j].text);
                free(found[j].rank.path);
            }
            free(found); free(paths); lp_vec_free(&candidates);
            fo_tree_free(&tree); lp_idmap_free(roots);
            reader_free(rd); held_up_free(&d);
            api_reply_error(c,422,"a matching file could not be realized completely",NULL);
            return;
        }
        for(size_t k=0;k<f.count;k++) if(!strcmp(f.declarations[k].name,name)) f.rank.defines=1;
        const char *at=f.text;
        while(at && (at=strstr(at,name))){ f.rank.occ++; at+=name_length; }
        if(!f.rank.occ||(defs_only&&!f.rank.defines)){fo_free(f.declarations,f.count);free(f.text);free(path);continue;}
        found[nf++]=f;
    }
    free(paths);
    lp_vec_free(&candidates);
    lp_idmap_free(roots);
    fo_tree_free(&tree);
    /* CwFile is the first member: preserve definition-first ordering. */
    lp_sort(found,nf,sizeof *found,cw_file_cmp);
    char idh[33]; api_hex_id(&trunk.id,idh);
    lp_buf out={0};
    lp_buf_cstr(&out,"{\"query\":"); lp_json_str(&out,name,strlen(name));
    lp_buf_fmt(&out,",\"id\":\"%s\",\"database\":",idh); lp_json_str(&out,PQdb(pg),strlen(PQdb(pg)));
    lp_buf_fmt(&out,",\"levels\":%d,\"nodes\":%zu,\"files\":%zu,\"cut\":%s,\"hits\":[",
               d.levels,d.n,nf,(d.cut || (limit>=0 && nf>(size_t)limit))?"true":"false");
    size_t shown=0;
    for(size_t f=0;f<nf&&(limit<0 || shown<(size_t)limit);f++){
        Found *file=&found[f]; char fh[33]; api_hex_id(&file->rank.file,fh);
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
        lp_buf_fmt(&out,"],\"occurrences\":%zu,\"at\":[",file->rank.occ);
        Newlines lines={0};
        if (per!=0) for (size_t p=0;p<file->length;p++)
            if (file->text[p]=='\n') lp_push(&lines,p);
        const char *at=file->text; size_t emitted=0;
        while((per<0 || emitted<(size_t)per)&&(at=strstr(at,name))){
            size_t position=(size_t)(at-file->text),start=position,end=position+strlen(name);
            long holder=fo_holder(file->declarations,file->count,position);
            if(holder>=0){start=file->declarations[holder].start;end=start+file->declarations[holder].length;}
            else {while(start&&file->text[start-1]!='\n')start--;while(end<file->length&&file->text[end]!='\n')end++;}
            size_t line=line_at(&lines,position),line0=line_at(&lines,start),line1=line_at(&lines,end)-(end>start&&file->text[end-1]=='\n');
            lp_buf_fmt(&out,"%s{\"line\":%zu,\"line0\":%zu,\"line1\":%zu,\"context\":",emitted?",":"",line,line0,line1);
            size_t bytes=end-start; if(context>=0 && bytes>(size_t)context) bytes=(size_t)context;
            while(bytes&&((uint8_t)file->text[start+bytes]&0xc0)==0x80)bytes--;
            lp_json_str(&out,file->text+start,bytes);
            lp_buf_fmt(&out,",\"context_truncated\":%s",bytes<end-start?"true":"false");
            lp_buf_cstr(&out,",\"enclosing\":");
            size_t head=strcspn(file->text+start,"\r\n");if(head>end-start)head=end-start;
            while(head&&((uint8_t)file->text[start+head]&0xc0)==0x80)head--;
            lp_json_str(&out,file->text+start,head);
            lp_buf_byte(&out,'}');emitted++;at+=strlen(name);
        }
        lp_vec_free(&lines);
        lp_buf_fmt(&out,"],\"occurrences_truncated\":%s}",emitted<file->rank.occ?"true":"false");shown++;
    }
    lp_buf_fmt(&out,"],\"shown\":%zu,\"walk_ms\":%.3f,\"ms\":%.3f}",shown,walk_ms,(double)(os_monotonic_ns()-t0)/1e6);
    for(size_t f=0;f<nf;f++){fo_free(found[f].declarations,found[f].count);free(found[f].text);free(found[f].rank.path);}
    free(found);reader_free(rd);held_up_free(&d);
    api_reply_buf(c,200,&out);
}
