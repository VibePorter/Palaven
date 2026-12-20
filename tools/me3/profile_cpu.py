"""ME3 adaptation of ultimate #795. Python 3.11+, Capstone 5, devkitA64 nm (WSL on Windows).
Analyze the archived Switch ELF and sampled image PCs, never the running game.
"""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict, deque
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import subprocess

from capstone import Cs, CS_ARCH_ARM64, CS_MODE_LITTLE_ENDIAN
from capstone.arm64 import ARM64_OP_MEM, ARM64_OP_IMM

ROOT = Path(__file__).resolve().parents[2]
THREAD = re.compile(r'^-- thread \d+ "([^"]+)": CPU ([\d.]+)% .*?preferred core (-?\d+), mask (\w+)')
PC = re.compile(r'\s+[\d.]+%\s+pc image\+0x([0-9a-f]+) x(\d+)')
REPORT = re.compile(r'==== ([\d.]+) s \| mode: normal \| game ([\d.]+) fps')
SUB = re.compile(r'(__imp__)?sub_([A-F0-9]{8})$')
CALLER = {'x'+str(i) for i in range(19)} | {'x30'}
WINDOW = 24


def reports(path, low, high):
    intervals = []
    current = thread = None
    for line in path.open(errors='replace'):
        if line.startswith('===='):
            current = thread = None
            m = REPORT.match(line)
            if m and low <= float(m[2]) < high:
                current = {}
                intervals.append((float(m[1]),float(m[2]),current))
        elif current is not None:
            if line.startswith('--') or line.startswith('=='):
                thread = None
                if m := THREAD.match(line):
                    thread = (m[1],m[3],m[4])
                    cpu,pcs = current.get(thread,(0,Counter()))
                    current[thread] = (cpu+float(m[2]),pcs)
            elif thread and (m := PC.match(line)):
                current[thread][1][int(m[1],16)] += int(m[2])
    if not intervals or not any(fps*dt for dt,fps,_ in intervals):
        raise ValueError('No matching normal reports')
    return intervals


def symbols(elf):
    nm = '/opt/devkitpro/devkitA64/bin/aarch64-none-elf-nm'
    cmd = [nm,'-n','-S','-C','--defined-only',str(elf)]
    if os.name == 'nt':
        cmd[-1] = subprocess.check_output(['wsl','-d','Ubuntu-24.04','wslpath','-u',elf.as_posix()],
                                         text=True,stderr=subprocess.DEVNULL).strip()
        cmd = ['wsl','-d','Ubuntu-24.04',*cmd]
    rows = subprocess.check_output(cmd,text=True,encoding='utf8',errors='replace',stderr=subprocess.PIPE)
    table = {}
    for line in rows.splitlines():
        p = line.split(None,3)
        if len(p)==4 and p[2] in ('T','t','W','w'):
            addr = int(p[0],16)
            size,names = table.setdefault(addr,(int(p[1],16),[]))
            names.append(p[3])
    starts = sorted(table)

    def lookup(pc):
        i = bisect_right(starts,pc)-1
        if i >= 0:
            addr = starts[i]
            size,names = table[addr]
            if pc < addr+size:
                # A strong hook with a separate address must not be treated as
                # generated merely because its public symbol is sub_XXXXXXXX.
                impl = next((n for n in names if n.startswith('__imp__') and SUB.fullmatch(n)),None)
                if impl:
                    public = impl[7:]
                    return addr,size,public if public in names else impl,'generated'
                name = names[-1]
                kind = 'public-only' if SUB.fullmatch(name) else 'host'
                if name.startswith('me3_sv_'):
                    kind = 'generated'
                return addr,size,name,kind
        return 0,0,'unresolved','unknown'
    return lookup


def read_elf(elf, expected):
    data = elf.read_bytes()
    if hashlib.sha256(data).hexdigest()!=expected:
        raise ValueError('ELF SHA-256 does not match deployment manifest')
    if data[:6]!=b'\x7fELF\x02\x01' or struct.unpack_from('<H',data,18)[0]!=183:
        raise ValueError('Expected AArch64 ELF64 LE')
    off = struct.unpack_from('<Q',data,32)[0]
    step,count = struct.unpack_from('<HH',data,54)
    for i in range(count):
        typ,flags,pos,va,_,size = struct.unpack_from('<IIQQQQ',data,off+i*step)
        if typ==1 and flags&1:
            return va,memoryview(data)[pos:pos+size]
    raise ValueError('Missing executable segment')


