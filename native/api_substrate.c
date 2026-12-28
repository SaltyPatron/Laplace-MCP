#define _GNU_SOURCE
#include "api_internal.h"

/* Native reports the full decomposition length even when no output is
 * requested. Size the copy from that count, including repeated positions. */
static lp_ref *all_parts(const char *text, lp_ref *root, size_t *n) {
    if (!api_name_entity(text, root, NULL, 0, n) || !*n) return NULL;
    lp_ref *parts = lp_alloc(sizeof *parts * *n);
    size_t written = 0;
    if (!api_name_entity(text, root, parts, *n, &written) || written != *n) {
        lp_free(parts);
        return NULL;
    }
    return parts;
}

void on_embeddings(int c, const char *body) {
    uint64_t t0 = os_monotonic_ns();
    const char *single = api_input_text(body, "input");
    const char **inputs = NULL;
    size_t ni;
    if (single) {
        inputs = lp_alloc(sizeof *inputs);
        inputs[0] = single;
        ni = 1;
    } else {
        ni = api_parse_str_array(body, api_jvalue(body,"input") ? "input" : "inputs", &inputs);
        if (!ni) { api_reply_error(c, 400, "input", NULL); return; }
    }
    lp_buf out = { 0 };
    lp_buf_cstr(&out, "{\"object\":\"list\",\"model\":\"laplace\",\"data\":[");
    for (size_t i = 0; i < ni; i++) {
        lp_ref trunk;
        size_t np = 0;
        lp_ref *parts = all_parts(inputs[i], &trunk, &np);
        if (!parts) {
            lp_free(inputs);
            lp_buf_free(&out);
            api_http(c, 500, "{\"error\":\"tier0\"}");
            return;
        }
        size_t total_parts = np;
        char id[33];
        api_hex_id(&trunk.id, id);
        lp_buf_fmt(&out, "%s{\"object\":\"embedding\",\"index\":%zu,\"embedding\":", i ? "," : "", i);
        api_unit_coord_json(&trunk, &out);
        lp_buf_fmt(&out, ",\"id\":\"%s\",\"tier\":%u,\"coord\":", id, trunk.tier);
        api_coord_json(&trunk, &out);
        lp_buf_fmt(&out, ",\"hilbert\":\"%016llx\",\"parts\":[", (unsigned long long)lp_hilbert4(&trunk.c));
        api_parts_json(parts, np, &out);
        lp_buf_fmt(&out, "],\"parts_total\":%zu,\"parts_complete\":%s}", total_parts, total_parts == np ? "true" : "false");
        lp_free(parts);
    }
    lp_free(inputs);
    double ms = (double)(os_monotonic_ns() - t0) / 1e6;
    lp_buf_fmt(&out, "],\"usage\":{\"prompt_tokens\":%zu,\"total_tokens\":%zu},\"ms\":{\"identity\":%.3f}}", ni, ni, ms);
    api_reply_buf(c, 200, &out);
}

/* One constituent reference in a mixed-tier path. Non-atomic content is read
 * the same way as the trunk: the paths that hold it, and their attestations.
 * Its own constituents stay on it, so a word's codepoints are not dropped and are not searched as the trunk. */
typedef struct {
    lp_id id;
    int tier;
    int stored_tier;
    int cp;
    int have_c;
    lp_coord c;
    Hold *h;
    int nh;
    Attested *att;
    int natt;
    lp_id *kids;
    int *ktier;
    int *kcp;
    int nkids;
} Down;

/* A deterministic identity is not presence. Prepared canonical content and
 * database recording are separate bases; neither implies testimony. */
static const char *content_storage(const lp_id *id, int stored_tier) {
    if (stored_tier >= 0) return "database";
    if (lp_tier0_codepoint(T0, id) >= 0) return "tier0-cache";
    return lp_highway_find(api_view_highway(), id) ? "highway-cache" : "unresolved";
}

static void emit_content_state(lp_buf *out, const lp_id *id, int stored_tier) {
    const char *storage = content_storage(id, stored_tier);
    lp_buf_fmt(out, ",\"recorded\":%s,\"storage\":\"%s\",\"stored_tier\":", stored_tier >= 0 ? "true" : "false", storage);
    if (stored_tier >= 0) lp_buf_fmt(out, "%d", stored_tier);
    else lp_buf_cstr(out, "null");
}

static void emit_discovery_match(lp_buf *out, const lp_id *id,
                                 int tier, int stored_tier, const char *kind,
                                 const lp_id *parent, int ordinal, int *shown) {
    if (!strcmp(content_storage(id, stored_tier), "unresolved")) return;
    char hex[33]; api_hex_id(id, hex);
    lp_buf_fmt(out, "%s{\"id\":\"%s\",\"tier\":%d,\"match\":\"%s\"", (*shown)++ ? "," : "", hex, tier, kind);
    emit_content_state(out, id, stored_tier);
    if (parent) {
        api_hex_id(parent, hex);
        lp_buf_fmt(out, ",\"via\":\"%s\",\"ordinal\":%d", hex, ordinal);
    }
    lp_buf_byte(out, '}');
}

