#!/usr/bin/env python3
"""Package and exercise the modular MCP and Engine from a declared installation."""
import argparse
from contextlib import contextmanager
import hashlib
import importlib.util
import inspect
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import subprocess
import tempfile
import time
import urllib.error
import urllib.request


CONTROLLER = 'libexec/laplace-mcp-deployment.py'
BUILD_CACHE_SCHEMA = 'laplace.modular-build/v1'


@contextmanager
def build_cache_lock(root):
    # Packaging is Linux-only. Keep the protocol helpers importable on Windows.
    import fcntl
    root = Path(root)
    if not root.is_absolute() or root == Path('/') or any(p.is_symlink() for p in (root, *root.parents)):
        raise ValueError('Build cache must be an absolute, unlinked directory')
    root.mkdir(parents=True, exist_ok=True)
    lock_path = root / '.package.lock'
    if lock_path.is_symlink():
        raise ValueError('Build cache lock must not be a link')
    descriptor = os.open(lock_path, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW, 0o660)
    with os.fdopen(descriptor, 'a') as lock:
        if os.fstat(lock.fileno()).st_uid == os.geteuid():
            os.fchmod(lock.fileno(), 0o660)
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError as error:
            raise ValueError('Another modular package build owns ' + str(root)) from error
        yield


def prune_build_cache(root, current, keep=3):
    """Under build_cache_lock, retain the current build and the newest other builds."""
    root, current = Path(root), Path(current)
    if (keep < 1 or not root.is_absolute() or root == Path('/')
            or any(p.is_symlink() for p in (root, *root.parents))
            or current.parent != root or not current.is_dir() or current.is_symlink()):
        raise ValueError('Invalid build cache retention boundary')
    candidates = []
    for path in root.iterdir():
        if path.is_symlink() or not path.is_dir() or not re.fullmatch(r'[0-9a-f]{64}', path.name):
            continue
        marker = path / 'build-cache.json'
        if marker.is_symlink() or not marker.is_file():
            continue
        try:
            receipt = json.loads(marker.read_text())
        except (ValueError, OSError):
            continue
        if receipt.get('schema') == BUILD_CACHE_SCHEMA and receipt.get('identity') == path.name:
            candidates.append((marker.stat().st_mtime_ns, path))
    others = sorted((entry for entry in candidates if entry[1] != current), reverse=True)
    removed = []
    for _, path in others[max(0, keep - 1):]:
        if path.resolve().parent != root.resolve():
            raise ValueError('Build cache entry escaped its directory: ' + str(path))
        receipt = json.loads((path / 'build-cache.json').read_text())
        revisions = receipt.get('revisions')
        if not isinstance(revisions, dict) or not revisions:
            continue
        clean = True
        for repo, revision in revisions.items():
            if not re.fullmatch(r'Laplace-[A-Za-z0-9_.-]+', repo):
                clean = False
                break
            source = path / 'sources' / repo
            if source.is_symlink() or not (source / '.git').is_dir():
                clean = False
                break
            command = ['git', '--no-optional-locks', '-c', 'safe.directory=' + str(source), '-C', source]
            try:
                if (run([*command, 'rev-parse', 'HEAD'], capture_output=True).stdout.strip() != revision
                        or run([*command, 'status', '--porcelain'], capture_output=True).stdout.strip()):
                    clean = False
                    break
            except (OSError, subprocess.CalledProcessError):
                clean = False
                break
        if not clean:
            continue
        shutil.rmtree(path)
        removed.append(path.name)
    return removed


class PackageUpgradeRequired(ValueError):
    """An older package lacks the code needed to operate its own protocol."""


def run(args, **kwargs):
    kwargs.setdefault('check', True)
    kwargs.setdefault('text', True)
    return subprocess.run([str(v) for v in args], **kwargs)


def digest(path):
    value = hashlib.sha256()
    with Path(path).open('rb') as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b''):
            value.update(block)
    return value.hexdigest()


def atomic_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode='w', dir=path.parent, delete=False) as stream:
        os.fchmod(stream.fileno(), 0o644)
        json.dump(value, stream, indent=2)
        stream.write('\n')
        name = stream.name
    os.replace(name, path)


