"""Bounded write-through guest GPR cache, emitted into build-local source copies.

Every original ctx write remains at its original statement. Full register bits
are copied into a local immediately afterwards. Calls, unknown syntax, labels
and control-flow edges invalidate the cache. Verify variants compare each cached
read with authoritative ctx and recover it on mismatch. No Stage 2b ABI change.
"""
import argparse,hashlib,json,re
from pathlib import Path
REG=re.compile(r'\bctx\.(r(?:[3-9]|1[012]))\b')
WRITE=re.compile(r'^(\s*)ctx\.(r(?:[3-9]|1[012]))\.([us](?:8|16|32|64)) = (.*);$')
NAME=re.compile(r'([A-Za-z_][A-Za-z0-9_:]*(?:<[A-Za-z0-9_ ]+>)?)\s*\(')
KNOWN=re.compile(r'^(?:REX_(?:LOAD|STORE)_[A-Z0-9_]+|REX_(?:RAW_ADDR|PHYS_HOST_OFFSET|CHAIN_STORE|CARD)|'
                 r'__builtin_(?:bswap32|bswap64|clz|clzll)|'
                 r'(?:u?int(?:8|16|32|64)_t|u(?:8|16|32|64)|int|float|double|if)|compare(?:<\w+>)?)$')
MARKER='// ME3 write-through register cache (tools/me3/register_cache.py)'

def transform(body,address):
 if MARKER in body:raise ValueError('already transformed')
 if not body.startswith('DEFINE_REX_FUNC(sub_'+address+') {'):raise ValueError('wrong function')
 lines=body.splitlines(keepends=True);valid=set();used=set();out=[];hits=loads=writes=0
 for line in lines[1:-1]:
  st=line.strip()
  if not st or st.startswith('//'):out.append(line);continue
  # Inline data / preprocessor forms and scope edges are conservative barriers.
  names=NAME.findall(line)
  safe=not ('{' in st or '}' in st or st.startswith('#') or st.endswith(':') or
            re.search(r'\bctx\b(?!\.)',line) or re.search(r'&\s*ctx\.',line) or
            any(not KNOWN.fullmatch(name) for name in names))
  write=WRITE.match(line)
  rhs=write[4] if write else line
  if re.search(r'ctx\.r\d+\.(?:u|s)\d+\s*(?:[+*/|&^-]?=|\+\+|--)',rhs):safe=False
  if not write and re.search(r'(?:\+\+|--)\s*ctx\.|ctx\.r\d+\s*=',line):safe=False
  if not safe:
   out.append(line);valid.clear();continue
  regs=list(dict.fromkeys(REG.findall(rhs)))
  for r in regs:
   used.add(r)
   if r not in valid:
    out.append('\tgl_'+r+' = ctx.'+r+';\n');valid.add(r);loads+=1
   else:hits+=1
  def read(m):
   r=m[1];return f'me3::regcache::Read<Verify>(gl_{r},ctx.{r},0x{address},'+r[1:]+')'
  if write:
   out.append(write[1]+'ctx.'+write[2]+'.'+write[3]+' = '+REG.sub(read,rhs)+';\n')
   r=write[2];used.add(r);valid.add(r);writes+=1
   out.append('\tgl_'+r+' = ctx.'+r+';\n')
  else:out.append(REG.sub(read,line))
  if 'goto ' in st or st=='return;':valid.clear()
 if not hits:raise ValueError('no repeated reads to cache')
 decl=''.join('\tPPCRegister gl_'+r+'{};\n' for r in sorted(used,key=lambda x:int(x[1:])))
 variant=(MARKER+'\ntemplate<bool Verify>\n[[gnu::noinline]] static void RegCache_'+address+
          '(PPCContext& __restrict ctx,uint8_t* base) {\n'+decl+''.join(out)+'}\n')
 head=lines[0]+f'\tif (const int mode=Me3RegisterCacheMode()) {{\n\t\tif(mode==2) RegCache_{address}<true>(ctx,base);\n\t\telse RegCache_{address}<false>(ctx,base);\n\t\treturn;\n\t}}\n'
 return variant+head+''.join(lines[1:]),dict(hits=hits,initial_loads=loads,writes=writes,registers=len(used))

def extract(text,address):
 i=text.index('DEFINE_REX_FUNC(sub_'+address+') {');j=text.index('\n}',i)+2
 return i,j,text[i:j]

def emit(source,out,sites):
 out.mkdir(parents=True,exist_ok=True);records=[]
 pending={}
 for address,pin in sites.items():
  candidates=[]
  for p in source.glob('sa2_recomp.*.cpp'):
   text=p.read_text(encoding='utf-8')
   if 'DEFINE_REX_FUNC(sub_'+address+') {' in text:candidates.append((p,text))
  if len(candidates)!=1:raise ValueError(address+': missing/duplicate body')
  p,text=candidates[0];i,j,body=extract(text,address)
  sha=hashlib.sha256(body.encode()).hexdigest()
  if pin and pin!=sha:raise ValueError(address+': source drift')
  changed,stats=transform(body,address)
  pending.setdefault(p.name,text)
  pending[p.name]=pending[p.name].replace(body,changed,1)
  records.append(dict(address=address,file=p.name,sha256=sha,**stats))
 for name,text in pending.items():
  (out/name).write_text('#include "me3_src/me3_register_cache.h"\n'+text,encoding='utf-8')
 (out/'manifest.json').write_text(json.dumps(records,indent=2))
 return records

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--gen',type=Path,required=True);p.add_argument('--out',type=Path,required=True);p.add_argument('--sites',type=Path,required=True);p.add_argument('--cmake',action='store_true');a=p.parse_args()
 rows=emit(a.gen,a.out,json.loads(a.sites.read_text()))
 if a.cmake:print(';'.join(dict.fromkeys(r['file'] for r in rows)))
 else:print('Register cache:',len(rows),'functions,',sum(x['hits'] for x in rows),'cached register reads')
if __name__=='__main__':main()
