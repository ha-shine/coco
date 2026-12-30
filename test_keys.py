"""Exercise coco's compiler drivers with stock sccache but no NDK."""
import concurrent.futures
import os
import re
import subprocess as sp
import sys
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parent


def step(d, mode, options):
    assert os.environ['SCCACHE_DIRECT'] == 'false'
    assert 'SCCACHE_BUCKET' not in os.environ

    def request(opts=(), name='test', target='aarch64-none-linux-android24', error=0):
        dep = d / (str(name) + '.d')
        cmd = ['driver++', '-x','c++','-E','-P','-MD','-MF',dep.name,'-MT',str(name),
               '--target='+target,'--sysroot',d,'-std=c++20',*opts,d/'unit.cpp']
        r = sp.run(cmd, cwd=d, capture_output=True, timeout=10)
        if error:
            assert r.returncode == error and not r.stdout, r
            return b''
        assert r.returncode == 0 and re.fullmatch(b'[0-9a-f]{32}',r.stdout), r.stderr
        deps = dep.read_text()
        assert deps.startswith(f'{name}:')
        assert all(deps.count(str(d/p)) == 1 for p in ['unit.cpp', 'primary.h', 'detail.h'])
        return r.stdout

    if mode != 'batch':
        return request(options, error=int(mode))
    with concurrent.futures.ThreadPoolExecutor(12) as pool:
        results = list(pool.map(lambda i: request(name=i), range(48)))
        assert len(set(results)) == 1
        base = results[0]
        forced = ['-DREMOVE_ME', '-include', d/'primary.h']
        results = list(pool.map(lambda i: request(forced, name=i), range(48)))
        assert len(set(results)) == 1 and results[0] != base
        assert request(['-DA=1','-UA']) != request(['-UA','-DA=1'])
        assert request(['-emit-pch']) != base
        key = request(options)
        assert key != base
    request(target='aarch64-none-linux-android25', error=64)
    request(['--target=i686-none-linux-android24'], error=64)
    for target, header in [('aarch64-none-linux-android24', 'arm64'),
                           ('armv7-none-linux-androideabi24', 'arm'),
                           ('i686-none-linux-android24', 'x86'),
                           ('x86_64-none-linux-android24', 'x64')]:
        request(target=target, name=header)
        deps = (d / (header+'.d')).read_text()
        assert str(d / (header+'.h')) in deps, deps
        assert (str(d/'rbit.h') in deps) == (header == 'arm64'), deps
    request(['-DTEST_COUNTER'], name='counter')
    assert str(d/'counter.h') in (d/'counter.d').read_text()
    request(['-DTEST_INCLUDE'], name='include')
    assert str(d/'1.h') in (d/'include.d').read_text()
    # The same nested header must follow this request's search path and macros.
    for directory, enabled in [('left', True)] * 3 + [('right', True), ('left', False), ('left', True)]:
        flags = ['-DTEST_TREE', '-I'+str(d/directory)]
        request(flags + (['-DENABLED'] if enabled else []), name='tree')
        deps = (d/'tree.d').read_text()
        for side in ['left', 'right']:
            assert (str(d/side/'config.h') in deps) == (enabled and side == directory), deps
    return base + key


def test(d):
    # Intentionally non-executable: attempts to run the compiler fail.
    compiler = d / 'clang++'
    compiler.write_bytes(b'test tool 1')
    (d/'clang').touch()
    top = d / 'unit.cpp'
    primary = d / 'primary.h'
    detail = d / 'detail.h'
    extra = d / 'optional.h'
    pch = d / 'pch.bin'
    primary.write_text('''#pragma once
#ifdef ANSWER
#error included twice
#endif
#undef REMOVE_ME
#include "detail.h"
''')
    detail.write_text('#define ANSWER 42\n')
    pch.write_bytes(b'CPCH\x00\xff01')
    for header in ['arm64','arm','x86','x64','rbit','counter','1']:
        (d/(header+'.h')).touch()
    for side in ['left', 'right']:
        (d/side).mkdir()
        (d/side/'config.h').write_text('#define CONFIGURED 1\n')
    (d/'tree.h').write_text('#include "primary.h"\n' * 20 +
                            '#ifdef ENABLED\n#include <config.h>\n#endif\n')
    top.write_text('''#include "primary.h"
#if defined(REMOVE_ME) || !defined(ANSWER)
#error wrong header macros
#endif
#ifdef TEST_TREE
#include "tree.h"
#if defined(ENABLED) != defined(CONFIGURED)
#error wrong configuration
#endif
#endif
#if __has_include("optional.h")
#define Y 1
#endif
#if __has_builtin(__builtin_arm_rbit64)
#include "rbit.h"
#endif
#if defined(__aarch64__)
#include "arm64.h"
#elif defined(__arm__)
#include "arm.h"
#elif defined(__i386__)
#include "x86.h"
#elif defined(__x86_64__)
#include "x64.h"
#endif
#ifdef TEST_COUNTER
#define NEXT() __COUNTER__
int n = NEXT();
#if NEXT() == 1
#include "counter.h"
#else
#error missed a counter expansion
#endif
#endif
#ifdef TEST_INCLUDE
#define STRINGIFY(x) #x
#define HEADER(n) STRINGIFY(n.h)
int first = __COUNTER__;
#include HEADER(__COUNTER__)
#if __COUNTER__ != 2
#error missed a counter expansion in an include
#endif
#endif
int x = ANSWER;
''')

    def session(opts=(), mode='0'):
        env = dict(os.environ, PP_NDK_BIN=str(d), SCCACHE_DIRECT='true', SCCACHE_BUCKET='ignored')
        sp.run([root/'coco',sys.executable,root/'test_keys.py',mode,d,*opts],
               env=env, check=True, stdout=sp.DEVNULL, timeout=30)
        return (d/'keys').read_bytes()

    binary = ['-Xclang','-include-pch','-Xclang',pch]
    keys = session(binary, 'batch')
    base, key = keys[:32], keys[32:]
    assert session() == base
    pch.write_bytes(b'CPCH\x00\xff02')
    assert session(binary) != key
    pch.unlink()
    session(binary, '74')
    extra.touch()
    assert session() != base
    extra.unlink()
    assert session() == base
    for file in [detail, top, compiler]:
        original = file.read_bytes()
        ts = file.stat().st_mtime_ns
        changed = original.replace(b'42',b'43').replace(b'int x',b'int z').replace(b'tool 1',b'tool 2')
        assert len(original) == len(changed) and original != changed
        file.write_bytes(changed)
        os.utime(file, ns=(ts,ts))
        assert session() != base
        file.write_bytes(original)
        assert session() == base
    detail.write_text('#define HIDDEN 1\n#define ANSWER 42\n')
    a = session(['-emit-pch'])
    detail.write_text('#define HIDDEN 2\n#define ANSWER 42\n')
    assert session(['-emit-pch']) != a
    detail.write_text('#define ANSWER __TIME__\n')
    session(mode='1')
    detail.unlink()
    session(mode='1')


if __name__ == '__main__':
    assert __debug__
    if len(sys.argv) > 1:
        folder = Path(sys.argv[2])
        (folder/'keys').write_bytes(step(folder, sys.argv[1], sys.argv[3:]))
    else:
        with tempfile.TemporaryDirectory(dir=root) as path:
            test(Path(path))
        print('Fingerprint boundary checks passed.')