def load(path):
    value = json.loads(Path(path).read_text())
    if value.get('schema') != 'laplace.modular-installation/v1':
        raise ValueError('Unknown modular installation schema')
    for key in ('source', 'build', 'prefix', 'state', 'tier0', 'flags', 'highway', 'grammars', 'ucd'):
        item = value[key]
        if not isinstance(item, str) or not Path(item).is_absolute() or '..' in Path(item).parts or any(c in item for c in '\n\r\0'):
            raise ValueError('Invalid absolute installation path: ' + key)
    for key in ('threads', 'build_jobs', 'http_port', 'connection_limit'):
        if type(value[key]) is not int or value[key] <= 0:
            raise ValueError('Invalid installation allocation: ' + key)
    if value['bind'] != '127.0.0.1' or value['http_port'] > 65535:
        raise ValueError('The modular backend requires a loopback listener behind its authenticated gateway')
    return value


def runtime_environment(config, release):
    # Explicit installation state, independent of the builder's shell and checkout.
    return {
        'PATH': '/usr/local/bin:/usr/bin:/bin', 'LANG': 'C.UTF-8',
        'LAPLACE_CONNINFO': config['connection'],
        'LAPLACE_TIER0': str(Path(release) / 'share/prepared/tier0.bin'),
        'LAPLACE_FLAGS': str(Path(release) / 'share/prepared/tier0.flags'),
        'LAPLACE_HIGHWAY': str(Path(release) / 'share/prepared/tier0.highway'),
        'LAPLACE_GRAMMARS': str(Path(release) / 'share/grammars'),
        'LAPLACE_UCD': config['ucd'], 'LAPLACE_WORK': config['state'],
        'LAPLACE_ENGINE': str(Path(release) / 'bin/laplace'),
        'LAPLACE_RECIPES': str(Path(release) / 'share/recipes'),
        'LAPLACE_MANIFEST': str(Path(release) / 'share/manifest'),
        'LAPLACE_FIRMWARE': str(Path(release) / 'share/firmware/program.firmware'),
        'LAPLACE_MCP_HOST': config['bind'], 'LAPLACE_MCP_PORT': str(config['http_port']),
        'OMP_NUM_THREADS': str(config['threads']), 'MKL_NUM_THREADS': '1',
        'LAPLACE_BATCH_MB': str(config['batch_mb']),
        # Application database holding durable app.ingest_runs / app.ingest_run_events for ingest_status.
        **({'LAPLACE_INGEST_APP_DATABASE': config['journal_database']} if config.get('journal_database') else {}),
        **({'LAPLACE_JOURNAL_CONNINFO': config['journal_connection']} if config.get('journal_connection') else {}),
    }


def prepare_runtime_lease(stage):
    """Native processes hold a shared lease from configuration through exit."""
    lease = stage / '.runtime-lease'
    lease.touch(exist_ok=False)
    lease.chmod(0o444)


def verify_bundle(stage):
    """Reject an executable that selects ambient resources or cannot hold its own lease."""
    import fcntl
    for name in ('laplace', 'lpm'):
        result = subprocess.run([stage / 'bin' / name, '--where'], text=True, capture_output=True,
                                timeout=15, env={'PATH': '/usr/bin:/bin', 'LANG': 'C.UTF-8'})
        if result.returncode:
            raise ValueError(f'{name} bundle discovery failed: {result.stderr.strip()}')
        state = json.loads(result.stdout)
        with (stage / '.runtime-lease').open() as lease:
            fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
            blocked = subprocess.run([stage / 'bin' / name, '--where'], capture_output=True, timeout=15,
                                     env={'PATH': '/usr/bin:/bin', 'LANG': 'C.UTF-8'})
            if blocked.returncode != 2 or b'runtime lease' not in blocked.stderr:
                raise ValueError(f'{name} ignored an exclusive retirement lock')
        if state['implementation'] != name or Path(state['bundle_root']).resolve() != stage.resolve():
            raise ValueError(f'{name} did not discover the staged package')
        for key, relative in (('tier0', 'prepared/tier0.bin'), ('flags', 'prepared/tier0.flags'),
                              ('highway', 'prepared/tier0.highway'), ('chess', 'prepared/tier0.chess'),
                              ('manifest', 'manifest'), ('recipes', 'recipes'), ('grammars', 'grammars'),
                              ('firmware', 'firmware/program.firmware')):
            if Path(state['resolved'][key]).resolve(strict=True) != (stage / 'share' / relative).resolve(strict=True):
                raise ValueError(f"{name} selected another {key} resource: {state['resolved'][key]}")


