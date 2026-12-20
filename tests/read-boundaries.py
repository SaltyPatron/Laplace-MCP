"""Read-only checks on a configured lpm with PostgreSQL and the actual tier-0 data."""
import json
from pathlib import Path
import subprocess
import sys

binary = str(Path(sys.argv[1]).resolve(strict=True))
prefix = " ".join(f"qulv{i}" for i in range(70))
a = "z" * 257
b = "z" * 256 + "w"
identifier = "qulv" * 614
calls = [
    ("rerank", {"query": "otter", "documents": ["qulvz"] * 256 + [prefix + " otter"], "top_n": 1}),
    ("shape", {"input": a, "other": a}),
    ("shape", {"input": a, "other": b}),
    ("chess_game_openings", {"lines": ["0" * 32] * 513}),
    ("forward", {"input": " ".join(f"qulv{i}" for i in range(12))}),
    ("code_where", {"query": identifier, "limit": 333, "context": 0, "occurrences": 80}),
    ("code_callers", {"query": identifier, "limit": 700}),
    ("code_callees", {"query": identifier}),
    ("file_outline", {"path": identifier + ".c"}),
    ("op", {"signature": "laplace_text_id(text)", "args": [identifier]}),
]
wire = [{"jsonrpc": "2.0", "method": "initialize", "id": 0,
         "params": {"protocolVersion": "2025-06-18", "capabilities": {},
                    "clientInfo": {"name": "read-boundaries", "version": "1"}}}]
for ordinal, (name, args) in enumerate(calls, 1):
    wire.append({"jsonrpc": "2.0", "method": "tools/call", "id": ordinal,
                 "params": {"name": name, "arguments": args}})
reply = subprocess.run([binary, "mcp"], input="".join(json.dumps(r) + "\n" for r in wire),
                       capture_output=True, text=True, encoding="utf-8", timeout=120, check=True)
messages = [json.loads(line) for line in reply.stdout.splitlines()]
assert [m["id"] for m in messages] == list(range(len(wire)))
data = []
for call, message in zip(calls, messages[1:]):
    result = message["result"]
    assert not result["isError"], (call[0], result)
    data.append(json.loads(result["content"][0]["text"]))
rank, same, different, lines, forward, where, callers, callees, outline, identity = data
assert where["query"] == callers["name"] == callees["name"] == identifier
assert where["id"] == identity["rows"][0]["value"]
assert not any(item["cut"] for item in (where, callers, callees))
assert not outline["truncated"]
assert len(rank["results"]) == 1
best = rank["results"][0]
assert best["index"] == 256 and best["shared"] == 1 and best["relevance_score"] == 1, best
assert same["frechet"] == 0 and different["frechet"] > 0
assert len(lines) == 513 and all(item == {"deepest": None} for item in lines)
# Twelve words with eleven separators yield 23 parts. Each segment of at
# least two parts contains a word and is represented even when unwitnessed.
expected = {(i, j) for i in range(1, 24) for j in range(i+1, 24)}
assert {(row["i"], row["j"]) for row in forward["forward"]} == expected
print("Verified last-document ranking, post-256 shape, 513 line ordinals and all 253 forward segments")
