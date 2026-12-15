#include "lpm.h"
#include "api.h"
#include "lpm_config.h"
#include "laplace/os.h"
#include "db_bridge.h"

#include "laplace/laplace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static void hex(const uint8_t b[16], char out[33]) {
    static const char H[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i * 2] = H[b[i] >> 4];
        out[i * 2 + 1] = H[b[i] & 15];
    }
    out[32] = 0;
}

static int fail(const char *m) {
    fprintf(stderr, "fail: %s\n", m);
    return 1;
}

static int cmd_check(void) {
    Lpm *ix = lpm_new(NULL);
    if (!ix) return fail("tier 0 did not map");
    LpmRec rec;
    int same = lpm_identify(ix, "Holmes", 6, &rec);
    char id[33];
    hex(rec.id, id);
    if (strcmp(id, "5b7e40e9a23ae55eaccd45646934977d")) {
        fprintf(stderr, "fail: Holmes id is %s\n", id);
        return 1;
    }
    if (same != 0) return fail("text decomposition and codepoint composition disagree on Holmes");
    lp_coord c;
    memcpy(c.m, rec.m, sizeof c.m);
    if (!lp_coord_inside(&c)) return fail("Holmes is outside the wall");

    LpmRec a;
    lpm_identify(ix, "A", 1, &a);
    hex(a.id, id);
    if (strcmp(id, "32684bfa28c0c84d6f210511aace0efc")) {
        fprintf(stderr, "fail: A id is %s\n", id);
        return 1;
    }

    lpm_free(ix);
    printf("check ok  Holmes=%s  inside the wall  A=%s\n", "5b7e40e9a23ae55eaccd45646934977d", "32684bfa28c0c84d6f210511aace0efc");
    return 0;
}

static int cmd_id(int argc, char **argv) {
    if (argc < 1) return fail("usage: lpm id STRING");
    Lpm *ix = lpm_new(NULL);
    if (!ix) return fail("tier 0 did not map");
    LpmRec rec;
    int same = lpm_identify(ix, argv[0], strlen(argv[0]), &rec);
    char id[33];
    hex(rec.id, id);
    lp_coord c;
    memcpy(c.m, rec.m, sizeof c.m);
    printf("id        %s\n", id);
    printf("tier      %u\n", rec.tier);
    printf("hilbert   %llu\n", (unsigned long long)rec.hilbert);
    printf("m         %lld %lld %lld %lld\n",
           (long long)rec.m[0], (long long)rec.m[1], (long long)rec.m[2], (long long)rec.m[3]);
    printf("inside    %s\n", lp_coord_inside(&c) ? "yes" : "no");
    printf("flat      %s\n", same == 0 ? "same composition" : same == 1 ? "hierarchical trunk" : "not utf-8");
    lpm_free(ix);
    return 0;
}

static int cmd_serve(int argc, char **argv) {
    /* serve [--host HOST] [--port PORT] [--token-file FILE] [HOST [PORT]] */
    const os_config_t *cfg = os_config();
    const char *host = cfg->mcp_host[0] ? cfg->mcp_host : LPM_HOST_DEFAULT;
    int port = cfg->mcp_port > 0 ? cfg->mcp_port : LPM_PORT_DEFAULT;
    const char *token_file = cfg->mcp_token_explicit && cfg->mcp_token_file[0] ? cfg->mcp_token_file : NULL;
    int pos = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) { host = argv[++i]; }
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) { port = atoi(argv[++i]); }
        else if (!strcmp(argv[i], "--token-file") && i + 1 < argc) { token_file = argv[++i]; }
        else if (pos == 0) { host = argv[i]; pos++; }
        else if (pos == 1) { port = atoi(argv[i]); pos++; }
    }
    return api_serve_with_token(host, port, token_file);
}

int main(int argc, char **argv) {
    db_conninfo_default(LPM_CONNINFO_DEFAULT);
    const char *cli_config = NULL, *cli_profile = NULL, *cli_db = NULL;
    int want_where = 0;
    /* The installed "laplace mcp [command ...]" alias forwards argv intact.
       A bare "mcp" still selects the stdio transport. */
    int argi = argc > 2 && !strcmp(argv[1], "mcp") ? 2 : 1;
    while (argi < argc) {
        if ((!strcmp(argv[argi], "--config") || !strcmp(argv[argi], "-C")) && argi + 1 < argc) {
            cli_config = argv[argi + 1]; argi += 2;
        } else if (!strcmp(argv[argi], "--profile") && argi + 1 < argc) {
            cli_profile = argv[argi + 1]; argi += 2;
        } else if (!strcmp(argv[argi], "-d") && argi + 1 < argc) {
            cli_db = argv[argi + 1]; argi += 2;
        } else if (!strcmp(argv[argi], "--where")) {
            want_where = 1; argi++;
        } else {
            break;
        }
    }

    char cfg_err[512] = "";
    if (!os_config_init(cli_config, cli_profile, cfg_err, sizeof cfg_err)) {
        fprintf(stderr, "lpm: %s\n", cfg_err[0] ? cfg_err : "configuration failed");
        return 2;
    }
    if (cli_db) db_conninfo_override(cli_db);

    if (want_where || (argi < argc && !strcmp(argv[argi], "config"))) {
        lp_buf out = { 0 };
        os_config_where_json("lpm", &out);
        fwrite(out.b, 1, out.n, stdout);
        lp_buf_free(&out);
        return 0;
    }

    int rem_argc = argc - (argi - 1);
    char **rem_argv = argv + (argi - 1);
    rem_argv[0] = argv[0];

    if (rem_argc < 2) {
        fprintf(stderr, "usage: lpm [--config FILE] [--profile NAME] [-d DB] [--where] check | id STRING | text STRING | serve [--host H] [--port P] [--token-file F] [HOST [PORT]] | mcp\n");
        return 2;
    }
    if (!strcmp(rem_argv[1], "check")) return cmd_check();
    if (!strcmp(rem_argv[1], "id")) return cmd_id(rem_argc - 2, rem_argv + 2);
    if (!strcmp(rem_argv[1], "text")) {
        if (rem_argc < 3) return fail("usage: lpm text STRING");
        Lpm *ix = lpm_new(NULL);
        if (!ix) return fail("tier 0 did not map");
        lpm_show_text(ix, (const uint8_t *)rem_argv[2], strlen(rem_argv[2]), stdout);
        lpm_free(ix);
        return 0;
    }
    if (!strcmp(rem_argv[1], "serve")) return cmd_serve(rem_argc - 2, rem_argv + 2);
    if (!strcmp(rem_argv[1], "mcp")) return api_mcp_stdio();
    fprintf(stderr, "unknown command %s\n", rem_argv[1]);
    return 2;
}