def package(config, output, clean_build=False):
    if os.geteuid() == 0:
        raise ValueError('Build and package as the declared deployment operator, never root')
    os.umask(0o002)
    with build_cache_lock(config['build']):
        _package(config, output, clean_build)


def package_resources(config, source, stage, recipe_grammars=None):
    """Use Operations' shared immutable file store, never serving build outputs."""
    spec = importlib.util.spec_from_file_location('artifact_store', source / 'Laplace-Operations/installation/artifact_store.py')
    artifacts = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(artifacts)
    store = Path(config['prefix']) / 'assets'
    with artifacts.store_lock(store):
        for owner, directory in (('Laplace-Engine', 'recipes'), ('Laplace-Engine', 'firmware'), ('Laplace-Native', 'manifest')):
            root = source / owner / directory
            for relative, expected in artifacts.files(root).items():
                if directory == 'recipes' and relative.startswith('formats/grammars/'):
                    continue
                artifacts.materialize_file(root / relative, stage / 'share' / directory / relative, store, expected)
        for key, name in (('tier0', 'tier0.bin'), ('flags', 'tier0.flags'), ('highway', 'tier0.highway')):
            artifacts.materialize_file(config[key], stage / 'share/prepared' / name, store)
        artifacts.materialize_file(config['flags'] + '.layout', stage / 'share/prepared/tier0.flags.layout', store)
        grammars = artifacts.grammar_inputs(config['grammars'], recipe_grammars)
        if (source / 'Laplace-Engine/recipes/pdf.recipe').is_file() and not {
                'pdfium.so', 'pdfium-LICENSES.txt'} <= grammars.keys():
            raise ValueError('PDF recipe requires PDFium with redistribution notices')
        for grammar in grammars.values():
            artifacts.materialize_file(grammar, stage / 'share/grammars' / grammar.name, store)


def verify_frozen_manifest(config, stage, environment):
    executable = stage / 'bin/laplace'
    environment = dict(environment, LAPLACE_TIER0=str(stage / 'share/prepared/tier0.bin'),
                       LAPLACE_MANIFEST=str(stage / 'share/manifest'),
                       LAPLACE_CONNINFO='host=127.0.0.1 port=1 connect_timeout=1 dbname=unused')
    with tempfile.TemporaryDirectory(prefix='.highway-', dir=stage) as temporary:
        generated = Path(temporary) / 'highway.bin'
        run([executable, 'highway', '-o', generated], env=environment, capture_output=True, timeout=120)
        fingerprints = [run([executable, 'highway', '--fingerprint', '-o', path], env=environment,
                            capture_output=True, timeout=20).stdout.strip()
                        for path in (stage / 'share/prepared/tier0.highway', generated)]
        if fingerprints[0] != fingerprints[1]:
            raise ValueError('Prepared Highway differs from the packaged frozen manifests: ' + ' versus '.join(fingerprints))


