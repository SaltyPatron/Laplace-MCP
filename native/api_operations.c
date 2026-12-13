/* Discovery and dispatch share this query, on the request's read-only snapshot.
 * Only the installed extension supplies identifiers. No client SQL, role,
 * connection string, type name, function name or search path enters a statement. */
#include "api_internal.h"

static const char CATALOG[] =
    "SELECT p.oid::regprocedure::text, p.pronargs, "
    "json_build_object('signature',p.oid::regprocedure::text,'name',p.proname,"
    "'parameters',pg_get_function_arguments(p.oid),'arity',p.pronargs,"
    "'returns',pg_get_function_result(p.oid),'description',obj_description(p.oid,'pg_proc'))::text,"
    "format('%I.%I',n.nspname,p.proname),"
    "(SELECT string_agg(format('a%s %I.%I',k,s.nspname,t.typname),',' ORDER BY k)"
    " FROM unnest(p.proargtypes) WITH ORDINALITY AS arg(id,k)"
    " JOIN pg_type t ON t.oid=arg.id JOIN pg_namespace s ON s.oid=t.typnamespace),"
    /* PostGIS implicitly converts geometry to GeoJSON, losing M. Preserve the
     * packed carrier and all four coordinate axes as PostGIS hex EWKB. */
    "COALESCE((SELECT string_agg(format('r.%I%s AS %I',p.proargnames[k],"
    " CASE WHEN t.typname IN ('geometry','_geometry') THEN '::text' ELSE '' END,"
    " p.proargnames[k]),',' ORDER BY k)"
    " FROM unnest(p.proallargtypes) WITH ORDINALITY AS a(id,k) JOIN pg_type t ON t.oid=a.id"
    " WHERE p.proargmodes[k] IN ('o','b','t')),"
    " CASE WHEN result.typname IN ('geometry','_geometry') THEN 'r.r::text AS value'"
    " WHEN p.proargmodes IS NULL THEN 'r.r AS value' ELSE 'r.*' END)"
    " FROM pg_proc p JOIN pg_type result ON result.oid=p.prorettype"
    " JOIN pg_namespace n ON n.oid=p.pronamespace"
    " JOIN pg_depend d ON d.classid='pg_proc'::regclass AND d.objid=p.oid AND d.deptype='e'"
    " JOIN pg_extension e ON e.oid=d.refobjid AND d.refclassid='pg_extension'::regclass"
    " WHERE e.extname='laplace' AND p.pronamespace=e.extnamespace AND left(p.proname,8)='laplace_'"
    " AND p.prokind='f' AND p.provolatile IN ('s','i') AND NOT p.prosecdef"
    " AND has_function_privilege(p.oid,'EXECUTE') AND has_schema_privilege(n.oid,'USAGE')"
    " AND NOT EXISTS (SELECT FROM unnest(p.proargtypes) a(id) JOIN pg_type t ON t.oid=a.id"
    " WHERE t.typname NOT IN ('bool','text','int2','int4','int8','float8','bytea','blake3','geometry',"
    " '_bool','_text','_int2','_int4','_int8','_float8','_bytea','_blake3','_geometry'))"
    " AND ($1::text IS NULL OR p.oid::regprocedure::text=$1)"
    " AND ($2::text IS NULL OR strpos(p.proname,lower($2))>0)"
    " ORDER BY p.proname COLLATE \"C\",p.oid::regprocedure::text COLLATE \"C\"";

static void db_failure(int c, PGresult *r) {
    const char *state = r ? PQresultErrorField(r, PG_DIAG_SQLSTATE) : NULL;
    /* Returning arbitrary PostgreSQL detail could echo private argument data. */
    api_reply_error(c, state && !strncmp(state, "22", 2) ? 400 : 500,
                    "installed operation failed", state);
}

/* Convert the positional JSON values in one typed record, so arrays and nulls
 * pass through PostgreSQL's type input functions. Never reparse SQL literals. */