def reg(s):
    if s in ('fp','lr','wsp'):
        return {'fp':'x29','lr':'x30','wsp':'sp'}[s]
    if s and s.startswith('w'):
        return 'x'+s[1:]
    return s


def decode(code,start):
    cs = Cs(CS_ARCH_ARM64,CS_MODE_LITTLE_ENDIAN)
    cs.detail = True
    ins = {}
    for item in cs.disasm(bytes(code),start):
        op,args = item.mnemonic,item.op_str
        operands = item.operands
        reads,writes = item.regs_access()
        def gprs(ids):
            return {reg(item.reg_name(r)) for r in ids} & GPRS
        src,dst = gprs(reads),gprs(writes)
        mem = next((x.mem for x in operands if x.type==ARM64_OP_MEM),None)
        base = reg(item.reg_name(mem.base)) if mem else None
        index = reg(item.reg_name(mem.index)) if mem and mem.index else None
        jump = op in ('b','cbz','cbnz','tbz','tbnz') or op.startswith('b.')
        target = operands[-1].imm if jump and operands[-1].type==ARM64_OP_IMM else None
        if op in ('blr','bl'):
            dst = CALLER
        ins[item.address] = (op,args,src,dst,base,index,target)
    return ins


GPRS = {'x'+str(i) for i in range(31)} | {'sp'}
def category(op):
    if op.startswith(('ldax','ldxr','stlx','stxr','cas','swp','ldadd')):
        return 'atomic'
    if op.startswith('ld'):
        return 'load'
    if op.startswith('st'):
        return 'store'
    if op in ('bl','blr'):
        return 'call'
    if op.startswith(('b.','cb','tb')) or op in ('b','br','ret'):
        return 'branch'
    if op.startswith('rev'):
        return 'swap'
    if op.startswith('prf'):
        return 'prefetch'
    return 'other'


def flow(ins):
    # AAPCS64 REX_FUNC(ctx,base). Retain only roles common to incoming paths.
    # An indirect jump has no known outgoing edge. Do not invent switch targets.
    start = min(ins)
    edges,heads = {},{start}
    for pc,(op,args,src,dst,base,index,target) in ins.items():
        edges[pc] = []
        if target is not None:
            heads.update((target,pc+4))
            if target in ins:
                edges[pc].append(target)
        if op not in ('ret','b','br') and pc+4 in ins:
            edges[pc].append(pc+4)
        if op in ('ret','br','bl','blr'):
            heads.add(pc+4)
    state = {start:{'x0':'context','x1':'guest','sp':'stack'}}
    queue = deque([start])
    while queue:
        pc = queue.popleft()
        before = state[pc]
        op,args,src,dst,base,index,target = ins[pc]
        after = {k:v for k,v in before.items() if k not in dst}
        if op in ('mov','add','sub') and args.startswith('x') and len(dst)==1:
            parts = args.split(', ')
            role = before.get(reg(parts[1])) if parts[1].startswith('x') or parts[1]=='sp' else None
            if role and (len(parts)==2 or parts[2].startswith('#') or role=='guest'):
                after[next(iter(dst))] = role
        after['sp']='stack'
        for succ in edges[pc]:
            prev = state.get(succ)
            merged = after if prev is None else {k:v for k,v in prev.items() if after.get(k)==v}
            if merged!=prev:
                state[succ]=merged
                queue.append(succ)
    return state,heads


def classify(ins,weights):
    state,heads = flow(ins)
    defs = {}
    for pc,(op,args,src,dst,base,index,target) in ins.items():
        if pc in heads:
            defs.clear()
        role = state.get(pc,{}).get(base,'unknown')
        kind = category(op)
        # Provenance only inside a basic block. Prefer the longest recent
        # address dependency. A call/boundary or old producer ends the chain.
        def parents(regs):
            return [defs[r] for r in regs if r in defs and pc-defs[r][0]<=4*WINDOW]
        deps = parents([base,index])
        dep = max(deps,key=lambda d:(d[2],d[0]),default=None)
        if pc in weights:
            origin = dep[1] if dep else 'unresolved'
            yield (weights[pc],hex(pc),op,args,kind,role if base else '',
                   origin if kind=='load' else '',hex(dep[0]) if dep and kind=='load' else '',
                   dep[2] if dep and kind=='load' else 0,
                   int(dep is not None and dep[3] and kind=='load'),
                   category(ins[pc-4][0]) if pc-4 in ins and pc not in heads else '')
        sources = parents(src)
        for r in dst:
            defs.pop(r,None)
            if r==base and ('!' in args or '], ' in args):
                continue
            if kind=='load':
                defs[r]=(pc,role,1+(dep[2] if dep else 0),False)
            elif kind in ('other','swap') and sources and op not in ('movk','mrs'):
                a,b,c,d=max(sources,key=lambda x:(x[2],x[0]))
                defs[r]=(a,b,c,d or kind=='swap')


