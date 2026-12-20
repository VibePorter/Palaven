"""Offline B55 early-writeback prototype for the two TU6 shader setters."""
from pathlib import Path
import hashlib, re
ROOT=Path(__file__).resolve().parents[2]
OUT=ROOT/'out/stage2b_offline'
# Half-open, zero-based source ranges within each SHA-pinned definition.
SITES={
 '82E8A1B8':(207,'50973bb8884b966726ec5cae027498e24820f77115c191447a6041a9bd98a67b',
             [(65,85),(86,101),(110,125),(126,136),(189,200)]),
 '82E8A470':(51,'b28953637956edd0e6dc007fb2741bde57a57108f8f59c1cc0e791ccdfdc5af7',
             [(30,36),(76,96),(97,108),(121,136),(137,147),(200,211)])}
REG=re.compile(r'\bctx\.(r(?:[3-9]|1[012]))\b')


def block(lines):
    last,live={},set()
    for i,line in enumerate(lines):
        s=line.strip()
        if s.startswith('//'):continue
        if any(x in s for x in ('goto ', 'ctx,', 'return', 'REX_LOOP', 'RexWatchN', ':')):
            raise ValueError(f'not a straight-line block: {line}')
        w=re.fullmatch(r'ctx\.(r\d+)\.[us]64 = (.*);',s)
        if not w and re.match(r'ctx\.r\d+\.\w+\s*=',s):
            raise ValueError('partial register write')
        live.update(set(REG.findall(w[2] if w else s))-last.keys())
        if w:last[w[1]]=i
    result=['\t{']
    for r in last:
        result.append(f'\t\tPPCRegister fast_{r}'+(f' = ctx.{r};' if r in live else '{};'))
    for i,line in enumerate(lines):
        result.append('\t'+REG.sub(lambda m:'fast_'+m[1] if m[1] in last else m[0],line))
        for r,pos in last.items():
            if pos==i:result.append(f'\t\tctx.{r} = fast_{r};')
    return result+['\t}']


def transform(body,addr,only=None):
    _,digest,spans=SITES[addr]
    if hashlib.sha256(body.encode()).hexdigest()!=digest:raise ValueError('unexpected TU6 body')
    lines=body.splitlines()
    if only is not None:spans=[spans[only]]
    for i,j in reversed(spans):lines[i:j]=block(lines[i:j])
    result='\n'.join(lines)
    effects=r'\b(?:REX_(?:LOAD|STORE)\w+|RexWatchN|(?:__imp__)?sub_[A-F0-9]{8})\('
    assert re.findall(effects,body)==re.findall(effects,result)
    return result


def main():
    variants=[]
    for addr,(part,_,spans) in SITES.items():
        src=(ROOT/f'out/trace55/gen/sa2_recomp.{part}.cpp').read_text()
        sig=f'DEFINE_REX_FUNC(sub_{addr})'
        i=src.index(sig)
        body=src[i:src.index('\n}',i)+2]
        changed=transform(body,addr)
        for a,b in spans:
            try:transform(body.replace(body.splitlines()[a], 'goto changed;'),addr)
            except ValueError:pass
            else:raise AssertionError('mutation accepted')
        cases=[('early',changed)]+[(f'region{i}',transform(body,addr,i)) for i in range(len(spans))]
        for prefix,code in [('original',body)]+cases:
            variants.append(code.replace(sig,f'extern "C" __declspec(noinline) void {prefix}_{addr}(PPCContext& __restrict ctx, uint8_t* base)'))
        variants.append(f'static Fn cases_{addr}[] = {{'+','.join(f'{name}_{addr}' for name,_ in cases)+'};')
        print(addr,len(spans),'regions, GPR references',len(REG.findall(body)),len(REG.findall(changed)))
    OUT.mkdir(exist_ok=True)
    (OUT/'shader_variants.inc').write_text('\n'.join(variants)+'\n')


if __name__=='__main__':main()
