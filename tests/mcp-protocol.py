#!/usr/bin/env python3
"""Offline MCP JSON-RPC 2.0 protocol, schema, and boundary regression test for lpm mcp."""
import json
import os
import subprocess
import sys


def main() -> int:
    if len(sys.argv) < 2:
        print(f"usage: {sys.argv[0]} /path/to/lpm[.exe]", file=sys.stderr)
        return 2
    lpm = sys.argv[1]
    long_id = "x" * 200
    invalid_batch = ["1. e4 e5"] * 512 + [False]
    requests = [
        {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "9999-01-01"}},
        {"jsonrpc": "2.0", "id": 10, "method": "initialize", "params": {"protocolVersion": "2024-11-05"}},
        {"jsonrpc": "2.0", "method": "notifications/initialized"},
        {"jsonrpc": "2.0", "method": "ping"},
        {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
        {"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "embeddings", "arguments": [1, 2, 3]}},
        {"jsonrpc": "2.0", "id": long_id, "method": "tools/call", "params": {"name": "nonexistent_tool", "arguments": {}}},
        {"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "chess_play", "arguments": {"variant": "NoSuchVariant"}}},
        {"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "chess_play", "arguments": {"movetime_ms": 1}}},
        {"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {"name": "chess_play", "arguments": {"moves": "e2e4"}}},
        {"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": "chess_game_openings", "arguments": {"pgn": "1. e4", "line": "0" * 32}}},
        {"jsonrpc": "2.0", "id": 8, "method": "tools/call", "params": {"name": "chess_game_openings", "arguments": {"pgns": invalid_batch}}},
        {"jsonrpc": "2.0", "id": 9, "method": "tools/call", "params": {"name": "file_outline", "arguments": {"path": "a.c", "file": "0" * 32}}},
        {"jsonrpc": "2.0", "id": 13, "method": "tools/call", "params": {"name": "file_outline", "arguments": {"file": "0" * 32, "relations": []}}},
        {"jsonrpc": "2.0", "id": 14, "method": "tools/call", "params": {"name": "file_outline", "arguments": {"file": "0" * 32, "relations": ["declared identifier", False]}}},
        {"jsonrpc": "2.0", "id": 15, "method": "tools/call", "params": {"name": "proof_search", "arguments": {
            "goal": "True", "witnesses": [f"{i:032x}" for i in range(1, 66)]}}},
        {"jsonrpc": "2.0", "id": 16, "method": "tools/call", "params": {"name": "proof_search", "arguments": {
            "goal": "True\0False"}}},
        {"jsonrpc": "2.0", "id": 17, "method": "tools/call", "params": {"name": "proof_search", "arguments": {
            "goal": "a" * 2501, "witnesses": ["invalid"]}}},
        {"jsonrpc": "2.0", "id": 11, "method": "tools/call", "params": {"name": "embeddings", "arguments": {"input": ["hello", "world"]}}},
        {"jsonrpc": "2.0", "id": 12, "method": "tools/call", "params": {"name": "embeddings", "arguments": {"input": " ".join(f"w{i}" for i in range(300))}}},
    ]
    invalid_turns = ({"input": "a\0b"}, {"user": "a\0b"}, {"session": "a\0b"},
                     {"session": ""}, {"user": "--write"}, {"receipt": 1})
    for i, invalid in enumerate(invalid_turns, 18):
        requests.append({"jsonrpc": "2.0", "id": i, "method": "tools/call", "params": {
            "name": "turn", "arguments": {"input": "x", "read": True, **invalid}}})
    payload = "\n".join(json.dumps(r) for r in requests) + "\n"
    proc = subprocess.run([lpm, "mcp"], input=payload, text=True, capture_output=True, timeout=30)
    if proc.returncode != 0:
        print(f"lpm mcp exited {proc.returncode}: {proc.stderr}", file=sys.stderr)
        return 1

    lines = [ln for ln in proc.stdout.splitlines() if ln.strip()]
    expected_responses = sum("id" in request for request in requests)
    assert len(lines) == expected_responses, f"expected {expected_responses} responses, got {len(lines)}"

    by_id = {}
    for ln in lines:
        obj = json.loads(ln)
        assert obj.get("jsonrpc") == "2.0", f"missing jsonrpc 2.0: {obj}"
        by_id[obj["id"]] = obj

    assert by_id[1]["result"]["protocolVersion"] == "2025-03-26"
    assert by_id[10]["result"]["protocolVersion"] == "2024-11-05"

    tools = {t["name"]: t for t in by_id[2]["result"]["tools"]}
    assert len(tools) >= 38, f"expected >=38 tools, got {len(tools)}"
    assert "display" in tools["search"]["inputSchema"]["properties"]
    assert "oneOf" in tools["embeddings"]["inputSchema"]["properties"]["input"]
    for i in range(18, 18 + len(invalid_turns)):
        assert by_id[i]["result"]["isError"] and "invalid turn arguments" in by_id[i]["result"]["content"][0]["text"]

    assert by_id[3]["error"]["code"] == -32602
    assert by_id[long_id]["error"]["code"] == -32602
    assert by_id[4]["result"]["isError"] is True
    assert by_id[5]["result"]["isError"] is True
    assert by_id[6]["result"]["isError"] is True
    assert by_id[7]["result"]["isError"] is True
    assert "maxItems" not in tools["chess_game_openings"]["inputSchema"]["properties"]["pgns"]
    assert by_id[8]["result"]["isError"] is True
    assert "array of games" in by_id[8]["result"]["content"][0]["text"]
    assert by_id[9]["result"]["isError"] is True
    assert tools["file_outline"]["inputSchema"]["properties"]["relations"]["items"]["type"] == "string"
    for case in (13, 14):
        assert by_id[case]["result"]["isError"] is True
        assert "relations" in by_id[case]["result"]["content"][0]["text"]

    assert tools["proof_search"]["inputSchema"]["properties"]["witnesses"]["maxItems"] == 64
    # A long valid goal must reach witness validation even with no database.
    for case, expected in ((15, "at most 64 IDs"), (16, "without NUL"), (17, "invalid witness ID")):
        result = by_id[case]["result"]
        assert result["isError"] is True
        assert expected in json.loads(result["content"][0]["text"])["error"], result

    emb = json.loads(by_id[11]["result"]["content"][0]["text"])
    assert by_id[11]["result"]["isError"] is False
    assert len(emb["data"]) == 2

    emb_long = json.loads(by_id[12]["result"]["content"][0]["text"])
    assert by_id[12]["result"]["isError"] is False
    assert len(emb_long["data"]) == 1
    row = emb_long["data"][0]
    assert row["parts_complete"] and len(row["parts"]) == row["parts_total"] == 599

    print(f"mcp-protocol: ok ({len(lines)} JSON-RPC checks, {len(tools)} tools)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
