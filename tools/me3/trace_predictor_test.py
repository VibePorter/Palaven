"""Small synthetic B55-shaped predictor experiment, never a game run."""
import sys, struct, random, tempfile, csv
from pathlib import Path
sys.path.insert(0,str(Path(__file__).resolve().parent))
import trace_predictor as p

def row(cycles,total):
    return cycles,0,0,0,total,0

def test_select():
    threads = {1:(18,'X824DFBB8 (F80000EC)'),7:(23,'X824DFBB8 (F8000144)'),
               8:(5,'X82BEC130 (F8000028)')}
    assert p.tr.render_ids(threads, 7) == {7}
    for bad in (None, 8, 999):
        try:
            p.tr.render_ids(threads, bad)
        except SystemExit:
            continue
        raise AssertionError('ambiguous or invalid render ID accepted')
    a={'none':row(100,300),'fast':row(80,290),'steady':row(95,295)}
    b={'none':row(100,300),'fast':row(105,290),'steady':row(96,294)}
    assert p.choose([a,b])=='steady'
    b['steady']=row(90,301)
    assert p.choose([a,b])=='none'
    assert p.choose([{'none':row(100,300),'tie':row(100,300)}])=='none'

def make(path, seed):
    rng=random.Random(seed)
    with path.open('wb') as f:
        def access(sid,ea,value=0):
            f.write(struct.pack('<III',ea,value,(7<<24)|sid))
        for i in range(12000):
            ptr=0xa0000000+1024*rng.randrange(65536)
            access(10,0xa5000000+(i%32)*4,ptr)
            for k in range(52):
                access(11,0xa6000000+4*k)
            access(1,0xa7000000,ptr)
            access(2,ptr+224)

def test_fixture():
    with tempfile.TemporaryDirectory(dir=p.GEN.parent) as tmp:
        out=Path(tmp)
        sites={1:('sa2_recomp.47.cpp',12580),2:('sa2_recomp.47.cpp',12583),
               10:('sa2_recomp.105.cpp',10646),11:('mock.cpp',2)}
        p.verify_sources(sites)
        paths=[out/f'miss_trace_{i}.bin' for i in (1,2,10)]
        for i,path in enumerate(paths):make(path,i)
        threads={7:(1,'X824DFBB8 (00000001)')}
        assert p.tr.validate_traces(out,sites,threads)[0]==paths
        try:p.tr.validate_traces(out,sites,threads,True)
        except SystemExit as exc:assert 'incomplete' in str(exc)
        else:raise AssertionError('short B55 accepted')
        counts={t:[[12000]*3]+[[0]*3]*3 for t in paths}
        exe,_=p.tr.ensure_replay(out,None,True)
        winner=p.experiment(exe,paths,counts,sites,7,out)
        rows=list(csv.DictReader((out/'scores.tsv').open(),delimiter='\t'))
        assert {r['set'] for r in rows if r['split']=='holdout'}=={'none',winner}
        assert '10 lines 224' in (out/'candidates.tsv').read_text()
        assert 'trail of thread 7' in (out/'miss_trace_1_trail_82A0D17C_helper.txt').read_text()
        assert winner.startswith('early_'),winner
        print('PASS synthetic early hint and held-out replay')
if __name__=='__main__':
    test_select()
    test_fixture()
