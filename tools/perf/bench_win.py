"""Native paired benchmark. Full gate by default; --bounded reproduces bench.py.

The ordinary CLI parses but does not enforce --max-frames. Use --bounded
--dump-timing for a genuine 300-frame limit (different output path)."""
import argparse, csv, ctypes as C, hashlib, math, os, re, subprocess as sp, time
from pathlib import Path
from statistics import median, geometric_mean
from tempfile import TemporaryFile
import gate

kernel = C.WinDLL('kernel32', use_last_error=True)
size = C.c_size_t
u64 = C.c_uint64
class Memory(C.Structure):
    _fields_ = [('cb', C.c_uint32), ('faults', C.c_uint32), ('peak', size), ('other', size * 6), ('peak_commit', size)]


def check(ok):
    if not ok:
        raise C.WinError(C.get_last_error())


def stats(child):
    h = C.c_void_p(int(child._handle))  # retain the process object through measurement
    times = (u64 * 4)()
    cycles = u64()
    mem = Memory(C.sizeof(Memory))
    check(kernel.GetProcessTimes(h, *(C.byref(times,i*8) for i in range(4))))
    check(kernel.QueryProcessCycleTime(h,C.byref(cycles)))
    check(kernel.K32GetProcessMemoryInfo(h,C.byref(mem),mem.cb))
    return (times[2]+times[3])/10000, cycles.value, mem.peak, mem.peak_commit


def invoke(cmd, data, verify=False):
    env = dict(os.environ,COLUMNS='200',LINES='50')
    env.pop('GLYPHFX_RENDER_VERIFY',None)
    if verify: env['GLYPHFX_RENDER_VERIFY']='1'
    data.seek(0)
    start = time.perf_counter_ns()
    with sp.Popen(cmd, stdin=data, stdout=sp.PIPE if verify else sp.DEVNULL,
                  stderr=sp.PIPE, env=env) as child:
        try:
            if verify:
                digest = hashlib.sha256()
                for block in iter(lambda: child.stdout.read(1024*1024), b''):
                    digest.update(block)
            _, err = child.communicate(timeout=300)
        except BaseException:
            child.kill(); child.wait(); raise
        wall = (time.perf_counter_ns()-start)/1e6
        if child.returncode:
            raise RuntimeError((cmd,child.returncode,err[:200]))
        if not verify: return (wall,*stats(child))
        frames = re.search(rb'^frames=(\d+)$',err,re.M)
        return digest.hexdigest(), int(frames[1]) if frames else 0


def main(args, data):
    bars = {r[0]:(r[3],int(r[2])) for line in gate.BASELINE.read_text().splitlines()
            if line and not line.startswith('#') for r in [line.split()]}
    flags = ['--seed','1','--frame-rate','0','--virtual-clock','--canvas-width','200','--canvas-height','50']
    if args.bounded:
        line=('The quick brown fox jumps over the lazy dog 0123456789 '*4)[:190]
        data.write(('\n'.join([line]*46)).encode())
        flags += ['--ignore-terminal-dimensions','--max-frames','300']
    else: data.write(gate.workload_input())
    effects = args.effects.split(',') if args.effects else gate.EFFECTS[:37 if args.bounded else None]
    if args.runs<1 or not set(effects)<=set(gate.EFFECTS): raise ValueError('bad runs or effects')
    bins = {'A':args.base}
    if args.candidate: bins['B']=args.candidate
    metrics = ('wall_ms','cpu_ms','cycles','peak_bytes','peak_commit')
    args.out.parent.mkdir(parents=True,exist_ok=True)
    with args.out.open('w',newline='') as sf,args.out.with_suffix('.raw.tsv').open('w',newline='') as rf:
        raw=csv.writer(rf,delimiter='\t'); raw.writerow(['effect','pair','order','binary',*metrics])
        summary=None; ratios=[]; failures=[]
        for e in effects:
            cmds={k:[exe,*flags,e] for k,exe in bins.items()}
            row={'effect':e}
            if not args.timing_only:
                hashes={k:invoke([exe,*flags,'--parity-dump',e],data,True) for k,exe in bins.items()}
                streams={k:invoke(cmd,data,True)[0] for k,cmd in cmds.items()}
                sha,frames=hashes['A']
                ok=frames>0 and len(set(hashes.values()))==len(set(streams.values()))==1
                row.update(parity=ok,frames=frames,sha=sha,normal=streams['A'],oracle='-' if args.bounded else bars[e]==hashes['A'])
                if not ok: failures.append(e)
            if not args.validate_only:
                if args.dump_timing:
                    cmds = {k:[exe,*flags,'--parity-dump',e] for k,exe in bins.items()}
                pairs=[]
                for cmd in cmds.values(): invoke(cmd,data)
                for i in range(args.runs):
                    order=''.join(cmds)[::(-1 if (i+args.ba_first)%2 else 1)]
                    pair={}
                    for k in order:
                        sample=invoke(cmds[k],data)
                        raw.writerow([e,i,order,k,*sample]); pair[k]=sample
                    pairs.append(pair)
                rf.flush()
                for j,name in enumerate(metrics):
                    for k in cmds:
                        vals=[p[k][j] for p in pairs]
                        row[k+'_'+name]=(max if j>=3 else median)(vals)
                        if j==0: row[k+'_best_ms']=min(vals)
                    if len(cmds)==2:
                        vals=[p['B'][j]/p['A'][j] for p in pairs if p['A'][j] and p['B'][j]]
                        row[name+'_ratio']=median(vals) if len(vals)==args.runs else ''
                        if j==0: ratios.append(row[name+'_ratio'])
            if summary is None:
                summary=csv.DictWriter(sf,fieldnames=row.keys(),delimiter='\t'); summary.writeheader()
            summary.writerow(row);sf.flush()
            print(e,row.get('parity','-'),row.get('oracle','-'),row.get('wall_ms_ratio','-'),flush=True)
        if ratios: print('wall B/A',geometric_mean(ratios))
        if failures: raise SystemExit('Mismatch: '+str(failures))


if __name__=='__main__':
    ap=argparse.ArgumentParser()
    ap.add_argument('--base',required=True,type=Path);ap.add_argument('--candidate',type=Path)
    ap.add_argument('--out',required=True,type=Path);ap.add_argument('--effects')
    ap.add_argument('--runs',type=int,default=5);ap.add_argument('--core',type=int,default=2)
    ap.add_argument('--dump-timing', action='store_true')
    ap.add_argument('--ba-first', action='store_true')
    ap.add_argument('--bounded',action='store_true')
    modes=ap.add_mutually_exclusive_group()
    modes.add_argument('--validate-only',action='store_true');modes.add_argument('--timing-only',action='store_true')
    args=ap.parse_args()
    old=size(); system=size(); me=C.c_void_p(-1)
    check(kernel.GetProcessAffinityMask(me,C.byref(old),C.byref(system)))
    check(kernel.SetProcessAffinityMask(me,size(1<<args.core)))
    try:
        with TemporaryFile(dir=Path(__file__).resolve().parents[2]/"build") as data: main(args,data)
    finally: check(kernel.SetProcessAffinityMask(me,old))