static void downs_free(Down *d, int n) {
    if (!d) return;
    for (int i = 0; i < n; i++) {
        holds_free(d[i].h, d[i].nh);
        free(d[i].att);
        free(d[i].kids);
        free(d[i].ktier);
        free(d[i].kcp);
    }
    free(d);
}

static void emit_ids(lp_buf *b, const uint8_t *path, int plen, int *nids) {
    size_t m = path && plen > 0 ? lp_path_ids(path, (size_t)plen, NULL, 0) : 0;
    *nids = (int)m;
    lp_id *ids = malloc(sizeof(lp_id) * (m ? m : 1));
    if (m) lp_path_ids(path, (size_t)plen, ids, m);
    lp_buf_byte(b, '[');
    for (size_t i = 0; i < m; i++) {
        char hex[33];
        api_hex_id(&ids[i], hex);
        lp_buf_fmt(b, "%s\"%s\"", i ? "," : "", hex);
    }
    lp_buf_byte(b, ']');
    free(ids);
}

/* What the records under one trunk said of one claim: games (the records that say it), tokens (with the times each says
 * it), score (the mean a game), position (the least any gave it; null when none did). */
static void emit_att_rows(lp_buf *b, const Attested *att, int rows) {
    for (int i = 0; i < rows; i++) {
        char claim[33], trunk[33], pos[16] = "null";
        api_hex_id(&att[i].claim, claim);
        api_hex_id(&att[i].trunk, trunk);
        if (att[i].position) snprintf(pos, sizeof pos, "%u", att[i].position);
        lp_buf_fmt(b,
            "%s{\"claim\":\"%s\",\"trunk\":\"%s\",\"witness\":%s,\"trust\":%.6g,"
            "\"games\":%.0f,\"tokens\":%.0f,\"score\":%.6g,\"position\":%s}",
            i ? "," : "", claim, trunk, att[i].witness ? "true" : "false", att[i].trust,
            att[i].games, att[i].tokens, att[i].games > 0 ? att[i].score / att[i].games : 0.0, pos);
    }
}

typedef struct {
    int idx;
    double conf;
} SearchClaimOrder;

static int search_claim_order_cmp(const void *a, const void *b) {
    const SearchClaimOrder *x = (const SearchClaimOrder *)a;
    const SearchClaimOrder *y = (const SearchClaimOrder *)b;
    if (x->conf < y->conf) return 1;
    if (x->conf > y->conf) return -1;
    return (x->idx > y->idx) - (x->idx < y->idx);
}

