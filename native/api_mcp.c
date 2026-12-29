#include "api_internal.h"

static void on_schema_tool(int c, const char *body);

static const lp_mcp_tool LPM_TOOLS[] = {
    { "api",
      "Discover callable read-only Laplace PostgreSQL operations on this database, including their exact signatures, types and output columns. Filter by substring, e.g. holders, code, paths, attested, web, matchup, testimony, lexical, walk, standings or trajectory.",
      "{\"type\":\"object\",\"properties\":{\"filter\":{\"type\":\"string\"}},\"required\":[],\"additionalProperties\":false}",
      on_api },
    { "op",
      "Run one installed read operation from api on the request snapshot. Give the exact signature and every input in order. Supply arrays as JSON arrays, blake3 as 32 hex digits, bytea as \\\\x followed by hex. Geometry is returned as hex EWKB. The outer truncated flag describes max_rows transport truncation only. Check the operation's own scope and row fields (hub, cut, truncated) separately.",
      "{\"type\":\"object\",\"properties\":{\"signature\":{\"type\":\"string\"},\"args\":{\"type\":\"array\"},\"max_rows\":{\"type\":\"integer\",\"minimum\":1}},\"required\":[\"signature\",\"args\"],\"additionalProperties\":false}",
      on_op },
    { "schema",
      "Inspect the mapped highway, bank identifiers, mask slots, vertex roles and operation schemas.",
      "{\"type\":\"object\",\"properties\":{},\"required\":[],\"additionalProperties\":false}",
      on_schema_tool },
    { "describe",
      "Inspect the configured Engine CLI catalog, parameter types and effects. The engine tool accepts only the operations marked callable. Other operations may have dedicated MCP tools.",
      "{\"type\":\"object\",\"properties\":{},\"required\":[],\"additionalProperties\":false}",
      on_describe },
    { "engine",
      "Invoke a read operation from describe. Use named options in the options object and all positional text values in order in the operands array. Examples include held, status, fills, hop, translate, degrees and firmware. File paths, connection settings and write flags stay with the server.",
      "{\"type\":\"object\",\"properties\":{\"operation\":{\"type\":\"string\"},\"options\":{\"type\":\"object\"},\"operands\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}},\"required\":[\"operation\"],\"additionalProperties\":false}",
      on_engine },
    { "chess_position",
      "Inspect a chess position and its recorded continuations.",
      "{\"type\":\"object\",\"properties\":{\"fen\":{\"type\":\"string\"}},\"required\":[\"fen\"],\"additionalProperties\":false}",
      on_chess_position },
    { "chess_game_openings",
      "Resolve the deepest matching opening along a played trajectory. Supply PGN, a stored line ID, an array of PGNs, or an array of stored line IDs.",
      "{\"type\":\"object\",\"properties\":{\"pgn\":{\"type\":\"string\"},\"line\":{\"type\":\"string\"},\"pgns\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"lines\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}},\"required\":[],\"additionalProperties\":false,\"oneOf\":[{\"required\":[\"pgn\"]},{\"required\":[\"line\"]},{\"required\":[\"pgns\"]},{\"required\":[\"lines\"]}]}",
      on_chess_game_openings },
    { "chess_tablebase",
      "Probe the installed chess endgame tablebase by FEN.",
      "{\"type\":\"object\",\"properties\":{\"fen\":{\"type\":\"string\"}},\"required\":[\"fen\"],\"additionalProperties\":false}",
      on_chess_tablebase },
    { "chess_play",
      "Select a verified chess move using pure Laplace substrate trajectories, 4D Frechet curves, and Syzygy tablebases (zero classical eval), returning bestmove SAN/UCI, updated FEN, structural form mask, and substrate evidence.",
      "{\"type\":\"object\",\"properties\":{\"fen\":{\"type\":\"string\"},\"moves\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"variant\":{\"type\":\"string\"},\"movetime_ms\":{\"type\":\"integer\",\"minimum\":50,\"maximum\":30000},\"depth\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":16}},\"required\":[],\"additionalProperties\":false}",
      on_chess_play },
    { "chess_players",
      "Browse players in stored chess records (supports name, online handle, and FIDE ID search with FIDE profile/title unification).",
      "{\"type\":\"object\",\"properties\":{\"search\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"}},\"required\":[],\"additionalProperties\":false}",
      on_chess_players },
    { "chess_player",
      "Read a player's game history, opponents, linked online aliases, and FIDE profile by recorded name, online handle, or FIDE ID.",
      "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"},\"opponents\":{\"type\":\"integer\"}},\"required\":[\"name\"],\"additionalProperties\":false}",
      on_chess_player },
    { "chess_games",
      "Browse the recorded games under one source witness.",
      "{\"type\":\"object\",\"properties\":{\"witness\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"}},\"required\":[\"witness\"],\"additionalProperties\":false}",
      on_chess_games },
    { "chess_game",
      "Inspect a game by its stored record ID.",
      "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"],\"additionalProperties\":false}",
      on_chess_game },
    { "chess_game_audit",
      "Full four-plane audit of one recorded chess game: per-ply 256-bit structural form masks (true opponent-turn hanging discipline, forks/pins/skewers/discovered attacks/passed pawns/rook-7th/king-exposure), GIN salience novelty curve, exact Syzygy 3-4-5 WDL/DTZ endgame verification, clock dynamics, 4D B^4 trajectory dispersion & closest Grandmaster Fréchet/DTW twins (Plane 3), and witnessed cross-corpus definitions/concepts (Plane 4).",
      "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"],\"additionalProperties\":false}",
      on_chess_game_audit },
    { "chess_player_audit",
      "Multi-plane career audit & Pareto frontier ranking of a player's games across all four Laplace planes (answering 'Which is my best game so far?'): exact opponent-turn blunder discipline, mutual opponent quality, tactical craft density, comeback resilience, endgame/Syzygy depth, salience originality, closest 4D B^4 Grandmaster twin, and transparent caveats (untimed/flag-while-down wins).",
      "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":100}},\"required\":[\"name\"],\"additionalProperties\":false}",
      on_chess_player_audit },
    { "math_lookup",
      "Resolve a Unicode math symbol, LaTeX command, or OpenMath URI against tier0.math perfcache (0 DB trips), returning its BLAKE3-128 ID, 4D coordinate, Hilbert key, section, and deterministic crosswalks.",
      "{\"type\":\"object\",\"properties\":{\"token\":{\"type\":\"string\",\"minLength\":1}},\"required\":[\"token\"],\"additionalProperties\":false}",
      on_math_lookup },
    { "proof_search",
      "Pure-substrate formal proof-state trajectory search across admitted Lean 4 (Mathlib4), Metamath, OpenMath, and Wikidata Math corpora using shared LpTrajField 4D curves, tier0.math crosswalks, GIN containment, 4D GiST KNN4D nomination, and Glicko-2 witness standing. Fail-closed when witnesses is empty.",
      "{\"type\":\"object\",\"properties\":{\"goal\":{\"type\":\"string\",\"minLength\":1},\"limit\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":24},\"witnesses\":{\"type\":\"array\",\"maxItems\":"
      LPM_STRINGIFY(LPM_PROOF_MAX_WITNESSES) ",\"items\":{\"type\":\"string\"}}},\"required\":[\"goal\"],\"additionalProperties\":false}",
      on_proof_search },
    { "library",
      "Browse stored source and file trunks using their physicality kind role, independently of witness registration. Canonical-ID cursor pagination.",
      "{\"type\":\"object\",\"properties\":{\"after\":{\"type\":\"string\"}},\"required\":[]}",
      on_library },
    { "catalog",
      "Exact table counts and connected database/read-only scope. Registry row counts do not count all witness trunks.",
      "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
      on_catalog },
    { "provenance",
      "Bounded structural ancestry of an exact canonical ID. Stored edge positions, run and said are retained. Source/file trunks are read from the DAG, and registry metadata is separate. complete=false means additional ancestry may exist.",
      "{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}",
      on_provenance },
    { "code_search",
      "Search the code and documentation an ingested source holds (default the Laplace Workspace witness, the workspace-code ingest), over the database alone: the query's terms (its UAX #29 word segments and its runs of segments with no space between them, such as identifiers) are walked up the container index to the source's files, each file scored by the inverse document frequency of the terms it holds, and its answer is the lowest node of its content that holds them (their common ancestor). Returns files, line ranges (line0..line1) of that node in the file's recorded text, its entity ID and Hilbert index, shared term count, score (rerank, normalized to the query; bm25, raw) and snippet, and each term's file frequency. path: a substring the file path must contain. source: a witness name.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"path\":{\"type\":\"string\",\"description\":\"a substring the file path must contain\"},\"source\":{\"type\":\"string\",\"description\":\"the witness whose files are searched (default LAPLACE_CODE_SOURCE, else Laplace Workspace)\"},\"limit\":{\"type\":\"integer\"},\"bridge\":{\"type\":\"boolean\",\"description\":\"add to the query the words the database's wordnets reach from its words (laplace translate)\"},\"scope\":{\"type\":\"string\",\"enum\":[\"all\",\"code\",\"docs\",\"data\"]},\"match\":{\"type\":\"string\",\"enum\":[\"any\",\"all\"],\"description\":\"all requires every query term in the same recorded file. Check incomplete for hub or traversal exclusions.\"},\"explain\":{\"type\":\"boolean\",\"description\":\"every candidate, not only the first limit\"}},\"required\":[\"query\"]}",
      on_code_search },
    { "code_where",
      "Find an exact code span in the recorded files. Files declaring the name rank first. Each hit gives its path, declaration kinds, occurrence count, line ranges, context and enclosing declaration. Set defines to require a declaration or path to require a path substring. Omitted limit, occurrences and context return all files, all occurrences and complete contexts. Explicit context is in UTF-8 bytes.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"defines\":{\"type\":\"boolean\"},\"limit\":{\"type\":\"integer\"},\"occurrences\":{\"type\":\"integer\"},\"context\":{\"type\":\"integer\"}},\"required\":[\"query\"]}",
      on_code_where },
    { "code_callers",
      "Who uses a name (query) in the code the Laplace database holds: each declaration (name, kind, path, its line) whose code holds a place the name stands, with the lines it does at (at). A place outside every declaration is its file's top level (top_level); a declaration's own name is not a use of it. Read off the containment code_where walks and the file's outline; same-named declarations in different files are not told apart. path: a substring the file path must contain.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"a declared name\"},\"path\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"query\"]}",
      on_code_callers },
    { "code_callees",
      "What a declaration calls, in the code the Laplace database holds: for each definition of the name (query; path, kind, line0..line1), each name in its code followed by ( that a code recipe declared, with its kind and the files that declare it (callees), and the names it calls that nothing there declares (outside: a library's, a language's). path: a substring the defining file's path must contain.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\",\"description\":\"a declared name\"},\"path\":{\"type\":\"string\"}},\"required\":[\"query\"]}",
      on_code_callees },
    { "ingest_status",
      "What the Laplace database holds and how current it is, read only: each source's witness (name, trust, parts: what its trunk holds after its record, and readings: how many witnesses begin with its record; more than one is a source read again without superseding its earlier reading), the database's sessions that are not idle (a running ingest), and the engine's per-source ingest logs, newest first, with each one's last line. source: one source's name.",
      "{\"type\":\"object\",\"properties\":{\"source\":{\"type\":\"string\"}},\"required\":[]}",
      on_ingest_status },
    { "sources",
      "The sources the Laplace database holds: each witness ID, its name and trust.",
      "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
      on_sources },
    { "file_outline",
      "Read a recorded file by path suffix or file ID. Returns declarations in source order with claim, subject and syntax IDs, one-based lines and half-open byte offsets when located. Optional relations select recorded triples in occurrence order.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file\":{\"type\":\"string\"},\"include_text\":{\"type\":\"boolean\",\"description\":\"Include the original source reconstructed from its stored trajectory.\"},\"relations\":{\"type\":\"array\",\"minItems\":1,\"items\":{\"type\":\"string\",\"minLength\":1},\"description\":\"Select recipe predicates such as imported module, declared namespace and declaration signature.\"}},\"required\":[]}",
      on_file_outline },
    { "recipe_plan",
      "Which recipe reads what, as laplace ingest --plan answers it, without reading anything into the database: a source name or a path (input), else every source in order.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"}},\"required\":[]}",
      on_recipe_plan },
    { "recipe_catalog",
      "Complete available ingestion sources, short aliases, content locations, recipes, file formats and prerequisites from the Engine; no database or corpus required.",
      "{\"type\":\"object\",\"properties\":{},\"required\":[]}",
      on_recipe_catalog },
    { "reindex",
      "Bring the database's code up to date: laplace ingest of the code source again (LAPLACE_CODE_INGEST, default workspace-code, whose recipe supersedes what changed), or of one absolute file or directory given as path. Returns a durable application queue ID. Completion is reported by the ingest worker.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[]}",
      on_reindex },
    { "rerank",
      "Deterministic Laplace reranker: scores candidate documents against a query by continuous substrate salience (laplace_salience info_bits) and 4D curve Frechet distance (lp_frechet4) over unpacked entity.coord.",
      "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"documents\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"top_n\":{\"type\":\"integer\"}},\"required\":[\"query\",\"documents\"]}",
      on_rerank },
    { "search",
      "Name text on the client from tier 0, or take an ID the caller already holds. The trunk and non-atomic constituent references are read with holds_above. Discovery matches report database or canonical-cache presence; a calculated root is not a discovery match. fan sets the requested display counts after reading references (zero returns all); display controls optional text realization.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"},\"id\":{\"type\":\"string\"},\"fan\":{\"type\":\"integer\"},\"display\":{\"type\":\"boolean\"}},\"required\":[]}",
      on_search },
    { "embeddings",
      "Same call shape as an embedding endpoint. Returns the Laplace entity ID, tier, 4D coordinate (also exposed as OpenAI-compatible embedding array), Hilbert value, and constituent IDs. Does not touch the database.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"oneOf\":[{\"type\":\"string\"},{\"type\":\"array\",\"items\":{\"type\":\"string\"}}]},\"inputs\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}}},\"required\":[]}",
      on_embeddings },
    { "shape",
      "Discrete 4D Frechet distance (lp_frechet4) between two texts over their resolved constituent entity.coord trajectories (falling back to deterministic client coordinates for unstored entities).",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"},\"other\":{\"type\":\"string\"}},\"required\":[\"input\",\"other\"]}",
      on_shape },
    { "forward",
      "laplace_forward on the constituent IDs of a prompt: which spans are observed and what follows them.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"}},\"required\":[\"input\"]}",
      on_forward },
    { "ingest",
      "Queue an absolute filesystem path for the application ingest worker. Returns the queue ID, with status queued.",
      "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}",
      on_ingest },
    { "hop",
      "laplace hop: claims that hold the named entity, and the tiers of the paths that contain it.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"}},\"required\":[\"input\"]}",
      on_hop },
    { "text",
      "laplace text: the entity ID, coordinate, and constituents, computed on the client. No database.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"}},\"required\":[\"input\"]}",
      on_text },
    { "translate",
      "laplace translate: a word up through its concepts and down into another language. Languages as the resources write them, such as en, de, fr, ja.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"},\"from\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"input\",\"from\",\"to\"]}",
      on_translate },
    { "degrees",
      "laplace degrees: how far one entity is from another over rated claims.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"},\"other\":{\"type\":\"string\"}},\"required\":[\"input\",\"other\"]}",
      on_degrees },
    { "pull",
      "laplace pull: the forward pass. The prompt is decomposed, trajectories give precedes, contains and co-occurrence, claims tug back by their Glicko standing, and the firmware's take steps choose the segment. No fan cap is passed; the firmware's own fan and hops apply.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"}},\"required\":[\"input\"]}",
      on_pull },
    { "turn",
      "laplace turn: the 11-stage stateful forward program (RESOLVE -> COUPLE -> ORIENT -> ROUTE -> SCAN -> COMPOSE -> PROPOSE -> STEER -> SELECT -> REALIZE -> WITNESS). Defaults to read=true when session is omitted. Set receipt=true for structured forward events and work counters.",
      "{\"type\":\"object\",\"properties\":{\"input\":{\"type\":\"string\"},\"session\":{\"type\":\"string\"},\"user\":{\"type\":\"string\"},\"read\":{\"type\":\"boolean\"},\"seed\":{\"type\":\"integer\",\"minimum\":0},\"receipt\":{\"type\":\"boolean\"}},\"required\":[\"input\"]}",
      on_turn },
};

