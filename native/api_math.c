/* Thin native MCP/HTTP handlers for the math perfcache (tier0.math) and pure-substrate
 * formal proof-state trajectory search (LpTrajField). Zero duplicated math/search logic. */
#include "api_internal.h"
#include "math_cache.h"
#include "proof_search.h"
#include <stdlib.h>
#include <string.h>

void on_math_lookup(int c, const char *body) {
    char token[512] = "";
    if (!api_jstr(body, "token", token, sizeof token) || !token[0]) {
        api_reply_error(c, 400, "token is required", NULL);
        return;
    }
    if (!TX) {
        api_reply_error(c, 503, "tier0 text context unavailable", NULL);
        return;
    }
    lp_ref r = lp_text_decompose(TX, (const uint8_t *)token, strlen(token), NULL, NULL);
    const lp_perfcache *mc = math_cache_map();
    const lp_section *sec = NULL;
    const lp_tier0_record *rec = mc ? math_cache_find(&r.id, &sec) : NULL;

    char hex[33];
    api_hex_id(&r.id, hex);
    lp_buf o = { 0 };
    lp_buf_cstr(&o, "{\"token\":"); lp_json_cstr(&o, token);
    lp_buf_cstr(&o, ",\"id\":\""); lp_buf_put(&o, hex, 32); lp_buf_byte(&o, '"');
    lp_buf_fmt(&o, ",\"tier\":%u,\"hilbert\":%lld,\"coord\":", (unsigned)r.tier, (long long)lp_hilbert4(&r.c));
    api_coord_json(&r, &o);
    lp_buf_fmt(&o, ",\"cache_loaded\":%s,\"hit\":%s,\"section\":",
               mc ? "true" : "false", rec ? "true" : "false");
    if (sec && sec->name[0]) lp_json_cstr(&o, sec->name);
    else lp_buf_cstr(&o, "null");

    lp_buf_cstr(&o, ",\"crosswalks\":{");
    int first = 1;
    lp_id mapped;
    char mh[33];
    if (mc && math_cache_latex_to_unicode(&r.id, &mapped)) {
        api_hex_id(&mapped, mh);
        lp_buf_fmt(&o, "%s\"unicode\":\"%s\"", first ? "" : ",", mh);
        first = 0;
    }
    if (mc && math_cache_unicode_to_latex(&r.id, &mapped)) {
        api_hex_id(&mapped, mh);
        lp_buf_fmt(&o, "%s\"latex\":\"%s\"", first ? "" : ",", mh);
        first = 0;
    }
    if (mc && math_cache_notation_to_openmath(&r.id, &mapped)) {
        api_hex_id(&mapped, mh);
        lp_buf_fmt(&o, "%s\"openmath\":\"%s\"", first ? "" : ",", mh);
        first = 0;
    }
    if (mc && math_cache_openmath_to_notation(&r.id, &mapped)) {
        api_hex_id(&mapped, mh);
        lp_buf_fmt(&o, "%s\"notation\":\"%s\"", first ? "" : ",", mh);
        first = 0;
    }
    if (mc && math_cache_symbol_class(&r.id, &mapped)) {
        api_hex_id(&mapped, mh);
        lp_buf_fmt(&o, "%s\"math_class\":\"%s\"", first ? "" : ",", mh);
        first = 0;
    }
    lp_buf_cstr(&o, "}}");
    api_reply_buf(c, 200, &o);
}

void on_proof_search(int c, const char *body) {
    if (!body || !body[0]) {
        api_reply_error(c, 400, "JSON body is required", NULL);
        return;
    }
    lp_json *doc = lp_json_parse_prefix(body, strlen(body), NULL);
    if (!doc || lp_json_kind(doc, LP_JSON_ROOT) != LP_JSON_OBJECT) {
        if (doc) lp_json_free(doc);
        api_reply_error(c, 400, "invalid JSON object", NULL);
        return;
    }

    size_t goal_len = 0;
    const char *goal = lp_json_get_str(doc, LP_JSON_ROOT, "goal", &goal_len);
    if (!goal || !goal_len || memchr(goal, 0, goal_len)) {
        lp_json_free(doc);
        api_reply_error(c, 400, "goal must be a nonempty string without NUL", NULL);
        return;
    }

    int limit = 8;
    uint32_t lim_node = lp_json_get(doc, LP_JSON_ROOT, "limit");
    if (lim_node != LP_JSON_NONE) {
        int64_t lv = 0;
        if (!lp_json_get_i64(doc, LP_JSON_ROOT, "limit", &lv) || lv < 1 || lv > LP_PROOF_MAX_HITS) {
            lp_json_free(doc);
            api_reply_error(c, 400, "limit must be an integer in 1..24", NULL);
            return;
        }
        limit = (int)lv;
    }

    lp_id wits[LPM_PROOF_MAX_WITNESSES];
    int nwits = 0, scoped = 0;
    uint32_t w_node = lp_json_get(doc, LP_JSON_ROOT, "witnesses");
    if (w_node != LP_JSON_NONE) {
        if (lp_json_kind(doc, w_node) != LP_JSON_ARRAY) {
            lp_json_free(doc);
            api_reply_error(c, 400, "witnesses must be an array of 32-hex IDs", NULL);
            return;
        }
        scoped = 1;
        size_t wn = lp_json_count(doc, w_node);
        if (wn > LPM_PROOF_MAX_WITNESSES) {
            lp_json_free(doc);
            api_reply_error(c, 400, "witnesses may contain at most "
                            LPM_STRINGIFY(LPM_PROOF_MAX_WITNESSES) " IDs", NULL);
            return;
        }
        for (size_t i = 0; i < wn; i++) {
            uint32_t el = lp_json_item(doc, w_node, (uint32_t)i);
            size_t slen = 0;
            const char *s = lp_json_string(doc, el, &slen);
            if (!s || slen != 32 || !lp_id_unhex(s, &wits[nwits])) {
                lp_json_free(doc);
                api_reply_error(c, 400, "invalid witness ID in witnesses array", NULL);
                return;
            }
            nwits++;
        }
    }
    PGconn *pg = api_db();
    if (!pg) {
        lp_json_free(doc);
        api_reply_error(c, 503, "database", api_db_error());
        return;
    }

    LpProofResult res;
    int rc = lp_proof_search(pg, goal, wits, nwits, scoped, limit, &res);
    lp_json_free(doc);
    if (rc != 0) {
        api_reply_error(c, rc == 2 ? 400 : 503, rc == 2 ? res.reason : "proof search unavailable", NULL);
        return;
    }

    lp_buf o = { 0 };
    lp_proof_result_json(&res, &o);
    api_reply_buf(c, 200, &o);
}
