"""Read-only check of recorded profiles and audit populations on the selected live substrate."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import time


def call(exe, tool, **args):
    messages = [
        {"jsonrpc": "2.0", "id": 0, "method": "initialize", "params": {}},
        {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": tool, "arguments": args}},
    ]
    start = time.monotonic()
    run = subprocess.run([exe, "mcp"], input="".join(json.dumps(m) + "\n" for m in messages),
                         capture_output=True, encoding="utf-8", timeout=360)
    print(tool, round(time.monotonic() - start, 3), "s", flush=True)
    if run.returncode or not run.stdout.strip():
        raise RuntimeError(f"{tool} exit {run.returncode}: {run.stderr[-500:]}")
    reply = json.loads(run.stdout.splitlines()[-1])
    if "result" not in reply or reply["result"].get("isError"):
        raise RuntimeError(reply)
    return json.loads(reply["result"]["content"][0]["text"])


def check(profile, audit, limit):
    record = profile["overall"]
    stats, scope = audit["corpus_profile"], audit["coverage"]
    print(record, {k: v for k, v in scope.items() if k != "missing_path_games"},
          "mapped", stats["style_4d"]["games_mapped"], flush=True)
    assert profile["name"] == audit["name"]
    assert profile["total"] == record["games"] == stats["total_games"] == scope["recorded"]
    assert all(record[k] == stats[k] for k in ("wins", "draws", "losses"))
    assert record["unscored"] == scope["unscored"]
    assert sum(record[k] for k in ("wins", "draws", "losses", "unscored")) == record["games"]
    assert scope["evaluated"] + scope["invalid_ids"] + scope["missing_paths"] == record["games"]
    assert stats["style_4d"]["games_mapped"] <= record["games"] - scope["invalid_ids"]
    assert stats["competitive_wins"] <= scope["evaluated_wins"] <= record["wins"]
    assert scope["frontier"] <= scope["eligible"] <= scope["evaluated_wins"]
    assert scope["rate_games"] <= scope["evaluated"]
    assert len({g["id"] for g in scope["missing_path_games"]}) == scope["missing_paths"]
    assert scope["twin_probes"] <= scope["shortlisted"]
    assert scope["repertoire_rows"] == len(audit["repertoire"])
    assert scope["output_limit"] == limit
    for key, total in (("candidates", "eligible"), ("pareto_frontier", "frontier")):
        rows = audit[key]
        assert len({r["id"] for r in rows}) == len(rows) == min(scope[total], limit)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("names", nargs="+")
    parser.add_argument("--limit", type=int, default=60)
    parser.add_argument("--capture", type=Path, help="Optional directory for local browser replay")
    args = parser.parse_args()
    exe = os.environ["LAPLACE_LPM"]
    for i, name in enumerate(args.names):
        print(name, flush=True)
        profile = call(exe, "chess_player", name=name, limit=25, offset=0)
        replay = call(exe, "chess_game", id=profile["games"][0]["id"]) if profile["games"] else None
        audit = call(exe, "chess_player_audit", name=name, limit=args.limit)
        check(profile, audit, args.limit)
        if args.capture:
            args.capture.mkdir(parents=True, exist_ok=True)
            (args.capture / f"career-{i}.json").write_text(
                json.dumps(dict(profile=profile, replay=replay, audit=audit)), encoding="utf-8")


if __name__ == "__main__":
    main()
