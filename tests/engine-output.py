#!/usr/bin/env python3
"""Compare the HTTP ABI with the matching packaged CLI, with no reachable database."""
import json
import os
import re
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def report_bytes(value):
    # lp_query_text appends the measured duration. Require the complete
    # trailer and final newline, and compare every byte except that duration.
    trailer = re.search(r'\ncomputed in (\d+\.\d{2}) ms, mapping tier 0 included; no database\n\Z', value)
    assert trailer and '\x00' not in value, repr(value[-180:])
    return value[:trailer.start(1)] + value[trailer.end(1):]


binary = Path(sys.argv[1]).resolve(strict=True)
real_engine = Path(sys.argv[2]).resolve(strict=True)
with tempfile.TemporaryDirectory(prefix='laplace-engine-output-') as directory:
    token = 't' * 40
    environment = dict(os.environ, LAPLACE_ENGINE=str(real_engine), MALLOC_PERTURB_='85',
                       LAPLACE_MCP_TOKEN=token, LAPLACE_WORK=directory,
                       LAPLACE_RECIPES=str(Path(__file__).resolve().parents[2] / 'Laplace-Engine' / 'recipes'),
                       LAPLACE_CONNINFO='host=127.0.0.1 port=1 dbname=unavailable connect_timeout=1')
    with socket.socket() as reservation:
        reservation.bind(('127.0.0.1', 0))
        port = reservation.getsockname()[1]
    with tempfile.TemporaryFile(mode='w+') as log:
        process = subprocess.Popen([str(binary), 'serve', '127.0.0.1', str(port)],
                                   env=environment, cwd=directory, stdout=log, stderr=log)
        try:
            for _ in range(100):
                if process.poll() is not None:
                    log.seek(0)
                    raise RuntimeError('Service exited: ' + log.read())
                try:
                    with socket.create_connection(('127.0.0.1', port), timeout=.1):
                        break
                except OSError:
                    time.sleep(.05)
            else:
                raise RuntimeError('Service did not start')
            for value in ('Longer output from the first child process', 'short', 'x', 'café 犬'):
                expected = subprocess.check_output([str(real_engine), 'text', value], env=environment,
                                                   cwd=directory, timeout=20).decode('utf-8')
                assert expected and '\x00' not in expected
                request = urllib.request.Request('http://127.0.0.1:' + str(port) + '/v1/text',
                    data=json.dumps({'input': value}).encode(),
                    headers={'Content-Type': 'application/json', 'Authorization': 'Bearer ' + token})
                with urllib.request.urlopen(request, timeout=10) as response:
                    result = json.load(response)
                if (set(result) != {'exit', 'log'} or result['exit'] != 0 or
                        report_bytes(result['log']) != report_bytes(expected)):
                    raise AssertionError('HTTP report differs from packaged CLI for ' + repr(value) +
                                         ': ' + repr(result)[:200])
            print('HTTP reports match the CLI across four calls, excluding measured durations')
            # An unavailable database must still fail a database-backed read.
            request = urllib.request.Request('http://127.0.0.1:' + str(port) + '/v1/hop',
                data=b'{"input":"x"}', headers={'Content-Type': 'application/json', 'Authorization': 'Bearer ' + token})
            try:
                urllib.request.urlopen(request, timeout=10)
                raise AssertionError('Database read succeeded without a connection')
            except urllib.error.HTTPError as failure:
                assert failure.code == 502 and json.load(failure)['error'] == 'Engine read failed'
            request = urllib.request.Request('http://127.0.0.1:' + str(port) + '/v1/recipe_catalog',
                data=b'{}', headers={'Content-Type': 'application/json', 'Authorization': 'Bearer ' + token})
            with urllib.request.urlopen(request, timeout=30) as response:
                result = json.load(response)
            assert result['exit'] == 0, result
            catalog = json.loads(result['log'])
            declarations = Path(environment['LAPLACE_RECIPES'])
            assert {s['name'] for s in catalog['sources']} == {p.parent.name for p in declarations.glob('*/source')}
            assert len(catalog['formats']) == len(list(declarations.glob('*.recipe')))
            unicode = next(s for s in catalog['sources'] if s['name'] == 'unicode')
            assert 'uca' in unicode['aliases']
            print(f"HTTP recipe catalog: {len(catalog['sources'])} sources and {len(catalog['formats'])} formats; no database")
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
