#define _GNU_SOURCE
#include "api_internal.h"

/* ---- ingest_status (Laplace-MCP#28): what the database holds and how current it is, read only.
 * Reads live registered witnesses from the substrate, active sessions from pg_stat_activity,
 * and durable run history from the configured application journal database (app.ingest_runs) —
 * never scraping scattered filesystem log directories. */
static int append_sources(int c, PGconn *pg, lp_buf *out, const char *want, int details) {
    char err[512];
    PGresult *r = lpm_read_try(pg, LP_SQL_WITNESSES_NAMED, NULL, err, sizeof err);
    if (!r) {
        api_reply_error(c, 500, "witness", err);
        return 0;
    }
    lp_buf_cstr(out, "{\"database\":");
    lp_json_str(out, PQdb(pg), strlen(PQdb(pg)));
    lp_buf_cstr(out, ",\"sources\":[");
    int shown = 0;
    for (int i = 0; i < PQntuples(r); i++) {
        const char *name = col_str(r, i, 4);
        if (want && *want && strcmp(want, name)) continue;
        char hex[33];
        api_hex_id(col_id(r, i, 0), hex);
        double trust;
        uint64_t tb = lp_be(PQgetvalue(r, i, 1), 8);
        memcpy(&trust, &tb, sizeof trust);
        lp_buf_fmt(out, "%s{\"id\":\"%s\",\"name\":", shown++ ? "," : "", hex);
        lp_json_str(out, name, (size_t)PQgetlength(r, i, 4));
        lp_buf_fmt(out, ",\"trust\":%.17g", trust);
        if (details) {
            int64_t parts = col_i64(r, i, 5);
            lp_buf_fmt(out, ",\"parts\":%" PRId64 ",\"readings\":%" PRId64,
                       parts > 0 ? parts - 1 : 0, col_i64(r, i, 6));
        }
        lp_buf_byte(out, '}');
    }
    PQclear(r);
    return 1;
}

static void append_journal_runs(PGconn *substrate_pg, lp_buf *out, const char *want) {
    char err[512] = "", gen[64] = "";
    int configured = 0;
    PGconn *jpg = db_connect_journal(db_noted(), 0, &configured, err, sizeof err);
    if (!jpg) {
        if (!configured) {
            lp_buf_cstr(out, "{\"configured\":false,\"runs\":[]}");
        } else {
            lp_buf_cstr(out, "{\"configured\":true,\"error\":");
            lp_json_str(out, err, strlen(err));
            lp_buf_cstr(out, ",\"runs\":[]}");
        }
        return;
    }
    PGresult *gr = lpm_read_try(substrate_pg, LP_SQL_INGEST_GENERATION, NULL, err, sizeof err);
    if (gr && PQntuples(gr) == 1 && !PQgetisnull(gr, 0, 0) && (size_t)PQgetlength(gr, 0, 0) < sizeof gen)
        memcpy(gen, col_str(gr, 0, 0), (size_t)PQgetlength(gr, 0, 0));
    PQclear(gr);

    Args a = {0};
    if (*gen) arg_text(&a, gen); else arg_slot(&a, SQL_TEXT);
    if (want && *want) arg_text(&a, want); else arg_slot(&a, SQL_TEXT);
    PGresult *r = lpm_read_try(jpg, LP_SQL_MCP_JOURNAL_RUNS, &a, err, sizeof err);
    args_free(&a);
    if (!r) {
        lp_buf_cstr(out, "{\"configured\":true,\"error\":");
        lp_json_str(out, err, strlen(err));
        lp_buf_cstr(out, ",\"runs\":[]}");
        PQfinish(jpg);
        return;
    }
    lp_buf_cstr(out, "{\"configured\":true,\"runs\":[");
    for (int i = 0; i < PQntuples(r); i++) {
        lp_buf_fmt(out, "%s{\"run_id\":", i ? "," : "");
        lp_json_str(out, col_str(r, i, 0), (size_t)PQgetlength(r, i, 0));
        if (PQgetlength(r, i, 1) > 0) {
            lp_buf_cstr(out, ",\"parent_run_id\":");
            lp_json_str(out, col_str(r, i, 1), (size_t)PQgetlength(r, i, 1));
        }
        lp_buf_cstr(out, ",\"run_kind\":");
        lp_json_str(out, col_str(r, i, 2), (size_t)PQgetlength(r, i, 2));
        lp_buf_cstr(out, ",\"source\":");
        lp_json_str(out, col_str(r, i, 3), (size_t)PQgetlength(r, i, 3));
        if (PQgetlength(r, i, 4) > 0) {
            lp_buf_cstr(out, ",\"source_id\":");
            lp_json_str(out, col_str(r, i, 4), (size_t)PQgetlength(r, i, 4));
        }
        lp_buf_cstr(out, ",\"status\":");
        lp_json_str(out, col_str(r, i, 5), (size_t)PQgetlength(r, i, 5));
        lp_buf_cstr(out, ",\"phase\":");
        lp_json_str(out, col_str(r, i, 6), (size_t)PQgetlength(r, i, 6));
        lp_buf_cstr(out, ",\"started_at\":");
        lp_json_str(out, col_str(r, i, 7), (size_t)PQgetlength(r, i, 7));
        if (PQgetlength(r, i, 8) > 0) {
            lp_buf_cstr(out, ",\"ended_at\":");
            lp_json_str(out, col_str(r, i, 8), (size_t)PQgetlength(r, i, 8));
        }
        lp_buf_fmt(out, ",\"files_done\":%" PRId64 ",\"files_total\":%" PRId64
                        ",\"bytes_done\":%" PRId64 ",\"bytes_total\":%" PRId64
                        ",\"entities\":%" PRId64 ",\"physicalities\":%" PRId64
                        ",\"attestations\":%" PRId64 ",\"elapsed_ms\":%" PRId64,
                   col_i64(r, i, 9), col_i64(r, i, 10),
                   col_i64(r, i, 11), col_i64(r, i, 12),
                   col_i64(r, i, 13), col_i64(r, i, 14),
                   col_i64(r, i, 15), col_i64(r, i, 16));
        int64_t dec_ms = col_i64(r, i, 17), copy_ms = col_i64(r, i, 18);
        if (dec_ms >= 0) lp_buf_fmt(out, ",\"decompose_ms\":%" PRId64, dec_ms);
        if (copy_ms >= 0) lp_buf_fmt(out, ",\"copy_ms\":%" PRId64, copy_ms);
        if (PQgetlength(r, i, 19) > 0) {
            lp_buf_cstr(out, ",\"error\":");
            lp_json_str(out, col_str(r, i, 19), (size_t)PQgetlength(r, i, 19));
        }
        lp_buf_byte(out, '}');
    }
    lp_buf_cstr(out, "]}");
    PQclear(r);
    PQfinish(jpg);
}