/* View projections are not entity subclasses. Every canonical ID still names
 * the same content when used as a claim, file, source or constituent. */
static void on_schema(int c) {
    const lp_highway *highway = api_view_highway();
    if (!highway) { api_http(c, 503, "{\"error\":\"highway schema unavailable\"}"); return; }
    lp_buf out = { 0 };
    uint8_t fingerprint[32];
    lp_highway_fingerprint(highway, fingerprint);
    lp_buf_cstr(&out, "{\"schema\":\"laplace-view-schema/v1\",\"highway\":\"");
    for (size_t i = 0; i < 32; i++) lp_buf_fmt(&out, "%02x", fingerprint[i]);
    lp_buf_cstr(&out, "\",\"identity\":{\"algorithm\":\"BLAKE3-128\",\"input\":\"ordered constituent IDs, repeats included\",\"singleton\":\"child\"},\"views\":{");
    static const char *view[][4] = {
        {"entity","Entity","Entities","Canonical content shared across every structure that references its ID."},
        {"physicality","Physicality","Physicalities","The physical form of the paired entity: ordered constituent references and occurrence annotations."},
        {"claim","Claim","Claims","A composition used as a claim. Its identity is distinct from its assertions and standing."},
        {"container","Containing path","Containing paths","A parent composition whose physicality references this content."},
        {"attestation","Attestation","Attestations","A claim attributed through containment to a source trunk."},
        {"source","Source trunk","Source trunks","The source trunk in the same Merkle DAG as its files, records and content."},
        {"file","File trunk","File trunks","A composition referencing file metadata and its recorded content tree."}
    };
    for (size_t i = 0; i < sizeof view / sizeof *view; i++)
        lp_buf_fmt(&out, "%s\"%s\":{\"name\":\"%s\",\"plural\":\"%s\",\"description\":\"%s\"}", i ? "," : "", view[i][0], view[i][1], view[i][2], view[i][3]);
    lp_buf_cstr(&out, "},\"banks\":[");
    for (size_t i = 0; i < highway->nbanks; i++) {
        const lp_bank *bank = highway->bank + i;
        lp_buf_fmt(&out, "%s{\"name\":\"%s\",\"group\":\"%s\",\"carrier\":\"%s\",\"list\":\"%s\",\"width\":%u,\"offset\":%u,\"encoding\":\"%s\",\"slots\":%u,\"values\":[",
                   i ? "," : "", bank->name, bank->group, bank->carrier, bank->list->name, bank->width, bank->offset, bank->flags ? "flags" : "enum", bank->list->count);
        unsigned shown = 0;
        for (uint32_t slot = 0; slot < bank->list->count; slot++) {
            const lp_tier0_record *record = lp_highway_at(highway, bank->list, slot);
            const char *label = lp_highway_identifier(highway, bank->list, slot);
            if (!record) continue;
            char id[33];
            api_hex_id(&record->id, id);
            lp_buf_fmt(&out, "%s{\"slot\":%u,\"id\":\"%s\",\"label\":", shown++ ? "," : "", slot, id);
            lp_json_str(&out, label ? label : "", strlen(label ? label : ""));
            lp_buf_byte(&out, '}');
        }
        lp_buf_cstr(&out, "]}");
    }
    lp_buf_cstr(&out, "],\"vertex_roles\":[");
    static const struct { unsigned value; const char *name; } roles[] = {
        {0,"Constituent"},{LP_SAID_CLAIM,"Claim"},{LP_SAID_RECORD,"Record"},
        {LP_SAID_TUPLE,"Tuple"},{LP_SAID_METADATA,"Metadata"},{LP_SAID_HOLDS,"Content tree"},{LP_SAID_VOICE,"Voice"}
    };
    for (size_t i = 0; i < sizeof roles / sizeof *roles; i++)
        lp_buf_fmt(&out, "%s{\"value\":%u,\"name\":\"%s\"}", i ? "," : "", roles[i].value, roles[i].name);
    lp_buf_cstr(&out, "],\"operations\":");
    lp_mcp_tools_json(&out, LPM_TOOLS, sizeof LPM_TOOLS / sizeof LPM_TOOLS[0]);
    lp_buf_byte(&out, '}');
    api_reply_buf(c, 200, &out);
}