/* One constituent. Tier 0 carries its codepoint. A tier at or above 2 carries the paths that hold it. */
static void emit_down(lp_buf *b, const Down *d, int fan) {
    char eid[33];
    api_hex_id(&d->id, eid);
    lp_buf_fmt(b, "{\"id\":\"%s\",\"tier\":%d", eid, d->tier);
    emit_content_state(b, &d->id, d->stored_tier);
    if (d->cp >= 0) lp_buf_fmt(b, ",\"codepoint\":%d", d->cp);
    if (d->have_c) {
        lp_ref r;
        memset(&r, 0, sizeof r);
        r.c = d->c;
        lp_buf_cstr(b, ",\"coord\":");
        api_coord_json(&r, b);
    }
    if (d->nkids > 0) {
        lp_buf_cstr(b, ",\"constituents\":[");
        for (int k = 0; k < d->nkids; k++) {
            char kid[33];
            api_hex_id(&d->kids[k], kid);
            lp_buf_fmt(b, "%s{\"id\":\"%s\",\"tier\":%d", k ? "," : "", kid, d->ktier[k]);
            if (d->kcp[k] >= 0) lp_buf_fmt(b, ",\"codepoint\":%d", d->kcp[k]);
            lp_buf_byte(b, '}');
        }
        lp_buf_byte(b, ']');
    }
    if (d->cp < 0) {
        int nh = d->nh;
        Hold *h = d->h;
        SearchClaimOrder *order = malloc(sizeof(SearchClaimOrder) * (size_t)(nh ? nh : 1));
        int nco = 0, noo = 0;
        for (int i = 0; i < nh; i++) {
            if (h[i].claim) {
                order[nco].idx = i;
                order[nco].conf = h[i].stood ? lp_confidence(&h[i].r, 2.0) : 0.0;
                nco++;
            } else noo++;
        }
        if (nco > 1) lp_sort(order, (size_t)nco, sizeof(SearchClaimOrder), search_claim_order_cmp);
        int ncret = nco, noret = noo;
        if (fan > 0) {
            if (ncret > fan) ncret = fan;
            if (noret > fan) noret = fan;
        }
        lp_buf_fmt(b, ",\"holds_read\":%d,\"claims_read\":%d,\"occurrences_read\":%d,\"claims\":[", nh, nco, noo);
        for (int i = 0; i < ncret; i++) {
            Hold *s = &h[order[i].idx];
            char id[33];
            int nids = 0;
            api_hex_id(&s->entity, id);
            lp_buf_fmt(b,
                    "%s{\"entity\":\"%s\",\"tier\":%d,\"stood\":%s,\"confidence\":%.6f,"
                    "\"rating\":%.3f,\"deviation\":%.3f,\"volatility\":%.6f,\"matches\":%" PRId64 ",\"constituents\":",
                    i ? "," : "", id, (int)s->tier, s->stood ? "true" : "false", order[i].conf,
                    s->r.rating, s->r.deviation, s->r.volatility, s->matches);
            emit_ids(b, s->path, s->path_len, &nids);
            lp_buf_fmt(b, ",\"n\":%d}", nids);
        }
        lp_buf_cstr(b, "],\"occurrences\":[");
        for (int i = 0, seen = 0; i < nh && seen < noret; i++) {
            if (h[i].claim) continue;
            char id[33];
            int nids = 0;
            api_hex_id(&h[i].entity, id);
            lp_buf_fmt(b, "%s{\"entity\":\"%s\",\"tier\":%d,\"constituents\":", seen ? "," : "", id, (int)h[i].tier);
            emit_ids(b, h[i].path, h[i].path_len, &nids);
            lp_buf_fmt(b, ",\"n\":%d}", nids);
            seen++;
        }
        lp_buf_cstr(b, "],\"attestations\":[");
        emit_att_rows(b, d->att, d->natt);
        lp_buf_byte(b, ']');
        free(order);
    }
    lp_buf_byte(b, '}');
}

