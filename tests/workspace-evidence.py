"""Exercise the actual installed workspace read path over both MCP transports.

Run with LAPLACE_ENGINE_SOURCE, LAPLACE_LPM, LAPLACE_CONNINFO, LAPLACE_ENGINE
and LAPLACE_RECIPES selected. This check never ingests or changes evidence.
"""
import hashlib
import json
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace

sys.path.insert(0, str(Path(__file__).parent / "deployed"))
import _lpm


def verify(fixture, server):
    def rpc(name, *, reject=False, **args):
        result = server.request("/mcp", dict(jsonrpc="2.0", id=1, method="tools/call",
                                             params=dict(name=name, arguments=args)))["result"]
        assert bool(result.get("isError")) == reject, (name, "unexpected operation status")
        return json.loads(result["content"][0]["text"])

    def op(signature, *args):
        result = rpc("op", signature=signature, args=args)
        assert not result["truncated"]
        return result["rows"]

    def identity(value):
        return op("laplace_text_id(text)", value)[0]["value"]

    stdio = {item["name"]: item["inputSchema"] for item in _lpm.mcp(fixture, None)["tools"]}
    http = server.request("/mcp", dict(jsonrpc="2.0", id=2, method="tools/list", params={}))
    assert stdio == {t["name"]: t["inputSchema"] for t in http["result"]["tools"]}
    surface = server.request("/v1/surface")
    assert set(stdio) == {ep["path"][4:] for ep in surface["endpoints"]
                          if ep["method"] == "POST" and ep["path"].startswith("/v1/")}
    assert {"api", "op", "engine", "describe", "chess_position", "chess_games", "schema",
            "code_where", "code_search", "turn"} <= set(stdio)
    catalog = rpc("api")
    signatures = {row["signature"] for row in catalog["operations"]}
    assert len(signatures) == catalog["count"] and catalog["read_only"]
    assert {"laplace_constituents(blake3[])", "laplace_testimony(blake3[],blake3[])"} <= signatures
    assert not any(sig.startswith("laplace_forget") for sig in signatures)
    for signature in ("laplace_schema_indexes()", "laplace_unknown(text)"):
        rpc("op", signature=signature, args=[], reject=True)
    rpc("op", signature="laplace_text_id(text)", args=[], reject=True)
    rpc("op", signature="laplace_text_id(text)", args=["A"], undescribed=True, reject=True)
    rpc("engine", operation="text", options={"conninfo": "forbidden"}, operands=["A"], reject=True)
    rpc("engine", operation="turn", operands=["test"], reject=True)
    rpc("engine", operation="text", operands=["--help"], reject=True)
    operations = rpc("describe")["operations"]
    readers = [row["name"] for row in operations if row["callable"]]
    assert "held" in readers and "forget" not in readers
    assert "32684bfa28c0c84d6f210511aace0efc" in rpc("engine", operation="text", operands=["A"])["log"]
    assert identity("A") == "32684bfa28c0c84d6f210511aace0efc"
    assert identity("A") != identity("a")

    # Use actual declaration and reference evidence, including their separate
    # record contexts. A rendered substring alone cannot establish either.
    symbol = "lp_program_session_handle"
    query = dict(query="cmd_said " + symbol, scope="code", match="all", bridge=False)
    hits = rpc("code_search", **query)
    assert hits["witness_id"] and not hits["incomplete"]
    hit = next(h for h in hits["hits"] if h["path"].endswith("/src/forward/program_session.c"))
    assert hit["shared"] == 2
    name = identity(symbol)
    assert next(m["unit_occurrences"] for m in hit["matches"] if m["id"] == name) >= 2
    negative = rpc("code_search", query=symbol + " lp_attest_series", path=hit["path"], match="all")
    assert not negative["incomplete"] and not negative["hits"]
    stored = op("laplace_code_symbols(blake3[],boolean)", [hit["file"]], True)
    source = next(row["source_text"] for row in stored if row["source_text"] is not None)
    checkout = Path(os.environ["LAPLACE_ENGINE_SOURCE"]) / "src/forward/program_session.c"
    assert source.encode() == checkout.read_bytes()
    assert any(row["decl_name"] == symbol and row["decl_kind"] == "function_definition"
               and row["decl_source"] in source for row in stored)
    containers = op("laplace_containers(blake3[],smallint[])", [name], [])
    relations = {identity(label): label for label in ("declared identifier", "referenced identifier")}
    parts = op("laplace_constituents(blake3[])", [row["entity"] for row in containers])
    claims = {p["entity"]: relations[p["child"]] for p in parts if p["ordinal"] == 2 and p["child"] in relations}
    testimony = op("laplace_testimony(blake3[],blake3[])", list(claims), [hits["witness_id"]])
    assert all(row["source"] == hits["witness_id"] for row in testimony)
    assert {claims[row["claim"]] for row in testimony} == set(relations.values())
    assert len({row["context"] for row in testimony}) >= 2
    limited = rpc("op", signature="laplace_constituents(blake3[])", args=[[hit["file"]]], max_rows=1)
    assert limited["truncated"] and limited["row_count"] == 1
    assert _lpm.mcp(fixture, "op", {"signature": "laplace_constituents(blake3[])",
                                    "args": [[hit["file"]]], "max_rows": 1}) == limited

    ranks = {}
    for scope, path, text in [("docs", "Laplace-Wiki", "salience attestation consensus"),
                              ("code", "Laplace-postgres", "laplace_salience")]:
        args = dict(scope=scope, path=path, query=text, bridge=False)
        first = rpc("code_search", limit=1, **args)
        more = rpc("code_search", limit=5, **args)
        assert more["hits"] and first["hits"] == more["hits"][:1]
        assert all(hit["scope"] == scope and path in hit["path"] for hit in more["hits"])
        assert first["candidates"] == more["candidates"]
        ranks[scope] = dict(first_ms=first["ms"], more_ms=more["ms"], incomplete=more["incomplete"],
                            paths=[hit["path"] for hit in more["hits"]])
    return dict(lpm_sha256=hashlib.sha256(Path(_lpm.lpm()).read_bytes()).hexdigest(),
                tools=len(stdio), signatures=len(signatures), engine_readers=readers,
                witness=hits["witness_id"], file=hit["file"], unit=hit["id"], symbol=name,
                testimony=testimony, ranks=ranks)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        scratch = Path(directory)
        fixture = SimpleNamespace(scratch=scratch, work=scratch, data=scratch,
                                  recipes=Path(os.environ["LAPLACE_RECIPES"]))
        with _lpm.Server(fixture, "workspace-evidence") as server:
            print(json.dumps(verify(fixture, server)))
