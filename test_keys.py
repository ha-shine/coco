"""Small standalone key-boundary checks. No NDK or sccache needed."""
import concurrent.futures
import os
import re
import subprocess as sp
import tempfile
from pathlib import Path
from pulse import root, workers


def test(d):
    # Intentionally non-executable: attempts to run the compiler fail.
    compiler = d / 'clang++'
    compiler.write_bytes(b'test tool 1')
    top = d / 'unit.cpp'
    primary = d / 'primary.h'
    detail = d / 'detail.h'
    extra = d / 'optional.h'
    pch = d / 'pch.bin'
    primary.write_text('#pragma once\n#include "detail.h"\n')
    detail.write_text('#define ANSWER 42\n')
    pch.write_bytes(b'CPCH\x00\xff01')
    top.write_text('#include "primary.h"\n#if __has_include("optional.h")\n#define Y 1\n#endif\nint x = ANSWER;\n')
    env = dict(PP_NDK_BIN=str(d), PULSE_ROOT=str(root), SCCACHE_DIRECT='false')

    def request(opts=(), name='test', expect_failure=False):
        dep = d / (str(name) + '.d')
        cmd = [root/'bin/driver++', '-x','c++','-E','-P','-MD','-MF',dep,'-MT',str(name),
               '--target=aarch64-none-linux-android24','--sysroot',d,'-std=c++20',*opts,top]
        r = sp.run(cmd, cwd=d, env=env, capture_output=True, timeout=10)
        if expect_failure:
            assert r.returncode and not r.stdout
            return
        assert r.returncode == 0 and re.fullmatch(b'[0-9a-f]{32}',r.stdout), r.stderr
        assert all(str(p) in dep.read_text() for p in [top, primary, detail])
        return r.stdout

    def session(*args, **kwargs):
        with workers('arm64-v8a', 1):
            return request(*args, **kwargs)

    with workers('arm64-v8a', 6), concurrent.futures.ThreadPoolExecutor(12) as pool:
        results = list(pool.map(lambda i: request(name=i), range(48)))
        assert len(set(results)) == 1
        base = results[0]
        assert request(['-DA=1','-UA']) != request(['-UA','-DA=1'])
        assert request(['-emit-pch']) != base
        binary = ['-Xclang','-include-pch','-Xclang',pch]
        key = request(binary)
        assert key != base
    assert session() == base
    pch.write_bytes(b'CPCH\x00\xff02')
    assert session(binary) != key
    pch.unlink()
    session(binary, expect_failure=True)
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
    session(expect_failure=True)
    detail.unlink()
    session(expect_failure=True)


if __name__ == '__main__':
    assert __debug__
    with tempfile.TemporaryDirectory(dir=root) as path:
        test(Path(path))
    print('Fingerprint boundary checks passed.')