void on_ingest_status(int c, const char *body) {
    PGconn *pg = api_cc_db(c);
    if (!pg) return;
    size_t size = body ? strlen(body) + 1 : 1;
    char *want = calloc(size, 1);
    if (!want) { api_reply_error(c, 500, "out of memory", NULL); return; }
    if (body && api_jvalue(body, "source") && !api_jstr(body, "source", want, size)) {
        free(want);
        api_reply_error(c, 400, "source must be a string", NULL);
        return;
    }
    uint64_t t0 = os_monotonic_ns();
    lp_buf out = { 0 };
    if (!append_sources(c, pg, &out, want, 1)) { free(want); return; }
    char err[512];
    PGresult *r;
    lp_buf_cstr(&out, "],\"activity\":[");
    r = lpm_read_try(pg, LP_SQL_MCP_ACTIVITY, NULL, err, sizeof err);
    if (r) {
        for (int i = 0; i < PQntuples(r); i++) {
            const char *u = col_str(r, i, 1), *st = col_str(r, i, 2), *q = col_str(r, i, 4);
            lp_buf_fmt(&out, "%s{\"pid\":%d,\"user\":", i ? "," : "", col_i32(r, i, 0));
            lp_json_str(&out, u, strlen(u));
            lp_buf_cstr(&out, ",\"state\":");
            lp_json_str(&out, st, strlen(st));
            lp_buf_fmt(&out, ",\"seconds\":%" PRId64 ",\"query\":", col_i64(r, i, 3));
            lp_json_str(&out, q, strlen(q));
            lp_buf_byte(&out, '}');
        }
        PQclear(r);
    }
    lp_buf_cstr(&out, "],\"journal\":");
    append_journal_runs(pg, &out, want);
    lp_buf_fmt(&out, ",\"ms\":%.3f}", (double)(os_monotonic_ns() - t0) / 1e6);
    free(want);
    api_reply_buf(c, 200, &out);
}

/* Readiness, apart from /health's liveness: the database this process reads answers a trivial query and holds the
 * laplace extension. 503 with the reason when it does not; authenticated like every route but /health. */