void on_search(int c, const char *body) {
    const char *text = api_input_text(body,"input");
    char idbuf[64];
    lp_ref trunk, *parts = NULL;
    size_t np = 0;
    uint64_t t0 = os_monotonic_ns();
    if (text) {
        parts = all_parts(text,&trunk,&np);
        if (!parts) {
            api_http(c, 500, "{\"error\":\"tier0\"}");
            return;
        }
        api_hex_id(&trunk.id, idbuf);
    } else if (api_jstr(body, "id", idbuf, sizeof idbuf) && api_valid_id(idbuf)) {
        memset(&trunk, 0, sizeof trunk);
        np = 0;
    } else {
        api_http(c, 400, "{\"error\":\"input or id\"}");
        return;
    }
    size_t total_parts=np;
    if (np > INT_MAX) {
        lp_free(parts); api_reply_error(c,400,"input exceeds tier ordinal range",NULL); return;
    }
    double id_ms = (double)(os_monotonic_ns() - t0) / 1e6;
    PGconn *pg=api_db();
    if(!pg){
        lp_free(parts);
        api_reply_error(c,503,"database",api_db_error());
        return;
    }
    int fan = 0;
    if (api_jvalue(body, "fan") && (!api_jint(body, "fan", &fan) || fan < 0)) {
        lp_free(parts);
        api_http(c, 400, "{\"error\":\"fan must be a nonnegative integer\"}");
        return;
    }
    int text_input=np>0;
    if(!text_input){lp_id_unhex(idbuf,&trunk.id);api_hex_id(&trunk.id,idbuf);}
    const lp_tier0_record *cached=lp_highway_find(api_view_highway(),&trunk.id);
    int64_t codepoint=lp_tier0_codepoint(T0,&trunk.id);
    if(!text_input && codepoint>=0){trunk=lp_ref_atom(T0,(uint32_t)codepoint);parts=lp_alloc(sizeof *parts);parts[0]=trunk;np=total_parts=1;}
    else if(!text_input && cached){
        if (!lp_highway_decompose(api_view_highway(),TX,&trunk.id,NULL,NULL,&trunk,NULL,0,&np) || np > INT_MAX) {
            api_reply_error(c,503,"invalid highway components",NULL); return;
        }
        parts=lp_alloc(sizeof *parts * np);
        if(!lp_highway_decompose(api_view_highway(),TX,&trunk.id,NULL,NULL,&trunk,parts,np,&total_parts) || total_parts!=np){
            lp_free(parts);
            api_http(c,503,"{\"error\":\"Highway components disagree with canonical content\"}");return;
        }
    }
    Args sa={0};arg_ids(&sa,&trunk.id,1);
    char err[512];
    PGresult *entity_row=lpm_read_try(pg,LP_SQL_ENTITIES_TIER_MASK,&sa,err,sizeof err);
    if(!entity_row){lp_free(parts);args_free(&sa);api_http(c,503,"{\"error\":\"entity\"}");return;}
    int recorded=PQntuples(entity_row)?(int)col_i16(entity_row,0,0):-1;
    if(!np && recorded>=0)trunk.tier=(uint8_t)recorded;
    t0=os_monotonic_ns();int nh=0;
    /* The endpoint returns actual totals and ranks qualified claims. A
     * holder overflow sentinel cannot supply either. Apply display fan only
     * after counting and ranking, including for child occurrences. */
    int hold_cap = -1;
    int root_hub[2] = { 0, 0 };
    Hold *h=holds_capped(pg,&trunk.id,1,hold_cap,1,3,root_hub,&nh);
    PGresult *self=lpm_read_try(pg,LP_SQL_PHYSICALITIES_BY_ID,&sa,err,sizeof err);
    args_free(&sa);
    if(!self){
        lp_free(parts);PQclear(entity_row);holds_free(h,nh);api_reply_error(c,503,"physicality",err);return;
    }
    /* Who said this ID and every claim that holds it: a walk up the containment from them (the engine's attested). */
    int nclaim = 0;
    for (int i = 0; i < nh; i++) nclaim += h[i].claim;
    lp_id *cids = malloc(sizeof(lp_id) * (size_t)(nclaim + 1));
    int ncids = 0;
    cids[ncids++] = trunk.id;
    for (int i = 0; i < nh; i++) if (h[i].claim) cids[ncids++] = h[i].entity;
    int natt = 0;
    Attested *att = attested(pg, cids, ncids, &natt, NULL);
    /* Read non-atomic references by ID. Neither packaging depth nor a stored
     * tier is a semantic content-type test. */
    Down *down = NULL;
    int ndown = 0;
    if (np) {
        ndown = (int)np;
        down = calloc((size_t)ndown, sizeof *down);
        lp_id *ids=lp_alloc(sizeof *ids * np);
        int *stored=lp_alloc(sizeof *stored * np);
        for(int i=0;i<ndown;i++)ids[i]=parts[i].id;
        tiers_of(pg,ids,ndown,stored);
        for (int i = 0; i < ndown; i++) {
            down[i].id = parts[i].id;
            down[i].stored_tier = stored[i];
            down[i].tier = stored[i]>=0?stored[i]:parts[i].tier;
            down[i].cp = (int)lp_tier0_codepoint(T0, &parts[i].id);
            down[i].have_c = 1;
            down[i].c = parts[i].c;
        }
        lp_free(ids);lp_free(stored);
    } else if (PQntuples(self) > 0) {
        const uint8_t *pw = (const uint8_t *)PQgetvalue(self, 0, 0);
        int plen = PQgetlength(self, 0, 0);
        size_t m = lp_path_ids(pw, (size_t)plen, NULL, 0);
        ndown = (int)m;
        down = calloc((size_t)(ndown ? ndown : 1), sizeof *down);
        lp_id *ids = malloc(sizeof(lp_id) * (m ? m : 1));
        if (m) lp_path_ids(pw, (size_t)plen, ids, m);
        int *tiers=malloc(sizeof(int)*(m?m:1));tiers_of(pg,ids,ndown,tiers);
        for (int i = 0; i < ndown; i++) {
            down[i].id=ids[i];down[i].cp=(int)lp_tier0_codepoint(T0,ids+i);
            down[i].stored_tier=tiers[i];
            down[i].tier=down[i].cp>=0?0:tiers[i];
        }
        free(tiers);
        free(ids);
    }
    for (int i = 0; i < ndown; i++) {
        if (down[i].cp >= 0) continue;
        int dhub[2] = { 0, 0 };
        down[i].h = holds_capped(pg,&down[i].id, 1, hold_cap, 1, 3, dhub, &down[i].nh);
        int nc = 0;
        for (int k = 0; k < down[i].nh; k++) nc += down[i].h[k].claim;
        lp_id *cids2 = malloc(sizeof(lp_id) * (size_t)(nc + 1));
        int n2 = 0;
        cids2[n2++] = down[i].id;
        for (int k = 0; k < down[i].nh; k++) if (down[i].h[k].claim) cids2[n2++] = down[i].h[k].entity;
        down[i].att = attested(pg, cids2, n2, &down[i].natt, NULL);
        free(cids2);
    }
    /* One stored-path frontier and one tier frontier for the entire layer.
     * Duplicate constituent occurrences retain their own Down slots. */
    lp_vec(lp_id) roots={0};lp_vec(int) slots={0};
    for(int i=0;i<ndown;i++)if(down[i].cp<0){lp_push(&roots,down[i].id);lp_push(&slots,i);}
    int npaths=0;Hold *paths=paths_of(pg,roots.v,(int)roots.n,&npaths);
    lp_vec(lp_id) children={0};
    for(int row=0;row<npaths;row++){
        Down *node=down+slots.v[paths[row].src];
        size_t count=lp_path_ids(paths[row].path,(size_t)paths[row].path_len,NULL,0);
        node->nkids=(int)count;node->kids=malloc(sizeof(lp_id)*(count?count:1));
        node->ktier=malloc(sizeof(int)*(count?count:1));node->kcp=malloc(sizeof(int)*(count?count:1));
        if(count)lp_path_ids(paths[row].path,(size_t)paths[row].path_len,node->kids,count);
        for(size_t k=0;k<count;k++)lp_push(&children,node->kids[k]);
    }
    int *tiers=malloc(sizeof(int)*(children.n?children.n:1));tiers_of(pg,children.v,(int)children.n,tiers);
    size_t offset=0;
    /* paths are ID ordered, so distribute in that same order. */
    for(int row=0;row<npaths;row++){
        Down *node=down+slots.v[paths[row].src];
        for(int k=0;k<node->nkids;k++){
            node->kcp[k]=(int)lp_tier0_codepoint(T0,node->kids+k);
            node->ktier[k]=node->kcp[k]>=0?0:tiers[offset];offset++;
        }
    }
    free(tiers);holds_free(paths,npaths);lp_vec_free(&children);lp_vec_free(&slots);lp_vec_free(&roots);
    double db_ms = (double)(os_monotonic_ns() - t0) / 1e6;
    SearchClaimOrder *order = malloc(sizeof(SearchClaimOrder) * (size_t)(nh ? nh : 1));
    int nco = 0, noo = 0;
    for (int i = 0; i < nh; i++) {
        if (h[i].claim) {
            order[nco].idx = i;
            order[nco].conf = h[i].stood ? lp_confidence(&h[i].r, 2.0) : 0.0;
            nco++;
        } else {
            noo++;
        }
    }
    if (nco > 1) lp_sort(order, (size_t)nco, sizeof(SearchClaimOrder), search_claim_order_cmp);
    int ncret = nco, noret = noo;
    if (fan > 0) {
        if (ncret > fan) ncret = fan;
        if (noret > fan) noret = fan;
    }
    int have_db_hilbert = 0;
    int64_t db_hilbert = 0;
    int have_db_coord = 0;
    double db_coord[4] = { 0, 0, 0, 0 };
    if (!np && recorded >= 0) {
        uint8_t has_c = 0;
        coords_of(pg, &trunk.id, 1, db_coord, &has_c);
        have_db_coord = has_c ? 1 : 0;
        Args ha = { 0 };
        arg_ids(&ha, &trunk.id, 1);
        PGresult *hr = lpm_read_try(pg, LP_SQL_ENTITIES_ORDINAL_HILBERT, &ha, err, sizeof err);
        args_free(&ha);
        if (hr) {
            if (PQntuples(hr) > 0) {
                db_hilbert = col_i64(hr, 0, 1);
                have_db_hilbert = 1;
            }
            PQclear(hr);
        }
    }
    lp_buf out = { 0 };
    lp_buf_fmt(&out,
            "{\"id\":\"%s\",\"tier\":%u,\"fan\":%d,\"coord\":",
            idbuf, recorded>=0?(unsigned)recorded:trunk.tier, fan);
    if (np) api_coord_json(&trunk, &out);
    else if (have_db_coord) lp_buf_fmt(&out, "[%.17g,%.17g,%.17g,%.17g]", db_coord[0], db_coord[1], db_coord[2], db_coord[3]);
    else lp_buf_cstr(&out, "null");
    if (np) lp_buf_fmt(&out, ",\"hilbert\":\"%016llx\",\"parts\":[", (unsigned long long)lp_hilbert4(&trunk.c));
    else if (have_db_hilbert) lp_buf_fmt(&out, ",\"hilbert\":\"%016llx\",\"parts\":[", (unsigned long long)db_hilbert);
    else lp_buf_cstr(&out, ",\"hilbert\":null,\"parts\":[");
    if (np) api_parts_json(parts, np, &out);
    lp_buf_fmt(&out,
            "],\"parts_total\":%zu,\"parts_complete\":%s,\"ms\":{\"identity\":%.3f,\"database\":%.3f},"
            "\"holds_read\":%d,\"claims_read\":%d,\"occurrences_read\":%d,\"physicality\":[",
            total_parts,total_parts==np?"true":"false",id_ms, db_ms, nh, nco, noo);
    for (int i = 0; i < PQntuples(self); i++) {
        int nids = 0;
        int tier = (int)lp_be(PQgetvalue(self, i, 1), 2);
        int claim = api_mask_claim(PQgetvalue(self, i, 2), PQgetlength(self, i, 2));
        lp_buf_fmt(&out, "%s{\"tier\":%d,\"claim\":%s,\"constituents\":", i ? "," : "", tier, claim ? "true" : "false");
        emit_ids(&out, (const uint8_t *)PQgetvalue(self, i, 0), PQgetlength(self, i, 0), &nids);
        lp_buf_fmt(&out, ",\"n\":%d,\"mask\":", nids);
        lp_json_str(&out, PQgetvalue(self, i, 3), strlen(PQgetvalue(self, i, 3)));
        lp_buf_cstr(&out, ",\"vertices\":[");
        size_t nv=lp_path_vertices((const uint8_t *)PQgetvalue(self,i,0),(size_t)PQgetlength(self,i,0),NULL,0);
        lp_vertex *vertices=malloc((nv?nv:1)*sizeof *vertices);
        lp_path_vertices((const uint8_t *)PQgetvalue(self,i,0),(size_t)PQgetlength(self,i,0),vertices,nv);
        for(size_t k=0;k<nv;k++){
            char member[33];api_hex_id(&vertices[k].id,member);
            lp_buf_fmt(&out,"%s{\"id\":\"%s\",\"ordinal\":%zu,\"position\":%u,\"run\":%u,\"said\":%u,\"outcome\":%u,\"spare\":%u}",k?",":"",member,k,vertices[k].position,vertices[k].run,vertices[k].said,vertices[k].outcome,vertices[k].spare);
        }
        free(vertices);lp_buf_cstr(&out,"],\"facets\":");
        api_emit_mask_values(&out,PQgetvalue(self,i,2),PQgetlength(self,i,2));lp_buf_byte(&out,'}');
    }
    lp_buf_cstr(&out, "],\"claims\":[");
    int shown = 0;
    for (int i = 0; i < ncret; i++) {
        Hold *s = &h[order[i].idx];
        char eid[33];
        api_hex_id(&s->entity, eid);
        int nids = 0;
        lp_buf_fmt(&out,
                "%s{\"entity\":\"%s\",\"tier\":%d,\"stood\":%s,\"confidence\":%.6f,"
                "\"rating\":%.3f,\"deviation\":%.3f,\"volatility\":%.6f,\"matches\":%" PRId64 ",\"constituents\":",
                shown ? "," : "", eid, (int)s->tier, s->stood ? "true" : "false", order[i].conf,
                s->r.rating, s->r.deviation, s->r.volatility, s->matches);
        emit_ids(&out, s->path, s->path_len, &nids);
        lp_buf_fmt(&out, ",\"n\":%d}", nids);
        shown++;
    }
    lp_buf_cstr(&out, "],\"occurrences\":[");
    shown = 0;
    for (int i = 0, seen = 0; i < nh && seen < noret; i++) {
        if (h[i].claim) continue;
        char eid[33];
        api_hex_id(&h[i].entity, eid);
        int nids = 0;
        lp_buf_fmt(&out, "%s{\"entity\":\"%s\",\"tier\":%d,\"constituents\":", shown ? "," : "", eid, (int)h[i].tier);
        emit_ids(&out, h[i].path, h[i].path_len, &nids);
        lp_buf_fmt(&out, ",\"n\":%d}", nids);
        shown++;
        seen++;
    }
    lp_buf_cstr(&out, "],\"attestations\":[");
    emit_att_rows(&out, att, natt);
    lp_buf_cstr(&out, "],\"constituents\":[");
    for (int i = 0; i < ndown; i++) {
        if (i) lp_buf_byte(&out, ',');
        emit_down(&out, &down[i], fan);
    }
    lp_buf_cstr(&out,"],\"database\":");lp_json_str(&out,PQdb(pg),strlen(PQdb(pg)));
    lp_buf_fmt(&out,",\"recorded\":%s,\"stored_tier\":",recorded>=0?"true":"false");
    if(recorded>=0)lp_buf_fmt(&out,"%d",recorded);else lp_buf_cstr(&out,"null");
    lp_buf_cstr(&out,",\"computed_tier\":");
    if(text_input)lp_buf_fmt(&out,"%u",trunk.tier);else lp_buf_cstr(&out,"null");
    lp_buf_cstr(&out,",\"canonical_tier\":");if(np)lp_buf_fmt(&out,"%u",trunk.tier);else lp_buf_cstr(&out,"null");
    lp_buf_cstr(&out,",\"cache_tier\":");if(codepoint>=0)lp_buf_cstr(&out,"0");else if(cached)lp_buf_fmt(&out,"%u",cached->pad);else lp_buf_cstr(&out,"null");
    lp_buf_fmt(&out,",\"storage\":\"%s\",\"entity_facets\":",PQntuples(entity_row)?"database":codepoint>=0?"tier0-cache":cached?"highway-cache":text_input?"computed":"unresolved");
    if(PQntuples(entity_row))api_emit_mask_values(&out,PQgetvalue(entity_row,0,1),PQgetlength(entity_row,0,1));else lp_buf_cstr(&out,"[]");
    lp_buf_fmt(&out,",\"discovery\":{\"schema\":\"laplace-discovery/v1\",\"query_kind\":\"%s\",\"root_present\":%s,\"members_complete\":%s,\"scope\":\"returned-read\",\"matches\":[",
            text_input ? "text" : "id", strcmp(content_storage(&trunk.id,recorded),"unresolved") ? "true" : "false", total_parts==np ? "true" : "false");
    int discovered=0;
    emit_discovery_match(&out,&trunk.id,recorded>=0?recorded:trunk.tier,recorded,"exact",NULL,0,&discovered);
    for(int i=0;i<ndown;i++){
        if(!memcmp(&down[i].id,&trunk.id,sizeof(lp_id)))continue;
        emit_discovery_match(&out,&down[i].id,down[i].tier,down[i].stored_tier,"member",&trunk.id,i,&discovered);
    }
    lp_buf_cstr(&out,"]}");
    if(api_jbool(body,"display",0)){
        /* Native's selected-prefix reader shares a batched frontier. Labels are
         * a display projection, never an alternate browser-side decomposer. */
        lp_idmap *names=lp_idmap_new();lp_idmap_put(names,&trunk.id,NULL);
        for(int i=0;i<natt;i++)lp_idmap_put(names,&att[i].trunk,NULL);
        for(int i=0;i<ndown;i++)lp_idmap_put(names,&down[i].id,NULL);
        uint8_t *claim_wanted = calloc((size_t)(nh ? nh : 1), 1);
        for(int k=0;k<ncret;k++) claim_wanted[order[k].idx]=1;
        for(int i=0;i<nh;i++){
            int wanted=h[i].claim?claim_wanted[i]:1;
            if(!wanted)continue;
            lp_idmap_put(names,&h[i].entity,NULL);
            size_t count=lp_path_ids(h[i].path,(size_t)h[i].path_len,NULL,0);
            lp_id *ids=malloc((count?count:1)*sizeof *ids);
            lp_path_ids(h[i].path,(size_t)h[i].path_len,ids,count);
            for(size_t k=0;k<count;k++)lp_idmap_put(names,ids+k,NULL);
            free(ids);
        }
        size_t count=lp_idmap_count(names);
        const lp_id *ids=lp_idmap_keys(names);Reader *rd=reader_new(pg);
        reader_prefetch(rd,ids,count,240);
        if(PQntuples(self)>0){
            lp_vertex first[2];size_t nv=lp_path_vertices((const uint8_t *)PQgetvalue(self,0,0),(size_t)PQgetlength(self,0,0),first,2);
            if(nv>=2 && first[0].said==LP_SAID_METADATA){
                char *file=api_cw_file_name(rd,&trunk.id);char *title=*file?strdup(file):reader_text(rd,&first[0].id,160);
                char metadata[33],content[33];api_hex_id(&first[0].id,metadata);api_hex_id(&first[1].id,content);
                lp_buf_fmt(&out,",\"display\":{\"trunk_kind\":\"%s\",\"metadata\":\"%s\",\"content\":\"%s\",\"title\":",*file?"file":"source",metadata,content);
                lp_json_str(&out,title,strlen(title));lp_buf_byte(&out,'}');free(file);free(title);
            }
        }
        lp_buf_cstr(&out,",\"labels\":[");
        for(size_t i=0;i<count;i++){
            char hex[33];api_hex_id(ids+i,hex);char *value=reader_text(rd,ids+i,240);
            lp_buf_fmt(&out,"%s{\"id\":\"%s\",\"text\":",i?",":"",hex);
            lp_json_str(&out,value,strlen(value));lp_buf_byte(&out,'}');free(value);
        }
        lp_buf_fmt(&out,"],\"labels_complete\":%s","true");
        reader_free(rd);lp_idmap_free(names);free(claim_wanted);
    }
    lp_buf_byte(&out,'}');
    PQclear(self);
    PQclear(entity_row);
    free(att);
    free(cids);
    free(order);
    holds_free(h, nh);
    lp_free(parts);
    downs_free(down, ndown);
    api_reply_buf(c, 200, &out);
}
void on_forward(int c, const char *body) {
    const char *text = api_input_text(body,"input");
    if (!text) {
        api_http(c, 400, "{\"error\":\"input\"}");
        return;
    }
    lp_ref trunk;
    size_t np = 0;
    lp_ref *parts = all_parts(text, &trunk, &np);
    if (!parts) {
        api_http(c, 500, "{\"error\":\"tier0\"}");
        return;
    }
    PGconn *pg = api_db();
    if (!pg) {
        lp_free(parts);
        api_reply_error(c, 503, "database", api_db_error());
        return;
    }
    lp_id *pids = lp_alloc(sizeof *pids * np);
    for (size_t i = 0; i < np; i++) pids[i] = parts[i].id;
    Args a = { 0 };
    arg_ids(&a, pids, np);
    lp_free(parts);
    arg_i64(&a, -1); /* This endpoint promises all contiguous segments and continuations. */
    char id[33], err[512];
    api_hex_id(&trunk.id, id);
    uint64_t t0 = os_monotonic_ns();
    PGresult *r = lpm_read_try(pg, LP_SQL_FORWARD, &a, err, sizeof err);
    lp_free(pids);
    args_free(&a);
    if (!r) {
        api_reply_error(c, 500, "forward", err);
        return;
    }
    double ms = (double)(os_monotonic_ns() - t0) / 1e6;
    lp_buf out = { 0 };
    lp_buf_fmt(&out, "{\"id\":\"%s\",\"ms\":%.3f,\"forward\":[", id, ms);
    int nrows = PQntuples(r);
    for (int row = 0; row < nrows; row++) {
        char next_json[40];
        if (PQgetisnull(r, row, 4)) strcpy(next_json, "null");
        else {
            char hex[33];
            api_hex_id(col_id(r, row, 4), hex);
            snprintf(next_json, sizeof next_json, "\"%s\"", hex);
        }
        lp_buf_fmt(&out,
                    "%s{\"i\":%d,\"j\":%d,\"paths\":%" PRId64 ",\"runs\":%" PRId64 ",\"next\":%s,\"times\":%" PRId64 "}",
                    row ? "," : "", col_i32(r, row, 0), col_i32(r, row, 1),
                    col_i64(r, row, 2), col_i64(r, row, 3), next_json, col_i64(r, row, 5));
    }
    lp_buf_cstr(&out, "]}");
    PQclear(r);
    api_reply_buf(c, 200, &out);
}