def prepare_engine_caches(stage, environment):
    """The chess perf-cache beside the release's tier 0 (share/prepared/tier0.chess, where Engine and the extension's
    laplace.chess look), written by this release's own Engine from the openings source and verified: every dense record
    the law's composition, every position and transition replayed from the standard start. No database is involved,
    and the same Engine, tier 0 and openings give the same bytes, so the package stays content addressed."""
    executable = stage / 'bin/laplace'
    environment = dict(environment, LAPLACE_TIER0=str(stage / 'share/prepared/tier0.bin'),
                       LAPLACE_FLAGS=str(stage / 'share/prepared/tier0.flags'),
                       LAPLACE_HIGHWAY=str(stage / 'share/prepared/tier0.highway'),
                       LAPLACE_RECIPES=str(stage / 'share/recipes'), LAPLACE_GRAMMARS=str(stage / 'share/grammars'),
                       LAPLACE_MANIFEST=str(stage / 'share/manifest'),
                       LAPLACE_CONNINFO='host=127.0.0.1 port=1 connect_timeout=1 dbname=unused')
    environment.pop('LAPLACE_CHESS', None)
    run([executable, 'firmware', '--operation', 'pull', '--firmware', stage / 'share/firmware/program.firmware',
         '--routes', stage / 'share/prepared/tier0.routes'], env=environment, capture_output=True, timeout=120)
    target = stage / 'share/prepared/tier0.chess'
    run([executable, 'chess', '-o', target, 'openings'], env=environment, capture_output=True, timeout=600)
    run([executable, 'chess', '-o', target, '--verify'], env=environment, capture_output=True, timeout=600)


def synchronize_sources(source, snapshot, revisions):
    """Keep one clean, detached source tree per repository under the build lock."""
    source, snapshot = Path(source), Path(snapshot)
    if not snapshot.is_absolute() or any(path.is_symlink() for path in (snapshot, *snapshot.parents)):
        raise ValueError('Build source snapshots need an absolute, unlinked root')
    if any(not re.fullmatch(r'Laplace-[A-Za-z0-9_.-]+', repo) or not re.fullmatch('[0-9a-f]{40}', revision)
           for repo, revision in revisions.items()):
        raise ValueError('Invalid source snapshot revision selection')
    snapshot.mkdir(parents=True, exist_ok=True)
    for repo, revision in revisions.items():
        destination = snapshot / repo
        existed = destination.exists()
        if destination.is_symlink():
            raise ValueError('Build source snapshot must not be a link: ' + repo)
        if not existed:
            run(['git', 'clone', '--quiet', '--shared', '--dissociate', '--no-checkout', source / repo, destination])
        git = ['git', '-c', 'safe.directory=' + str(destination), '-C', destination]
        if run([*git, 'status', '--porcelain'], capture_output=True).stdout.strip():
            # --no-checkout has no working tree yet; inspect existing trees only.
            if existed:
                raise ValueError('Build source snapshot was modified: ' + repo)
        if existed and run([*git, 'symbolic-ref', '-q', 'HEAD'], capture_output=True, check=False).returncode == 0:
            raise ValueError('Build source snapshot has an attached branch: ' + repo)
        current = run([*git, 'rev-parse', 'HEAD'], capture_output=True).stdout.strip()
        if not existed or current != revision:
            if run([*git, 'cat-file', '-e', revision + '^{commit}'], capture_output=True, check=False).returncode:
                run([*git, 'fetch', '--quiet', '--no-tags', '--update-shallow', source / repo, revision])
            run([*git, 'checkout', '--quiet', '--detach', revision])
            run([*git, 'clean', '-fdq'])
        if run([*git, 'status', '--porcelain'], capture_output=True).stdout.strip():
            raise ValueError('Build source snapshot was modified: ' + repo)
    return snapshot


def toolchain_context(source, environment):
    operations = source / 'Laplace-Operations'
    files = {path.relative_to(operations).as_posix(): digest(path)
             for path in (operations / 'toolchain').rglob('*') if path.is_file() and path.suffix in ('.cmake', '.tsv')}
    files['dependencies.tsv'] = digest(operations / 'dependencies.tsv')
    compilers = {}
    for name in ('icx', 'icpx'):
        executable = shutil.which(name, path=environment.get('PATH'))
        if not executable:
            raise ValueError('The declared compiler is absent: ' + name)
        compilers[name] = dict(path=executable, sha256=digest(executable),
                               version=run([executable, '--version'], capture_output=True, env=environment).stdout)
    variables = {name: environment.get(name, '') for name in
                 ('CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'MKLROOT', 'TBBROOT', 'ICU_ROOT',
                  'LAPLACE_DEPS', 'LAPLACE_PG_DIR', 'LAPLACE_ICU_DIR', 'LAPLACE_ONEAPI')}
    return hashlib.sha256(json.dumps(dict(schema=1, files=files, compilers=compilers, environment=variables), sort_keys=True).encode()).hexdigest()