void on_ready(int c) {
    uint64_t t0 = os_monotonic_ns();
    PGconn *pg = api_cc_db(c);
    if (!pg) return;
    char err[512];
    PGresult *r = lpm_read_try(pg, LP_SQL_MCP_READY, NULL, err, sizeof err);
    if (!r || PQntuples(r) != 1) {
        const char *msg = r ? PQerrorMessage(pg) : err;
        lp_buf b = { 0 };
        lp_buf_cstr(&b, "{\"ok\":false,\"error\":\"query\",\"detail\":");
        lp_json_str(&b, msg, strlen(msg));
        lp_buf_byte(&b, '}');
        PQclear(r);
        api_reply_buf(c, 503, &b);
        return;
    }
    lp_buf out = { 0 };
    const char *db_name = col_str(r, 0, 0), *ext_ver = col_str(r, 0, 1);
    int ext = *ext_ver != 0;
    lp_buf_fmt(&out, "{\"ok\":%s,\"database\":", ext ? "true" : "false");
    lp_json_str(&out, db_name, strlen(db_name));
    if (ext) {
        lp_buf_cstr(&out, ",\"laplace\":");
        lp_json_str(&out, ext_ver, strlen(ext_ver));
    } else lp_buf_cstr(&out, ",\"error\":\"extension\",\"detail\":\"the database does not hold the laplace extension\"");
    lp_buf_fmt(&out, ",\"ms\":%.3f}", (double)(os_monotonic_ns() - t0) / 1e6);
    PQclear(r);
    api_reply_buf(c, ext ? 200 : 503, &out);
}

/* The sources the database holds: each witness, its name (the first part of its trunk, the record its source file
 * names) and its trust. */
void on_sources(int c, const char *body) {
    (void)body;
    PGconn *pg = api_db();
    if (!pg) { api_http(c, 503, "{\"error\":\"database\"}"); return; }
    lp_buf out = { 0 };
    if (!append_sources(c, pg, &out, NULL, 0)) return;
    lp_buf_cstr(&out, "]}");
    api_reply_buf(c, 200, &out);
}

void on_catalog(int c,const char *body){
    (void)body;PGconn *pg=api_db();if(!pg){api_http(c,503,"{\"error\":\"database\"}");return;}
    char err[512];
    PGresult *r=lpm_read_try(pg,LP_SQL_MCP_CATALOG,NULL,err,sizeof err);
    if(!r||PQntuples(r)!=1){PQclear(r);api_http(c,503,"{\"error\":\"catalog_unavailable\"}");return;}
    char *json=strdup(col_str(r,0,0));PQclear(r);api_http(c,200,json);free(json);
}

/* Discover stored provenance trunks through the native kind bank, regardless
 * of registry membership. This is the library's entry collection, not a
 * fabricated list of sample queries. Cursor order is canonical identity. */