static int lpm_shell_init(void *ctx) {
    (void)ctx;
    api_engine_resolve();
    T0 = lp_tier0_map(NULL);
    if (!T0) {
        fprintf(stderr, "tier 0 did not map\n");
        return 1;
    }
    TX = lp_text_new(T0);
    if (!TX) return 1;
    return 0;
}

static void lpm_shell_finish(void *ctx) {
    (void)ctx;
    api_db_release();
}

static void lpm_dispatch_http(int c, const char *method, const char *path, const char *body, void *ctx) {
    (void)ctx;
    lpm_http_client(c);
    api_dispatch(c, method, path, body);
    lpm_http_client(-1);
}

static const lp_http_shell LPM_SHELL = {
    .server_name    = "laplace",
    .server_version = "0.1",
    .token_env      = "LAPLACE_MCP_TOKEN",
    .token_file_env = "LAPLACE_MCP_TOKEN_FILE",
    .init           = lpm_shell_init,
    .finish_request = lpm_shell_finish,
    .dispatch_http  = lpm_dispatch_http,
    .tools          = LPM_TOOLS,
    .ntools         = sizeof LPM_TOOLS / sizeof LPM_TOOLS[0],
};

const lp_http_shell *api_lpm_shell(void) {
    return &LPM_SHELL;
}

