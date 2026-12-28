"""Compare a port-only and a tuned Windows build on non-benchmark inputs."""
import itertools
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile


def run(exe, args, data):
    p = sp.run([exe, *args], input=data, capture_output=True, timeout=30,
               env=dict(os.environ, GLYPHFX_RENDER_VERIFY='1'))
    return p.returncode, p.stdout, p.stderr


def cases():
    flags = ['--seed', '7', '--frame-rate', '0', '--virtual-clock', '--max-frames', '30',
             '--ignore-terminal-dimensions']
    for data in [b'', b'    ', b'\n\n', b'A\n', b' a \n\nbcd   ', b'X\tY', b'X\r\nY',
                 b'\x1b[31mred\x1b[0m\n', b'\xff', 'é á 中 🍕'.encode(), b'Q\x1aS', b'A'*100 + b'\n'*100]:
        yield ['--m0-dump'], data, None
        yield [*flags, 'wipe'], data, None
    for width in [1, 3, 4, 5, 63, 64, 65]:
        for effect in 'waves colorshift binarypath comet swarm rings print rotozoom decrypt'.split():
            yield [*flags, '--canvas-width', str(width), '--canvas-height', '8', effect], (b'XYZ a'*14+b'\n')*5, 0
    for seed in ('2', '55', '777'):
        for effect in 'swarm rings binarypath comet waves print'.split():
            yield ['--seed', seed, '--frame-rate', '0', '--virtual-clock', '--no-color', effect], b'abc\n123', 0
    # The leader can finish before the tail launches. Include repeated cells,
    # multi-segment jumps, UTF-8 code points and all-at-once activation.
    routes = itertools.product(['0.01', '0.4', '1', '3.5', '10000'], ['0', '0.25', '1'],
                               [b'X', b'abc\ndef', 'é中🚀B'.encode(), b'\x1b[34mBlue\x1b[0m'])
    for n, (speed, group, data) in enumerate(routes):
        yield ['--frame-rate', '0', '--virtual-clock', '--seed', str(n), '--max-frames', '1600',
               'binarypath', '--movement-speed', speed, '--active-binary-groups', group], data, 0


if __name__ == '__main__':
    base, candidate = map(Path, sys.argv[1:])
    for count, (args, data, status) in enumerate(cases(), 1):
        a, b = (run(exe, args, data) for exe in (base, candidate))
        if a != b or a[0] not in (0, 1) or (status is not None and b[0] != status):
            raise SystemExit(f'case {count}: {args}, {data[:60]!r}, {a[0]} vs {b[0]}, {b[2][:100]!r}')
    print(count, 'identical comparisons')
    with tempfile.TemporaryDirectory(dir=candidate.resolve().parent) as tmp:
        path = Path(tmp) / '麒麟-🌌.txt'
        path.write_bytes('äß 中'.encode())
        if run(candidate, ['-i', path, '--m0-dump'], b'') != (0, path.read_bytes()+b'\n', b''):
            raise SystemExit('Unicode file failed')
    rc, out, err = run(candidate, ['--frame-rate', '0', 'wipe'], b'entropy')
    if rc or not out or err:
        raise SystemExit('unseeded pipe failed')
    print('Unicode file and unseeded pipe passed')