def _package(config, output, clean_build=False):
    source, build, prefix = (Path(config[k]) for k in ('source', 'build', 'prefix'))
    revisions = {}
    for repo in ('Laplace-MCP', 'Laplace-Engine', 'Laplace-Native', 'Laplace-Operations'):
        checkout = source / repo
        if run(['git', '-C', checkout, 'status', '--porcelain', '--untracked-files=normal'], capture_output=True).stdout.strip():
            raise ValueError('Commit the selected source before packaging: ' + repo)
        revisions[repo] = run(['git', '-C', checkout, 'rev-parse', 'HEAD'], capture_output=True).stdout.strip()
    build_identity = hashlib.sha256(json.dumps({'source': str(source.resolve()), 'builder': os.geteuid(), 'revisions': revisions}, sort_keys=True).encode()).hexdigest()
    # Source revisions select what to compile, not a new copy of every build
    # tree. Ninja sees only changed files in this stable, locked profile.
    build = build / 'incremental'
    snapshot = synchronize_sources(source, build / 'sources', revisions)
    atomic_json(build / 'build-cache.json', {'schema': BUILD_CACHE_SCHEMA, 'identity': build_identity,
                                           'revisions': revisions})
    source = snapshot
    client_controller = source / 'Laplace-Operations/installation/client.py'
    spec = importlib.util.spec_from_file_location('laplace_packaged_client', client_controller)
    client_api = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(client_api)
    if not callable(getattr(client_api, 'run_client', None)):
        raise ValueError('Selected Operations does not provide the packaged client interface')
    inspect.signature(client_api.run_client).bind(Path('/client.json'), release=Path('/release'))
    environment = dict(os.environ, LAPLACE_SRC=str(source), LAPLACE_BUILD=str(build),
                       LAPLACE_OPERATIONS=str(source / 'Laplace-Operations'),
                       LAPLACE_CONNINFO='', OMP_NUM_THREADS=str(config['threads']), MKL_NUM_THREADS='1')
    recipe_grammars = build / 'grammars'
    environment['LAPLACE_GRAMMARS'] = str(recipe_grammars)
    run(['bash', source / 'Laplace-Engine/tools/build_grammars.sh',
         source / 'Laplace-Engine/recipes/formats/grammars', recipe_grammars], env=environment)
    release_root = prefix / 'releases'
    # Setup provisions a shared setgid prefix. Existing release directories may
    # belong to the operator; a group-authorized runner can publish there but
    # cannot chmod another user's directory. New directories inherit its group.
    release_root.mkdir(parents=True, exist_ok=True)
    # Native's paths/flags consume the selected Operations configuration. The caller
    # supplies the toolchain session; service processes never inherit that session.
    with tempfile.TemporaryDirectory(prefix='.package-', dir=release_root) as temporary:
        stage = Path(temporary) / 'root'
        tree = build / 'runtime'
        context = toolchain_context(source, environment)
        context_file = build / 'toolchain-context.json'
        previous = json.loads(context_file.read_text()) if context_file.exists() else {}
        # Native and the Engine once per revision, each installed as its CMake package (Operations' package.sh: the
        # Engine's keyed by the Native package it was built against); the service links the Engine's reader and the
        # release carries the Engine's program beside lpm.
        def package(name, repository, *settings):
            prefix = run(['bash', source / 'Laplace-Operations/package.sh', name, source / repository, *settings],
                         env=environment, stdout=subprocess.PIPE).stdout.strip().splitlines()[-1]
            return Path(prefix)
        native_dir = package('laplace-native', 'Laplace-Native', 'LAPLACE_NATIVE_TESTS=OFF') / 'lib/cmake/LaplaceNative'
        engine_dir = package('laplace-engine', 'Laplace-Engine', f'LaplaceNative_DIR={native_dir}',
                             'LAPLACE_INSTALL_RECIPE_RESOURCES=OFF', 'LAPLACE_CONNINFO=') / 'lib/cmake/LaplaceEngine'
        run(['cmake', '-S', source / 'Laplace-MCP', '-B', tree, '-G', 'Ninja',
             '-DCMAKE_C_COMPILER=icx', '-DCMAKE_CXX_COMPILER=icpx',
             '-DCMAKE_BUILD_TYPE=RelWithDebInfo', '-DCMAKE_INSTALL_LIBDIR=lib',
             f'-DLaplaceNative_DIR={native_dir}', f'-DLaplaceEngine_DIR={engine_dir}',
             '-DLAPLACE_INSTALL_ENGINE=ON', '-DLAPLACE_CONNINFO='], env=environment)
        if clean_build or previous.get('fingerprint') != context:
            run(['cmake', '--build', tree, '--target', 'clean'], env=environment)
        atomic_json(context_file, {'fingerprint': context})
        run(['cmake', '--build', tree, '--parallel', config['build_jobs'], '--target',
             'lpm_program', 'lpm_lib'], env=environment)
        run(['cmake', '--install', tree, '--prefix', stage], env=environment)
        controller = stage / CONTROLLER
        controller.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / 'Laplace-MCP/deployment.py', controller)
        shutil.copyfile(client_controller, stage / 'libexec/laplace-client.py')
        package_resources(config, source, stage, recipe_grammars)
        dependencies = {}
        for relative in ('bin/lpm', 'bin/laplace', 'lib/liblpm.so'):
            report = run(['ldd', stage / relative], capture_output=True).stdout
            if 'not found' in report:
                raise ValueError('Unresolved runtime dependency: ' + relative)
            for line in report.splitlines():
                fields = line.split()
                if '=>' in fields and len(fields) >= 3 and fields[2].startswith('/'):
                    dependency = Path(fields[2]).resolve()
                    if not dependency.is_relative_to(stage):
                        dependencies[fields[2]] = digest(dependency)
        verify_frozen_manifest(config, stage, environment)
        prepare_engine_caches(stage, environment)
        prepare_runtime_lease(stage)
        verify_bundle(stage)
        files = {str(p.relative_to(stage)): digest(p) for p in sorted(stage.rglob('*')) if p.is_file()}
        receipt = {'schema': 'laplace.modular-package/v1', 'revisions': revisions,
                   'files': files, 'host_dependencies': dependencies, 'runtime_lease': 'flock-v1',
                   'native_config': 'laplace.config/v1'}
        identity = hashlib.sha256(json.dumps(receipt, sort_keys=True).encode()).hexdigest()
        release = release_root / identity
        if release.exists():
            verify_package(release)
        else:
            atomic_json(stage / 'package.json', receipt)
            stage.rename(release)
        atomic_json(output, {'release': str(release), 'package_id': identity, 'revisions': revisions})
    removed = prune_build_cache(build.parent, build)
    if removed:
        print('Removed ' + str(len(removed)) + ' expired modular build caches', flush=True)


