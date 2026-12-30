"""Verify the delivered launcher with the real NDK, local sccache, and a tiny PCH build."""
import hashlib
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile

here = Path(__file__).resolve().parent
ndk = Path(os.environ['PP_NDK_BIN']).resolve()
flags = ['--target=aarch64-none-linux-android24', '--sysroot='+str(ndk.parent/'sysroot'),
         '-std=c++20', '-O2', '-Xclang', '-fno-pch-timestamp']


def compile_step(d):
    pch, obj, uncached = d/'shared.hxx.pch', d/'unit.o', d/'direct.o'
    h = d/'shared.hxx'
    force = ['-Xclang', '-include','-Xclang', str(h)]
    for output, opts, src in [
        (pch, ['-x','c++-header','-Xclang','-emit-pch',*force], d/'shared.hxx.cxx'),
        (obj, ['-Xclang','-include-pch','-Xclang',str(pch),*force], d/'unit.cpp'),
    ]:
        output.unlink(missing_ok=True)
        sp.run(['sccache', ndk/'clang++', *flags, *opts, '-MD', '-MT',output, '-MF',str(output)+'.d',
                '-o', output, '-c', src],check=True)
    sp.run([ndk/'clang++', *flags, '-include', d/'detail.h', '-o',uncached, '-c',d/'unit.cpp'],check=True)
    assert obj.read_bytes() == uncached.read_bytes()
    info=json.loads(sp.check_output(['sccache','--show-stats','--stats-format=json']))
    assert not info['use_preprocessor_cache_mode']
    s=info['stats']
    hits=sum(s['cache_hits']['counts'].values())
    misses=sum(s['cache_misses']['counts'].values())
    assert s['compile_requests']==hits+misses==2
    (d/'result.json').write_text(json.dumps([hits,hashlib.sha256(obj.read_bytes()).hexdigest()]))


def run(d):
    (d/'shared.hxx.cxx').write_text('/* CMake PCH source */\n')
    (d/'shared.hxx').write_text('#pragma once\n#include "detail.h"\n')
    (d/'unit.cpp').write_text('int answer() { return VALUE; }\n')
    observed={}
    for value,expected in [(41,0),(41,2),(42,0),(42,2),(41,2)]:
        (d/'detail.h').write_text(f'#define VALUE {value}\n')
        sp.run([sys.executable,here/'pulse.py',sys.executable,here/'check_local.py','step',d],cwd=d,check=True,stdout=sp.DEVNULL)
        hits,digest=json.loads((d/'result.json').read_text())
        assert hits==expected and observed.setdefault(value,digest)==digest
    assert observed[41]!=observed[42]
    print('PCH + consumer: clean output matches on all five builds. Hits: 0, 2, 0, 2, 2.')


if __name__=='__main__':
    assert __debug__
    if sys.argv[1:2]==['step']:
        compile_step(Path(sys.argv[2]))
    else:
        with tempfile.TemporaryDirectory(dir=here) as folder:
            run(Path(folder))