static void on_schema_tool(int c, const char *body) {
    (void)body;
    on_schema(c);
}

static void on_surface(int c) {
    lp_buf out = {0};
    lp_buf_cstr(&out, "{\"service\":\"Laplace-MCP\",\"endpoints\":[");
    for (size_t i = 0; i < LPM_SHELL.ntools; ++i) {
        const lp_mcp_tool *t = &LPM_TOOLS[i];
        lp_buf_fmt(&out, "%s{\"method\":\"POST\",\"path\":\"/v1/%s\",\"does\":", i ? "," : "", t->name);
        lp_json_cstr(&out, t->description);
        lp_buf_cstr(&out, ",\"body\":");
        lp_json_cstr(&out, t->input_schema_json);
        lp_buf_byte(&out, '}');
    }
    lp_buf_cstr(&out, ",{\"method\":\"GET\",\"path\":\"/health\"},"
               "{\"method\":\"GET\",\"path\":\"/health/ready\"},"
               "{\"method\":\"GET\",\"path\":\"/v1/schema\"},"
               "{\"method\":\"GET\",\"path\":\"/v1/surface\"},"
               "{\"method\":\"POST\",\"path\":\"/embeddings\"},"
               "{\"method\":\"POST\",\"path\":\"/rerank\"},"
               "{\"method\":\"POST\",\"path\":\"/mcp\"}],"
               "\"database_catalog\":\"/v1/api\",\"engine_catalog\":\"/v1/describe\"}");
    api_reply_buf(c, 200, &out);
}

