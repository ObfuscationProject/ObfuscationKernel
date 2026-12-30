"""Object reuse for the hosted GCC models. Always link and run each model."""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zlib


def sha(data):
    return hashlib.sha256(data).hexdigest()


def compiler_tools(cxx, env=None):
    """Include the actual front end and assembler, even behind a retry script."""
    paths = {Path(cxx).resolve()}
    verbose = subprocess.run([cxx, '-v'], capture_output=True, text=True, env=env, check=True)
    driver = re.search(r'^COLLECT_GCC=(.+)$', verbose.stderr, re.M)
    if not driver:
        return {}
    paths.add(Path(shutil.which(driver[1]) or driver[1]).resolve())
    for name in ('cc1plus', 'as'):
        program = subprocess.check_output([cxx, '-print-prog-name=' + name], text=True, env=env).strip()
        paths.add(Path(shutil.which(program) or program).resolve())
    return {str(p): sha(p.read_bytes()) for p in sorted(paths)}


def cached_cxx(source, cxx, record, tool_field='tool_sha256'):
    """Retain the launcher beside the runner and keep the original tool pins."""
    if not os.environ.get('OK_HOSTED_OBJECTS'):
        return cxx
    env = os.environ.copy()
    for name in ('GCC_EXEC_PREFIX', 'COMPILER_PATH'):
        env.pop(name, None)
    tools = compiler_tools(cxx, env)
    if not tools:
        return cxx
    record[tool_field].update(tools)
    launcher = source / 'scripts/g++'
    launcher.parent.mkdir(exist_ok=True)
    launcher.write_text(f'#!{sys.executable} -B\n' + Path(__file__).read_text() +
                        f'\nlaunch({str(cxx)!r}, {tools!r}, sys.argv[1:])\n')
    launcher.chmod(0o755)
    record['source_sha256']['scripts/g++'] = sha(launcher.read_bytes())
    return launcher


def trim(store, budget):
    """Keep the most recently used objects after all workers have finished."""
    entries = [p for p in store.glob('*.obj') if re.fullmatch('[0-9a-f]{64}', p.stem)]
    for path in sorted(entries, key=lambda p: p.stat().st_mtime_ns, reverse=True):
        size = path.stat().st_size
        if size > budget:
            path.unlink()
        else:
            budget -= size


def restore(path, output):
    try:
        data = path.read_bytes()
    except FileNotFoundError:
        return False
    # Bind the checksum to the key too. A misplaced object must miss.
    if data[:32] != hashlib.sha256(path.stem.encode() + data[32:]).digest():
        return False
    try:
        output.write_bytes(zlib.decompress(data[32:]))
    except zlib.error:
        return False
    path.touch()
    return True


def publish(path, output):
    data = zlib.compress(output.read_bytes(), level=1)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        stream.write(hashlib.sha256(path.stem.encode() + data).digest())
        stream.write(data)
    os.replace(stream.name, path)


def compile_one(cxx, tools, flags, source, output, dependencies=()):
    store = Path(os.environ['OK_HOSTED_OBJECTS'])
    store.mkdir(parents=True, exist_ok=True)
    # Regenerate xmake's dependency file even on hits. Keep line markers, system
    # headers and all flags, including the target, instrumentation and lock model.
    command = [cxx, *flags, '-c', source, '-o', str(output), *dependencies]
    preprocess = [cxx, *flags, '-E', '-dD', '-fpch-preprocess', '-Werror=date-time', source, *dependencies]
    if dependencies:
        preprocess.extend(['-MT', str(output)])
    result = subprocess.run(preprocess, capture_output=True)
    if result.returncode or result.stderr or b'#pragma GCC pch_preprocess' in result.stdout:
        subprocess.run(command, check=True)
        return
    cwd = str(Path.cwd()) if any(flag.startswith('-g') for flag in flags) else None
    identity = json.dumps([1, str(cxx), tools, flags, source, cwd], sort_keys=True).encode()
    key = sha(identity + b'\0' + result.stdout)
    path = store / (key + '.obj')
    # A bounded set of advisory locks also releases on compiler/runner death.
    with (store / (key[:3] + '.lock')).open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if restore(path, output):
            print('hosted object hit', source, key, file=sys.stderr)
            return
        # Compile the original for GCC's macro diagnostics. Don't publish if
        # preprocessing changed while another runner held the lock or we built.
        subprocess.run(command, check=True)
        if subprocess.check_output(preprocess) == result.stdout:
            publish(path, output)


def launch(cxx, tools, args):
    """xmake also uses the driver for probes and linking. Pass those through."""
    if '-c' not in args or '-o' not in args or not os.environ.get('OK_HOSTED_OBJECTS'):
        os.execv(cxx, [cxx, *args])
    flags = list(args)
    flags.remove('-c')
    output = Path(flags.pop(flags.index('-o') + 1))
    flags.remove('-o')
    dependencies = []
    if '-MMD' in flags and '-MF' in flags:
        dependencies = ['-MMD', '-MF', flags.pop(flags.index('-MF') + 1)]
        flags.remove('-MF')
        flags.remove('-MMD')
    sources = [s for s in flags if s.endswith('.cpp')]
    if len(sources) != 1 or not sources[0].startswith(('src/', 'tests/')):
        os.execv(cxx, [cxx, *args])
    if compiler_tools(cxx) != tools:
        raise SystemExit('host compiler changed since snapshot')
    flags.remove(sources[0])
    compile_one(cxx, tools, flags, sources[0], output, dependencies)


def build(command):
    """Split the direct hosted compile-and-link commands, keeping object order."""
    cxx, *args = map(str, command)
    if not os.environ.get('OK_HOSTED_OBJECTS') or not args[0].startswith('-std=') or args[-2] != '-o':
        subprocess.run(command, check=True)
        return
    cxx = shutil.which(cxx) or cxx
    tools = compiler_tools(cxx)
    if not tools:
        subprocess.run(command, check=True)
        return
    flags = [s for s in args[:-2] if not s.endswith('.cpp') and not s.startswith('-Wl,')]
    with tempfile.TemporaryDirectory(prefix='hosted-objects-') as directory:
        for i, arg in enumerate(args):
            if arg.endswith('.cpp'):
                obj = Path(directory) / f'{i}.o'
                compile_one(cxx, tools, flags, arg, obj)
                args[i] = str(obj)
        subprocess.run([cxx, *args], check=True)
