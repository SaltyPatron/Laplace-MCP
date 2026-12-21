"""Compare live read-only stdio and HTTP turns to the Engine in the project environment."""
import argparse
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory
from types import SimpleNamespace


def check(events):
    names = [e["event"] for e in events]
    if names[-3:] != ["realize", "witness", "work"] or events[-2]["witnessed"] or events[-1]["truncated"]:
        raise ValueError("Incomplete or mutating turn")
    if names.count("resolve") != 1 or names.index("internal") >= names.index("resolve"):
        raise ValueError("Missing firmware or resolution event")
    # Wall time varies between runs. The other counters and all evidence must agree.
    events[-1].pop("wall_us")
    return events


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("lpm", type=Path)
    parser.add_argument("engine", type=Path)
    parser.add_argument("prompts", nargs="*")
    args = parser.parse_args()
    os.environ.update(LAPLACE_LPM=str(args.lpm.resolve()), LAPLACE_ENGINE=str(args.engine.resolve()),
                      PGOPTIONS="-c default_transaction_read_only=on")
    os.environ.setdefault("LAPLACE_ENGINE_SOURCE", str(Path(__file__).resolve().parents[2] / "Laplace-Engine"))
    from deployed import _lpm

    prompts = args.prompts or ["What is the frobnicated zelquat of lightning?",
                               "What is lightning?", "a" + "\u0301" * 4096]
    with TemporaryDirectory() as scratch:
        fixture = SimpleNamespace(scratch=Path(scratch), work=os.environ["LAPLACE_WORK"],
                                  data=os.environ["LAPLACE_DATA"], recipes=os.environ["LAPLACE_RECIPES"])
        with _lpm.Server(fixture, "turn-receipt") as server:
            for i, prompt in enumerate(prompts):
                argv = [args.engine, "turn", "--read", "--seed", "1", "--receipt-stdout", "--", prompt]
                raw = subprocess.run(argv, capture_output=True, encoding="utf-8", check=True).stdout
                expected = check([json.loads(line) for line in raw.split("\n") if line])
                inputs = dict(input=prompt, read=True, receipt=True, seed=1)
                stdio = _lpm.mcp(fixture, "turn", inputs)
                rpc = server.request("/mcp", dict(jsonrpc="2.0", method="tools/call", id=i+1,
                                                  params=dict(name="turn", arguments=inputs)))
                if rpc.get("id") != i+1 or "error" in rpc or rpc["result"].get("isError"):
                    raise ValueError(f"HTTP MCP rejected turn {i}: {rpc}")
                http = json.loads(rpc["result"]["content"][0]["text"])
                for name, payload in (("stdio", stdio), ("http", http)):
                    if payload["exit"] != 0 or check(payload["events"]) != expected:
                        raise ValueError(f"Turn {i} on {name} differs from CLI")
                print(f"PASS CLI, stdio and HTTP, {len(prompt.encode('utf-8'))} bytes, {len(expected)} events, "
                      f"{expected[-1]['db_probes']} probes, {expected[-3]['disposition']}", flush=True)


if __name__ == "__main__":
    main()
