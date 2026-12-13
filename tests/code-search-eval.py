#!/usr/bin/env python3
"""The code_search retrieval eval: ten questions an agent asks of the Laplace repositories, each with
the file that answers it. Each is asked through lpm mcp, which answers from the database's ingest of the
workspace (LAPLACE_CONNINFO; LAPLACE_CODE_SOURCE names its witness), and hit@1, @5, @10, mean reciprocal rank
at 10, and median latency are reported, for each scope asked. Run it where the database holds the workspace-code
ingest; it says so and stops where it does not.
  tests/code-search-eval.py path/to/lpm [--min-mrr X] [--scope all,code] [--explain FILE]
"""
import argparse, json, os, statistics, subprocess, sys, time

HISTORICAL = [
    ("retry with exponential backoff when the database connection drops", "Laplace/app/Laplace.Substrate/Ingestion/TransientErrorRetryPolicy.cs"),
    ("where are source keys mapped to their ingest command", "Laplace/app/Laplace.Cli/IngestDispatchTable.cs"),
    ("walk up the container index from claims to the trunks that hold them", "Laplace-Engine/src/walk.c"),
    ("Glicko rating update of a claim's standing from a witness's series", "Laplace-Native/src/consensus.c"),
    ("score documents against a query by the containment weight of the terms each holds", "Laplace-MCP/native/api_search.c"),
    ("turn a tree-sitter syntax tree into the file tree the recipe lays out", "Laplace-Engine/src/structure.c"),
    ("reconnect the lichess game stream after an empty response with capped backoff", "Laplace/app/Laplace.Chess/Service/LichessGameStream.cs"),
    ("diagnose who holds the measurement lane advisory lock", "Laplace/app/Laplace.Substrate/Crud/Npgsql/AdvisoryTxLock.cs"),
    ("decide whether a deployment drops and reseeds the database", "Laplace-Operations/seed-stamp.sh"),
    ("discrete Frechet distance between two trajectories of 4D coordinates", "Laplace-Native/src/geom4d.c"),
]

# Retain the earlier benchmark verbatim. Its removed services and pre-split
# paths are unsuitable targets for a current workspace reading.
CURRENT = [
    ("how are a user and session composed into a persistent session handle", "Laplace-Engine/src/forward/program_session.c"),
    HISTORICAL[1],
    (HISTORICAL[2][0], "Laplace-postgres/src/provenance.c"),
    (HISTORICAL[3][0], "Laplace-Native/src/consensus/consensus.c"),
    HISTORICAL[4],
    (HISTORICAL[5][0], "Laplace-Engine/src/ingest/recipe_decompose.c"),
    HISTORICAL[6],
    ("which files contain all of the matched terms under a witness trunk", "Laplace-postgres/src/frontier_gin_held.c"),
    HISTORICAL[8],
    (HISTORICAL[9][0], "Laplace-Native/src/geom/geom4d.c"),
]


def answers(path, target):
    """A hit is the target when its path ends in the target's path in its repository, under that repository."""
    p = path.replace('\\', '/')
    repo, rel = target.split('/', 1)
    return p.endswith('/' + target) or p == target or (p.endswith('/' + rel) and ('/' + repo + '/' in '/' + p))