static int dispatch_tool(int c, const char *name, const char *body) {
    for (size_t i = 0; i < LPM_SHELL.ntools; ++i) {
        if (!strcmp(name, LPM_TOOLS[i].name)) {
            LPM_TOOLS[i].handler(c, body);
            return 1;
        }
    }
    return 0;
}

static int is_jsonrpc_body(const char *body) {
    if (!body || !body[0]) return 0;
    lp_json *doc = lp_json_parse_prefix(body, strlen(body), NULL);
    if (!doc) return 0;
    int is_rpc = (lp_json_kind(doc, LP_JSON_ROOT) == LP_JSON_OBJECT &&
                  lp_json_get(doc, LP_JSON_ROOT, "jsonrpc") != LP_JSON_NONE);
    lp_json_free(doc);
    return is_rpc;
}

void api_dispatch(int c, const char *method, const char *path, const char *body) {
    if (!strcmp(path, "/mcp")) {
        if (strcmp(method, "POST") != 0) {
            api_http(c, 405, "{\"error\":\"method not allowed\"}");
            return;
        }
        if (is_jsonrpc_body(body)) {
            lp_mcp_rpc(c, body, api_lpm_shell());
            return;
        }
        char op[32] = "";
        if (!api_jstr(body, "op", op, sizeof op) || !op[0]) {
            api_http(c, 400, "{\"error\":\"op\"}");
            return;
        }
        if (!strcmp(op, "surface")) { on_surface(c); return; }
        const char *mapped = !strcmp(op, "embed") ? "embeddings" : !strcmp(op, "frechet") ? "shape" : op;
        if (dispatch_tool(c, mapped, body)) return;
        api_http(c, 400, "{\"error\":\"op\"}");
        return;
    }
    if (!strcmp(method, "GET")) {
        if (!strcmp(path, "/health")) { api_http(c, 200, "{\"ok\":true}"); return; }
        if (!strcmp(path, "/health/ready")) { on_ready(c); return; }
        if (!strcmp(path, "/v1/surface")) { on_surface(c); return; }
        if (!strcmp(path, "/v1/schema")) { on_schema(c); return; }
        api_http(c, 404, "{\"error\":\"not found\"}");
        return;
    }
    if (!strcmp(method, "POST")) {
        if (!strncmp(path, "/v1/", 4) && dispatch_tool(c, path + 4, body)) return;
        if ((!strcmp(path, "/embeddings") || !strcmp(path, "/rerank")) && dispatch_tool(c, path + 1, body)) return;
    }
    api_http(c, 404, "{\"error\":\"not found\"}");
}

int api_mcp_stdio(void) {
    return lp_mcp_stdio(api_lpm_shell());
}