static void invoke(int c, PGconn *pg, PGresult *catalog, lp_json *doc, uint32_t args, int64_t max_rows) {
    int count = atoi(PQgetvalue(catalog, 0, 1));
    if ((int)lp_json_count(doc, args) != count) {
        api_reply_error(c, 400, "supply every input in signature order", PQgetvalue(catalog, 0, 0));
        return;
    }
    lp_buf sql = {0}, input = {0}, out = {0};
    lp_buf_fmt(&sql, "SELECT row_to_json(v) FROM (SELECT %s FROM ", PQgetvalue(catalog, 0, 5));
    if (count) lp_buf_fmt(&sql, "pg_catalog.jsonb_to_record($1::jsonb) AS x(%s), LATERAL ", PQgetvalue(catalog, 0, 4));
    lp_buf_fmt(&sql, "%s(", PQgetvalue(catalog, 0, 3));
    lp_buf_byte(&input, '{');
    for (int i = 0; i < count; ++i) {
        size_t n = 0;
        const char *raw = lp_json_text(doc, lp_json_item(doc, args, i), &n);
        lp_buf_fmt(&input, "%s\"a%d\":", i ? "," : "", i + 1);
        lp_buf_put(&input, raw, n);
        lp_buf_fmt(&sql, "%sx.a%d", i ? "," : "", i + 1);
    }
    lp_buf_cstr(&sql, ") AS r) AS v");
    /* This bounds only an explicitly requested response, never the evidence
     * the operator can consider. Fetch the extra row to report incompleteness. */
    if (max_rows) lp_buf_fmt(&sql, " LIMIT %" PRId64, max_rows + 1);
    lp_buf_byte(&sql, 0);
    lp_buf_byte(&input, '}');
    lp_buf_byte(&input, 0);
    const char *values[] = { (char *)input.b };
    PGresult *r = PQexecParams(pg, (char *)sql.b, count ? 1 : 0, NULL, values, NULL, NULL, 0);
    lp_buf_free(&input);
    lp_buf_free(&sql);
    if (!r || PQresultStatus(r) != PGRES_TUPLES_OK) {
        db_failure(c, r);
    } else {
        int rows = PQntuples(r);
        bool truncated = max_rows && rows > max_rows;
        if (truncated) --rows;
        lp_buf_cstr(&out, "{\"signature\":");
        lp_json_cstr(&out, PQgetvalue(catalog, 0, 0));
        lp_buf_fmt(&out, ",\"row_count\":%d,\"truncated\":%s,\"rows\":[", rows, truncated ? "true" : "false");
        for (int i = 0; i < rows; ++i) {
            if (i) lp_buf_byte(&out, ',');
            lp_buf_cstr(&out, PQgetvalue(r, i, 0));
        }
        lp_buf_cstr(&out, "]}");
        api_reply_buf(c, 200, &out);
    }
    PQclear(r);
}

static void operations(int c, const char *body, bool call) {
    lp_json *doc = lp_json_parse(body, strlen(body));
    if (!doc || lp_json_kind(doc, 0) != LP_JSON_OBJECT) {
        api_reply_error(c, 400, "expected operation arguments", NULL);
        if (doc) lp_json_free(doc);
        return;
    }
    const char *key = call ? "signature" : "filter";
    uint32_t selector = lp_json_get(doc, 0, key);
    size_t len = 0;
    const char *name = lp_json_string(doc, selector, &len);
    uint32_t args = lp_json_get(doc, 0, "args");
    int64_t max_rows = 0;
    const char *op = lp_json_get_str(doc, 0, "op", NULL);
    bool ok = (selector == LP_JSON_NONE && !call) || (name && strlen(name) == len && (!call || len));
    for (uint32_t i = 0; ok && i < lp_json_count(doc, 0); ++i) {
        const char *field = lp_json_key(doc, 0, i);
        ok = lp_json_get(doc, 0, field) == lp_json_item(doc, 0, i) &&
            (!strcmp(field, key) || (call && (!strcmp(field, "args") || !strcmp(field, "max_rows"))) ||
             (!strcmp(field, "op") && op && !strcmp(call ? "op" : "api", op)));
    }
    if (call) ok = ok && lp_json_kind(doc, args) == LP_JSON_ARRAY &&
        (lp_json_get(doc, 0, "max_rows") == LP_JSON_NONE ||
         (lp_json_get_i64(doc, 0, "max_rows", &max_rows) && max_rows > 0 && max_rows < INT64_MAX));
    if (!ok) {
        api_reply_error(c, 400, "invalid or duplicate operation arguments", NULL);
        lp_json_free(doc);
        return;
    }
    PGconn *pg = api_cc_db(c);
    if (pg) {
        const char *values[] = {call ? name : NULL, call ? NULL : name};
        PGresult *r = PQexecParams(pg, CATALOG, 2, NULL, values, NULL, NULL, 0);
        if (!r || PQresultStatus(r) != PGRES_TUPLES_OK) db_failure(c, r);
        else if (call) {
            if (PQntuples(r) == 1) invoke(c, pg, r, doc, args, max_rows);
            else api_reply_error(c, 400, "unknown or unavailable read signature", NULL);
        } else {
            lp_buf out = {0};
            lp_buf_fmt(&out, "{\"read_only\":true,\"count\":%d,\"operations\":[", PQntuples(r));
            for (int i = 0; i < PQntuples(r); ++i) {
                if (i) lp_buf_byte(&out, ',');
                lp_buf_cstr(&out, PQgetvalue(r, i, 2));
            }
            lp_buf_cstr(&out, "]}");
            api_reply_buf(c, 200, &out);
        }
        PQclear(r);
    }
    lp_json_free(doc);
}

void on_api(int c, const char *body) { operations(c, body, false); }
void on_op(int c, const char *body) { operations(c, body, true); }