class McpSession:
    def __init__(self, lpm):
        self.proc = subprocess.Popen(
            [lpm, 'mcp'],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding='utf-8',
            bufsize=1,
        )
        self.req_id = 0
        self._send({'jsonrpc': '2.0', 'id': 0, 'method': 'initialize', 'params': {}})
        self._recv()

    def _send(self, msg):
        self.proc.stdin.write(json.dumps(msg) + '\n')
        self.proc.stdin.flush()

    def _recv(self):
        while True:
            line = self.proc.stdout.readline()
            if not line:
                err = self.proc.stderr.read() if self.proc.stderr else ''
                raise SystemExit('code-search-eval: no answer: ' + err[-2000:])
            line = line.strip()
            if line:
                return json.loads(line)

    def ask(self, query, scope, explain=False):
        self.req_id += 1
        args = {'query': query, 'limit': 10, 'scope': scope}
        if explain:
            args['explain'] = True
        t = time.time()
        self._send({'jsonrpc': '2.0', 'id': self.req_id, 'method': 'tools/call',
                    'params': {'name': 'code_search', 'arguments': args}})
        resp = self._recv()
        ms = (time.time() - t) * 1000
        r = resp['result']
        if r.get('isError'):
            raise SystemExit('code-search-eval: ' + r['content'][0]['text'])
        out = json.loads(r['content'][0]['text'])
        return out, out.get('ms', ms)

    def close(self):
        if self.proc.poll() is None:
            try:
                self.proc.stdin.close()
                self.proc.wait(timeout=5)
            except Exception:
                self.proc.kill()


def file_rank(hits, target):
    files = []
    for h in hits:
        if h['path'] not in files:
            files.append(h['path'])
        if len(files) > 10:
            return None
        if answers(h['path'], target):
            return len(files)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('lpm')
    ap.add_argument('--suite', choices=['current', 'historical'], default='current')
    ap.add_argument('--min-mrr', type=float, default=None, help='fail when the last scope scores below this')
    ap.add_argument('--scope', default='all', help='scopes to compare (all, code, docs)')
    ap.add_argument('--explain', help='write every candidate here (the last scope)')
    a = ap.parse_args()
    queries = CURRENT if a.suite == 'current' else HISTORICAL
    print(f'code-search-eval suite={a.suite}', flush=True)
    if not os.environ.get('LAPLACE_CONNINFO'):
        print('code-search-eval: LAPLACE_CONNINFO names no database (one holding the workspace-code ingest)', file=sys.stderr)
        return 2
    scopes = [f for f in a.scope.split(',') if f]
    table, summary, explained = [], {}, {}
    incomplete = 0
    sess = McpSession(a.lpm)
    try:
        probe, _ = sess.ask(queries[0][0], scopes[0])
        if not probe.get('witnesses'):
            print('code-search-eval: the database holds no witness named ' + repr(probe.get('source')), file=sys.stderr)
            return 2
        for f in scopes:
            ranks, lat = [], []
            for q, target in queries:
                o, ms = sess.ask(q, f, explain=bool(a.explain) and f == scopes[-1])
                if a.explain and f == scopes[-1]:
                    explained[q] = o
                incomplete += int(bool(o.get('incomplete', o.get('cut'))))
                hits = o['hits']
                ranks.append(file_rank(hits, target))
                lat.append(ms)
            summary[f] = {'hit@1': sum(r == 1 for r in ranks), 'hit@5': sum(1 for r in ranks if r and r <= 5),
                          'hit@10': sum(1 for r in ranks if r), 'mrr': round(sum(1 / r for r in ranks if r) / len(ranks), 3),
                          'median_ms': round(statistics.median(lat))}
            table.append(ranks)
    finally:
        sess.close()
    print('code-search-eval   ' + '  '.join(f'{f:>8s}' for f in scopes) + '   target')
    for i, (q, target) in enumerate(queries):
        print(f'  {q[:60]:60s} ' + '  '.join(f'{(str(t[i]) if t[i] else "-"):>8s}' for t in table) + '   ' + target)
    for f in scopes:
        print(f'  {f:9s} ' + json.dumps(summary[f]))
    print(f'incomplete searches: {incomplete}/{len(queries)*len(scopes)}')
    if a.explain:
        with open(a.explain, 'w', encoding='utf-8') as s:
            json.dump({'queries': queries, 'answers': explained}, s)
    if a.min_mrr is not None and summary[scopes[-1]]['mrr'] < a.min_mrr:
        print(f'code-search-eval: {scopes[-1]} mean reciprocal rank {summary[scopes[-1]]["mrr"]} is below {a.min_mrr}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
