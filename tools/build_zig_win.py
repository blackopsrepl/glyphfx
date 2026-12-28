from pathlib import Path as P
from concurrent.futures import ThreadPoolExecutor
import subprocess as sp, sys
import os, shutil
root = P(__file__).resolve().parents[1]
os.chdir(root)
zig = P(os.environ.get('ZIG') or shutil.which('zig') or
        root.parent / 'glyphfx-zig-0.13/ziglang/zig.exe')
assert sp.check_output([zig,'version'],text=True).strip() == '0.13.0'
out = P('build/zig-win'); out.mkdir(parents=True,exist_ok=True)
version = P('VERSION').read_text().strip()
(out/'glyphfx_version.h').write_text('#define GLYPHFX_VERSION "'+version+'"\n')
cc = [zig,'cc','-target','x86_64-windows-gnu','-mcpu=baseline','-std=c17',
      '-O3','-ffp-contract=off','-D_USE_MATH_DEFINES','-Isrc','-I'+str(out)]
def obj(f): return out/('_'.join(f.with_suffix('').parts)+'.o')
def compile_one(f):
    p = sp.run(cc+['-c',f,'-o',obj(f)],capture_output=True,text=True)
    if p.stderr: print(p.stderr, file=sys.stderr)
    return p.returncode == 0
files = sorted(P('src').rglob('*.c'))
assert len({obj(f) for f in files}) == len(files)
with ThreadPoolExecutor(4) as pool: ok = list(pool.map(compile_one,files))
print('compiled',sum(ok),'of',len(files),flush=True)
if not all(ok): sys.exit(1)
lib = [obj(f) for f in files if f != P('src/main.c')]
def link(main,exe):
    flags = ['-municode'] if main == obj(P('src/main.c')) else []
    sp.run(cc+flags+[main,*lib,'-lbcrypt','-o',exe],check=True)
exe = out/'glyphfx.exe'; link(obj(P('src/main.c')),exe)
sp.run([exe,'--version'],check=True)
if '--tests' in sys.argv:
    for test in sorted(P('tests').glob('test_*.c')):
        binary=out/(test.stem+'.exe'); link(test,binary)
        sp.run([binary],check=True,timeout=300)