void on_library(int c,const char *body){
    char after[64]="";api_jstr(body,"after",after,sizeof after);
    if(*after&&!api_valid_id(after)){api_http(c,400,"{\"error\":\"after\"}");return;}
    PGconn *pg=api_db();if(!pg){api_http(c,503,"{\"error\":\"database\"}");return;}
    Args args={0};
    if(*after){lp_id cursor={0};lp_id_unhex(after,&cursor);arg_id(&args,&cursor);}else arg_null(&args);
    char err[512];
    PGresult *rows=lpm_read_try(pg,LP_SQL_LIBRARY_PAGE,&args,err,sizeof err);
    args_free(&args);
    if(!rows){api_http(c,503,"{\"error\":\"library_unavailable\"}");return;}
    int count=PQntuples(rows),more=count>64;if(more)count=64;
    Reader *reader=reader_new(pg);lp_vec(lp_id) names={0};
    for(int i=0;i<count;i++){lp_id id;memcpy(&id,PQgetvalue(rows,i,0),16);lp_push(&names,id);}
    reader_prefetch(reader,names.v,names.n,160);
    lp_buf out={0};
    lp_buf_cstr(&out,"{\"database\":");lp_json_str(&out,PQdb(pg),strlen(PQdb(pg)));
    lp_buf_cstr(&out,",\"collection\":\"stored-trunks\",\"scope\":\"native kind=file on physicality\",\"items\":[");
    for(int i=0;i<count;i++){
        lp_id id;memcpy(&id,PQgetvalue(rows,i,0),16);char hex[33];api_hex_id(&id,hex);
        lp_vertex first[2];size_t n=lp_path_vertices((const uint8_t *)PQgetvalue(rows,i,2),(size_t)PQgetlength(rows,i,2),first,2);
        int metadata=n>=2&&first[0].said==LP_SAID_METADATA;
        char *path=metadata?api_cw_file_name(reader,&id):strdup("");char *title=*path?strdup(path):reader_text(reader,metadata?&first[0].id:&id,160);
        lp_buf_fmt(&out,"%s{\"id\":\"%s\",\"tier\":%llu,\"kind\":\"%s\",\"title\":",i?",":"",hex,(unsigned long long)lp_be(PQgetvalue(rows,i,1),2),metadata?(*path?"file":"source"):"trunk");
        lp_json_str(&out,title,strlen(title));lp_buf_cstr(&out,",\"mask\":");
        lp_mask256 mask = col_mask256(rows,i,3);
        api_emit_path_mask(&out,&mask);
        if(metadata){
            char meta[33],content[33];api_hex_id(&first[0].id,meta);api_hex_id(&first[1].id,content);
            lp_buf_fmt(&out,",\"metadata\":\"%s\",\"content\":\"%s\"",meta,content);
            if(!*path){
                lp_id parts[4096];size_t np=reader_parts(reader,&first[1].id,parts,4096);size_t shown=np>4096?4096:np;
                lp_buf_fmt(&out,",\"children_complete\":%s,\"children\":[",np<=4096?"true":"false");
                for(size_t k=0;k<shown;k++){char child[33];api_hex_id(parts+k,child);lp_buf_fmt(&out,"%s\"%s\"",k?",":"",child);}lp_buf_byte(&out,']');
            }
        }
        lp_buf_byte(&out,'}');free(path);free(title);
    }
    lp_buf_fmt(&out,"],\"has_more\":%s,\"next\":",more?"true":"false");
    if(more){char next[33];memcpy(names.v[0].b,PQgetvalue(rows,count-1,0),16);api_hex_id(names.v,next);lp_buf_fmt(&out,"\"%s\"",next);}else lp_buf_cstr(&out,"null");
    lp_buf_byte(&out,'}');PQclear(rows);reader_free(reader);lp_vec_free(&names);api_reply_buf(c,200,&out);
}

/* A bounded structural ancestry read. The graph is containment, not a claim
 * that every structural edge is an assertion. attested() above remains the
 * authority for claim/voice/outcome provenance. Source/file trunks exist as
 * entities paired with physicalities; registry membership only enriches them. */