def verify_package(release):
    release = Path(release)
    receipt = json.loads((release / 'package.json').read_text())
    if receipt.get('schema') != 'laplace.modular-package/v1':
        raise ValueError('Unknown package schema')
    identity = hashlib.sha256(json.dumps(receipt, sort_keys=True).encode()).hexdigest()
    if release.name != identity:
        raise ValueError('Package identity differs')
    for relative, expected in receipt['files'].items():
        path = release / relative
        if not path.resolve().is_relative_to(release.resolve()) or digest(path) != expected:
            raise ValueError('Package file differs: ' + relative)
    for path, expected in receipt['host_dependencies'].items():
        if digest(path) != expected:
            raise ValueError('Installed dependency differs: ' + path)
    if CONTROLLER not in receipt['files']:
        raise PackageUpgradeRequired('Modular package lacks its deployment controller; rebuild a compatible release')
    required = {'share/prepared/tier0.bin', 'share/prepared/tier0.flags', 'share/prepared/tier0.flags.layout',
                'share/prepared/tier0.highway', 'share/prepared/tier0.chess', 'share/prepared/tier0.routes', 'share/manifest/banks.tsv',
                'share/firmware/program.firmware',
                'libexec/laplace-client.py'}
    if not required.issubset(receipt['files']) or not any(name.startswith('share/grammars/') and name.endswith('.so') for name in receipt['files']):
        raise PackageUpgradeRequired('Modular package lacks its immutable runtime resources; rebuild a compatible release')
    if any(name.startswith('share/recipes/formats/grammars/') for name in receipt['files']):
        raise PackageUpgradeRequired('Modular package still carries grammar build sources; rebuild the runtime resource closure')
    return receipt