def save(path,header,rows):
    with path.open('w',encoding='utf8',newline='') as f:
        writer=csv.writer(f,delimiter='\t',lineterminator='\n')
        writer.writerow(header.split())
        writer.writerows(rows)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('profile',type=Path)
    parser.add_argument('manifest',type=Path)
    parser.add_argument('output',type=Path)
    parser.add_argument('--thread',required=True,help='Exact thread name including handle')
    parser.add_argument('--fps',nargs=2,type=float,default=(0,float('inf')),help='Inclusive lower and exclusive upper FPS')
    args=parser.parse_args()
    meta=json.loads(args.manifest.read_text())
    elf=ROOT/'out/deployments'/meta['nro_sha256']/'me3.elf'
    va,text=read_elf(elf,meta['elf_sha256'])
    lookup=symbols(elf)
    intervals=reports(args.profile,*args.fps)
    total=sum(dt for dt,_,_ in intervals)
    frames=sum(dt*fps for dt,fps,_ in intervals)
    threads=defaultdict(Counter)
    cpu=Counter()
    for dt,fps,report in intervals:
        for thread,(pct,pcs) in report.items():
            cpu[thread]+=pct*dt
            threads[thread].update(pcs)
    out=args.output
    out.mkdir(exist_ok=True,parents=True)
    save(out/'threads.tsv','thread preferred_core affinity_mask avg_cpu_pct cpu_ms_per_frame samples',
         [(*t,round(n/total,2),round(n*10/frames,3),threads[t].total()) for t,n in cpu.most_common()])
    by_thread = []
    for t,pcs in threads.items():
        split = Counter()
        for pc,n in pcs.items():
            split[lookup(pc)[3]] += n
        by_thread.extend((*t,k,n) for k,n in split.most_common())
    save(out/'thread_kinds.tsv','thread preferred_core affinity_mask kind samples',by_thread)
    selected=Counter()
    for t,pcs in threads.items():
        if t[0]==args.thread:
            selected.update(pcs)
    if not selected:
        raise ValueError('No sampled PCs for exact thread')
    funcs=Counter()
    groups=defaultdict(Counter)
    kinds=Counter()
    for pc,n in selected.items():
        start,size,name,kind=lookup(pc)
        funcs[(kind,name)]+=n
        kinds[kind]+=n
        if kind=='generated':
            groups[(start,size,name)][pc]+=n
    save(out/'functions.tsv','samples kind symbol',[(n,*k) for k,n in funcs.most_common()])
    print(len(intervals),'reports',selected.total(),'PC samples',kinds,flush=True)
    rows=[]
    for (start,size,name),weights in groups.items():
        ins=decode(text[start-va:start-va+size],start)
        if not weights.keys()<=ins.keys():
            raise ValueError(f'Undecoded PCs in {name}')
        rows.extend((name,*r) for r in classify(ins,weights))
    rows.sort(key=lambda r:-r[1])
    save(out/'pcs.tsv','function samples pc op operands category address producer_kind producer_pc depth swapped preceding',rows)
    counts=Counter()
    for name,n,pc,op,args_,kind,role,origin,producer,depth,swap,prev in rows:
        counts['instruction',kind]+=n
        if prev in ('load','atomic'):
            counts['preceding',prev]+=n
        if kind=='load':
            counts['load_base',role or 'literal']+=n
            counts['producer',origin if producer else 'no recent local producer']+=n
            counts['load_depth',depth]+=n
            if producer:
                counts['pair',role,origin,swap]+=n
    save(out/'mix.tsv','samples group detail',[(n,k[0],' '.join(map(str,k[1:]))) for k,n in counts.most_common()])
    # For address chains, the gap is a static instruction distance, not time.
    chains = Counter()
    gaps = Counter()
    for name,n,pc,op,args_,kind,role,origin,producer,depth,swap,prev in rows:
        if role==origin=='guest':
            gap=(int(pc,16)-int(producer,16))//4
            gaps[gap]+=n
            chains[name]+=n
    save(out/'chains.tsv','samples function',chains.most_common())
    save(out/'gaps.tsv','instruction_distance samples',sorted(gaps.items()))
    print('generated samples',sum(r[1] for r in rows),'loads',counts['instruction','load'])


if __name__=='__main__':
    main()