typedef struct { int tier,expanded,parents,metadata,hub; } AncestryNode;
typedef struct { lp_id parent,child; lp_vertex vertex; size_t ordinal; } AncestryEdge;
void on_provenance(int c,const char *body){
    char value[64];lp_id start;
    if(!api_jstr(body,"id",value,sizeof value)||!api_valid_id(value)){api_http(c,400,"{\"error\":\"id\"}");return;}
    lp_id_unhex(value,&start);
    PGconn *pg=api_db();if(!pg){api_http(c,503,"{\"error\":\"database\"}");return;}
    lp_idmap *nodes=lp_idmap_sized(sizeof(AncestryNode));
    lp_idmap_put(nodes,&start,NULL);((AncestryNode *)lp_idmap_at(nodes,0))->tier=tier_max(pg,&start,1);
    int np=0;Hold *self=paths_of(pg,&start,1,&np);
    if(np){lp_vertex first;size_t nv=lp_path_vertices(self[0].path,(size_t)self[0].path_len,&first,1);((AncestryNode *)lp_idmap_at(nodes,0))->metadata=nv && first.said==LP_SAID_METADATA;}
    holds_free(self,np);
    lp_vec(lp_id) front={0};lp_push(&front,start);lp_vec(AncestryEdge) edges={0};
    int complete=1,levels=0;
    while(front.n && levels<16 && lp_idmap_count(nodes)<512){
        int nh=0;int *hubs=calloc(front.n*2,sizeof(int));
        Hold *holders=holds_capped(pg,front.v,(int)front.n,64,0,3,hubs,&nh);
        for(size_t i=0;i<front.n;i++){
            AncestryNode *node=lp_idmap_at(nodes,(size_t)lp_idmap_find(nodes,front.v+i));
            node->expanded=1;node->hub=hubs[2*i]||hubs[2*i+1];if(node->hub)complete=0;
        }
        lp_vec(lp_id) next={0};lp_idmap *current=lp_idmap_new();
        for(size_t i=0;i<front.n;i++)lp_idmap_put(current,front.v+i,NULL);
        for(int row=0;row<nh;row++){
            Hold *holder=holders+row;size_t nv=lp_path_vertices(holder->path,(size_t)holder->path_len,NULL,0);
            lp_vertex *vertices=malloc((nv?nv:1)*sizeof *vertices);lp_path_vertices(holder->path,(size_t)holder->path_len,vertices,nv);
            bool fresh;size_t at=lp_idmap_put(nodes,&holder->entity,&fresh);
            AncestryNode *parent=lp_idmap_at(nodes,at);parent->tier=holder->tier;parent->metadata|=nv && vertices[0].said==LP_SAID_METADATA;
            if(fresh)lp_push(&next,holder->entity);
            for(size_t i=0;i<nv;i++)if(lp_idmap_find(current,&vertices[i].id)>=0){
                AncestryNode *child=lp_idmap_at(nodes,(size_t)lp_idmap_find(nodes,&vertices[i].id));child->parents=1;
                int duplicate=0;for(size_t k=0;k<edges.n;k++)if(!memcmp(&edges.v[k].parent,&holder->entity,16)&&edges.v[k].ordinal==i){duplicate=1;break;}
                if(!duplicate){AncestryEdge edge={.parent=holder->entity,.child=vertices[i].id,.vertex=vertices[i],.ordinal=i};lp_push(&edges,edge);}
            }
            free(vertices);
            if(lp_idmap_count(nodes)>=512){
                complete=0;
                for(size_t k=0;k<front.n;k++)((AncestryNode *)lp_idmap_at(nodes,(size_t)lp_idmap_find(nodes,front.v+k)))->expanded=0;
                break;
            }
        }
        free(hubs);holds_free(holders,nh);lp_idmap_free(current);lp_vec_free(&front);front.v=next.v;front.n=next.n;front.cap=next.cap;levels++;
    }
    if(front.n)complete=0;
    size_t count=lp_idmap_count(nodes);const lp_id *ids=lp_idmap_keys(nodes);
    Root *roots=calloc(count?count:1,sizeof *roots);for(size_t i=0;i<count;i++)roots[i].id=ids[i];witnesses_known(pg,roots,count);
    Reader *reader=reader_new(pg);reader_prefetch(reader,ids,count,160);
    lp_buf out={0};
    lp_buf_fmt(&out,"{\"id\":\"%s\",\"database\":",value);lp_json_str(&out,PQdb(pg),strlen(PQdb(pg)));
    lp_buf_fmt(&out,",\"complete\":%s,\"levels\":%d,\"limits\":{\"levels\":16,\"nodes\":512,\"holders_per_kind\":64},\"nodes\":[",complete?"true":"false",levels);
    for(size_t i=0;i<count;i++){
        AncestryNode *node=lp_idmap_at(nodes,i);char hex[33];api_hex_id(ids+i,hex);
        lp_id first[2];size_t n=node->metadata?reader_parts(reader,ids+i,first,2):0;
        char *file=node->metadata?api_cw_file_name(reader,ids+i):strdup("");
        char *label=*file?strdup(file):reader_text(reader,n?first:ids+i,160);
        lp_buf_fmt(&out,"%s{\"id\":\"%s\",\"tier\":%d,\"metadata_trunk\":%s,\"trunk_kind\":\"%s\",\"root\":%s,\"expanded\":%s,\"truncated\":%s,\"registered\":%s,\"trust\":%.6g,\"label\":",i?",":"",hex,node->tier,node->metadata?"true":"false",node->metadata?(*file?"file":"source"):"",node->expanded&&!node->parents&&!node->hub?"true":"false",node->expanded?"true":"false",node->hub?"true":"false",roots[i].witness?"true":"false",roots[i].trust);
        lp_json_str(&out,label,strlen(label));lp_buf_byte(&out,'}');free(label);
        free(file);
    }
    lp_buf_cstr(&out,"],\"edges\":[");
    for(size_t i=0;i<edges.n;i++){
        AncestryEdge *edge=edges.v+i;char parent[33],child[33];api_hex_id(&edge->parent,parent);api_hex_id(&edge->child,child);
        lp_buf_fmt(&out,"%s{\"parent\":\"%s\",\"child\":\"%s\",\"ordinal\":%zu,\"position\":%u,\"said\":%u,\"run\":%u,\"outcome\":%u}",i?",":"",parent,child,edge->ordinal,edge->vertex.position,edge->vertex.said,edge->vertex.run,edge->vertex.outcome);
    }
    lp_buf_cstr(&out,"]}");reader_free(reader);free(roots);lp_idmap_free(nodes);lp_vec_free(&front);lp_vec_free(&edges);
    api_reply_buf(c,200,&out);
}

