"""Run one local build with a fresh Pulse pool per Android ABI."""
import contextlib
import os
from pathlib import Path
import shutil
import socket
import subprocess as sp
import sys
import tempfile
import time

root = Path(__file__).resolve().parent
abis = ('arm64-v8a', 'armeabi-v7a', 'x86', 'x86_64')


@contextlib.contextmanager
def workers(abi, count=6):
    profile = root / 'profiles' / abi
    address = str(profile / 'p.sock')
    processes = []
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as server:
        server.bind(address)
        try:
            server.listen(64)
            with open(os.memfd_create('pulse'), 'rb') as tables:
                fds = (server.fileno(), tables.fileno())
                opts = dict(PP_LISTEN=str(fds[0]), PP_SHARE=str(fds[1]), PP_MODE='memo')
                for _ in range(count):
                    with open(os.memfd_create('status'), 'w+b') as status:
                        p = sp.Popen([profile / 'preprocess', '--worker'], env=opts,
                                     pass_fds=fds, stdout=status)
                        processes.append(p)
                        deadline = time.monotonic() + 10
                        while os.pread(status.fileno(), 6, 0) != b'ready\n':
                            if p.poll() is not None or time.monotonic() > deadline:
                                raise RuntimeError(f'{abi} worker startup failed')
                            time.sleep(.001)
            yield
        finally:
            # No request outlives the build. Each worker holds its own mapping
            # of the shared memory file; the last close releases it.
            Path(address).unlink(missing_ok=True)
            for p in processes:
                if p.poll() is None:
                    p.terminate()
                p.wait()


def main(cmd):
    if not cmd:
        raise SystemExit('usage: python3 pulse.py COMMAND [ARG ...]')
    stock = shutil.which('sccache')
    if not stock or Path(stock).samefile(root / 'bin/sccache'):
        raise SystemExit('Put stock sccache 0.23.0 on PATH, outside Pulse.')
    ndk = Path(os.environ['PP_NDK_BIN']).resolve()
    flags = set(Path('/proc/cpuinfo').read_text().split())
    if not {'avx512f', 'avx512bw', 'avx512dq', 'avx512vl', 'avx2'} <= flags:
        raise SystemExit('The packaged workers require AVX-512 on the build host.')
    if not (ndk / 'clang++').exists():
        raise SystemExit('PP_NDK_BIN must point to the NDK toolchain bin directory.')
    if sp.check_output([stock, '--version'], text=True).strip() != 'sccache 0.23.0':
        raise SystemExit('This experiment requires sccache 0.23.0.')
    with tempfile.TemporaryDirectory(dir=root) as d, contextlib.ExitStack() as pool:
        conf = Path(d) / 'local.toml'
        conf.touch()
        env = {k:v for k,v in os.environ.items() if not k.startswith('SCCACHE_')}
        env.update(PATH=str(root / 'bin') + ':' + env['PATH'], PP_NDK_BIN=str(ndk),
                   PULSE_ROOT=str(root), PULSE_SCCACHE=stock, BPP_ALLOW_FILL='1',
                   SCCACHE_DIR=str(root / 'cache-v1'), SCCACHE_DIRECT='false',
                   SCCACHE_CONF=str(conf), SCCACHE_SERVER_UDS=str(Path(d) / 's.sock'),
                   SCCACHE_BASEDIRS_GIT_ROOT='true', SCCACHE_IDLE_TIMEOUT='3600')
        for abi in abis:
            pool.enter_context(workers(abi))
        sp.run([stock, '--start-server'], env=env, check=True)
        try:
            return sp.call(cmd, env=env)
        finally:
            sp.run([stock, '--stop-server'], env=env, check=True)


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