static double *shape_coords(PGconn *pg, const lp_ref *parts, size_t n) {
    double *coords = lp_alloc(n * 4 * sizeof *coords);
    lp_id *ids = lp_alloc(n * sizeof *ids);
    uint8_t *has = lp_zalloc(n);
    for (size_t i = 0; i < n; i++) ids[i] = parts[i].id;
    coords_of(pg, ids, (int)n, coords, has);
    for (size_t i = 0; i < n; i++)
        if (!has[i]) lp_coord_xyzm(&parts[i].c, coords + 4*i);
    lp_free(ids);
    lp_free(has);
    return coords;
}

void on_shape(int c, const char *body) {
    const char *a = api_input_text(body, "input"), *b = api_input_text(body, "other");
    if (!a || !b) { api_reply_error(c, 400, "input and other", NULL); return; }
    PGconn *pg = api_db();
    if (!pg) { api_reply_error(c, 503, "database", api_db_error()); return; }
    lp_ref ta, tb;
    size_t na = 0, nb = 0;
    lp_ref *pa = all_parts(a, &ta, &na), *pb = all_parts(b, &tb, &nb);
    if (!pa || !pb || na > INT_MAX || nb > INT_MAX) {
        lp_free(pa); lp_free(pb);
        api_reply_error(c, 500, "shape decomposition or coordinate ordinal overflow", NULL);
        return;
    }
    char ida[33], idb[33];
    api_hex_id(&ta.id, ida);
    api_hex_id(&tb.id, idb);
    uint64_t t0 = os_monotonic_ns();
    double *ca = shape_coords(pg, pa, na), *cb = shape_coords(pg, pb, nb);
    double dist = lp_frechet4(ca, na, cb, nb);
    lp_free(pa); lp_free(pb); lp_free(ca); lp_free(cb);
    double ms = (double)(os_monotonic_ns() - t0) / 1e6;
    char dstr[64], out[512];
    if (isfinite(dist)) snprintf(dstr, sizeof dstr, "%.17g", dist);
    else strcpy(dstr, "null");
    snprintf(out, sizeof out,
             "{\"id\":\"%s\",\"other\":\"%s\",\"frechet\":%s,\"ms\":%.3f}",
             ida, idb, dstr, ms);
    api_http(c, 200, out);
}