def service_token(config):
    """The installed listener's token: LAPLACE_MCP_TOKEN, else the file setup made beside the environment file."""
    value = os.environ.get('LAPLACE_MCP_TOKEN', '')
    if not value:
        path = Path(config.get('token_file') or Path(config['environment_file']).parent / 'secrets/modular-mcp.env')
        if not path.is_file():
            raise ValueError('The listener token is absent; setup makes it: ' + str(path))
        for line in path.read_text().splitlines():
            if line.startswith('LAPLACE_MCP_TOKEN='):
                value = line.partition('=')[2].strip().strip('"\'')
                break
    if len(value) < 32 or any(c.isspace() for c in value):
        raise ValueError('The listener token is malformed')
    return value


def request(base, path, data=None, token=None, timeout=30):
    headers = {'Content-Type': 'application/json'}
    if token:
        headers['Authorization'] = 'Bearer ' + token
    req = urllib.request.Request(base + path, data=None if data is None else json.dumps(data).encode(), headers=headers)
    with urllib.request.urlopen(req, timeout=timeout) as response:
        if response.status != 200:
            raise ValueError('Unexpected service status: ' + str(response.status))
        return json.load(response)


def refused(base, path, data, token):
    try:
        request(base, path, data, token)
    except urllib.error.HTTPError as error:
        try:
            return error.code == 401
        finally:
            error.close()
    return False


def verify_http(base, token):
    # The listener refuses a caller without the token, and one with another, before anything it serves.
    for path, data in (('/v1/surface', None), ('/mcp', {'jsonrpc': '2.0', 'id': 1, 'method': 'tools/list'})):
        if not refused(base, path, data, None) or not refused(base, path, data, 'x' * 64):
            raise ValueError('The listener served a request without its token: ' + path)
    surface = request(base, '/v1/surface', token=token)
    if surface.get('service') != 'Laplace-MCP':
        raise ValueError('Listener is not the modular MCP service')
    search = request(base, '/v1/search', {'input': 'Sherlock Holmes'}, token)
    if not all(isinstance(search.get(k), list) for k in ('physicality', 'claims', 'occurrences', 'attestations', 'constituents')):
        raise ValueError('Database search did not return its typed result collections')
    if not search['constituents']:
        raise ValueError('Configured knowledge did not resolve the declared installation readback')
    initialized = request(base, '/mcp', {'jsonrpc': '2.0', 'id': 1, 'method': 'initialize',
        'params': {'protocolVersion': '2025-11-25', 'capabilities': {}, 'clientInfo': {'name': 'installation', 'version': '1'}}}, token)
    if 'result' not in initialized or initialized['result'].get('serverInfo', {}).get('name') != 'laplace':
        raise ValueError('MCP initialization failed')
    engine = {}
    for operation, arguments in (
        ('text', {'input': 'Sherlock Holmes'}),
        ('hop', {'input': 'Sherlock Holmes'}),
        ('translate', {'input': 'dog', 'from': 'en', 'to': 'de'}),
        ('degrees', {'input': 'Sherlock Holmes', 'other': 'Sherlock Holmes'}),
        ('pull', {'input': 'Sherlock Holmes'}),
    ):
        try:
            result = request(base, '/v1/' + operation, arguments, token)
        except urllib.error.HTTPError as error:
            # Keep the failing operator and its native diagnostic. Never
            # copy raw request headers, connection strings or HTML into CI.
            with error:
                try:
                    payload = json.load(error)
                except (ValueError, UnicodeError):
                    payload = {}
            detail = str(payload.get('detail', '')) if isinstance(payload, dict) else ''
            if token:
                detail = detail.replace(token, '[redacted]')
            if re.search(r'(?i)(?:password|secret|bearer|token|postgres(?:ql)?://|(?:user|host|dbname)\s*=)', detail):
                detail = '[connection details withheld]'
            raise ValueError(f'Engine readback {operation} returned HTTP {error.code}: '
                             + ' '.join(detail.split())[:512]) from None
        if result.get('exit') != 0 or not isinstance(result.get('log'), str) or not result['log']:
            raise ValueError('Installed Engine operation failed: ' + operation)
        engine[operation] = {'exit': result['exit'], 'output_bytes': len(result['log'].encode())}
    return {'surface': 'passed', 'database_search': {k: len(search[k]) for k in ('physicality', 'claims', 'occurrences', 'attestations', 'constituents')},
            'mcp_initialize': 'passed', 'unauthenticated': 'refused', 'engine_operations': engine,
            'scope': 'Installed protocol, Engine operations and selected native/database readback; no ingestion or whole-product capability claim'}


@contextmanager
def candidate_listener(command, environment, work, timeout=10):
    """Own one candidate process through authenticated verification and teardown."""
    environment = dict(environment)
    token = secrets.token_hex(32)
    environment['LAPLACE_MCP_TOKEN'] = token
    with socket.socket() as reservation:
        reservation.bind(('127.0.0.1', 0))
        port = reservation.getsockname()[1]
    base = 'http://127.0.0.1:' + str(port)
    with tempfile.TemporaryFile(mode='w+', encoding='utf-8', errors='replace') as log:
        process = subprocess.Popen([*[str(item) for item in command], 'serve', '127.0.0.1', str(port)],
                                   env=environment, cwd=work, stdout=log, stderr=log)

        def failure(message):
            log.seek(0, os.SEEK_END)
            log.seek(max(0, log.tell() - 8192))
            detail = log.read()
            for value in (token, environment.get('LAPLACE_CONNINFO')):
                if value:
                    detail = detail.replace(value, '[redacted]')
            return ValueError(f'{message} (exit={process.poll()}): ' + detail.strip())

        try:
            deadline = time.monotonic() + timeout
            while True:
                if process.poll() is not None:
                    raise failure('Candidate service exited before accepting requests')
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise failure('Candidate service startup timed out')
                try:
                    if request(base, '/health', timeout=min(.2, remaining)) != {'ok': True}:
                        raise failure('Candidate service returned an invalid health response')
                    break
                except urllib.error.HTTPError as error:
                    error.close()
                    raise failure('Candidate service refused its health request') from None
                except (urllib.error.URLError, TimeoutError, ConnectionError):
                    time.sleep(min(.1, max(0, deadline - time.monotonic())))
            yield base, token
        finally:
            if process.poll() is None:
                process.terminate()
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


def probe(config, release):
    verify_package(release)
    environment = runtime_environment(config, release)
    command = [Path(release) / 'bin/lpm']
    run([*command, 'check'], env=environment, cwd=config['state'])
    with candidate_listener(command, environment, config['state']) as (base, token):
        return verify_http(base, token)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('operation', choices=('package', 'probe', 'verify'))
    parser.add_argument('--config', required=True)
    parser.add_argument('--release')
    parser.add_argument('--output', required=True)
    parser.add_argument('--clean-build', action='store_true', help='Recompile native targets before packaging')
    args = parser.parse_args()
    config = load(args.config)
    if args.operation == 'package':
        package(config, args.output, args.clean_build)
    else:
        release = Path(args.release) if args.release else (Path(config['prefix']) / 'current').resolve()
        verify_package(release)
        result = probe(config, release) if args.operation == 'probe' else verify_http('http://' + config['bind'] + ':' + str(config['http_port']), service_token(config))
        atomic_json(args.output, result)


if __name__ == '__main__':
    main()
