"""Regression checks for the ME3 port of #795. Run with the same interpreter as profile_cpu."""
import csv
from pathlib import Path
import sys
import unittest

sys.path.insert(0,str(Path(__file__).resolve().parent))
import profile_cpu as p


def ins(op, reads=(), writes=(), args='', base=None, index=None, target=None):
    return op,args,set(reads),set(writes),base,index,target


class ProfileTests(unittest.TestCase):
    def test_roles(self):
        # x27 = guest base, x28 = context (opposite of fixed-context convention).
        seq = {0:ins('mov',['x1'],['x27'],'x27, x1'),
               4:ins('mov',['x0'],['x28'],'x28, x0'),
               8:ins('bl',[],p.CALLER),12:ins('ldr',[],['x6'],base='x28'),
               16:ins('ldr',[],['x7'],base='x27',index='x6'),
               20:ins('rev',['x7'],['x7']),24:ins('add',['x27','x7'],['x8'],'x8, x27, x7'),
               28:ins('ldr',[],['x9'],base='x8'),32:ins('ldr',[],['x0'],base='x0')}
        rows=list(p.classify(seq,{k:1 for k in seq}))
        self.assertEqual(rows[4][5:7],('guest','context'))
        self.assertEqual(rows[7][5:10],('guest','guest','0x10',2,1))
        self.assertEqual(rows[8][5],'unknown')

    def test_merge_and_overwrite(self):
        seq={0:ins('cbz',target=8),4:ins('mov',['x1'],['x0'],'x0, x1'),
             8:ins('ldr',[],['x5'],base='x0'),12:ins('mov',[],['x5'],'w5, #0'),
             16:ins('ldr',[],['x6'],base='x1',index='x5')}
        rows=list(p.classify(seq,{8:1,16:1}))
        self.assertEqual(rows[0][5],'unknown')
        self.assertEqual(rows[1][7],'')

    def test_distance_limit(self):
        seq={0:ins('ldr',[],['x5'],base='x1')}
        seq.update({i*4:ins('nop') for i in range(1,25)})
        seq[100]=ins('ldr',[],['x6'],base='x1',index='x5')
        self.assertEqual(next(p.classify(seq,{100:1}))[7],'')

    def test_archives(self):
        for build,total,capture,top in [(41,76714,7565,2730),(35,687,98,23)]:
            out=p.ROOT.parent/f'work/me3_perf_map/b{build}_cpu'
            def read(name):
                with (out/(name+'.tsv')).open() as f:
                    return list(csv.DictReader(f,delimiter='\t'))
            functions=read('functions')
            self.assertEqual(sum(int(r['samples']) for r in functions),total)
            self.assertEqual(next(int(r['samples']) for r in functions if '::CaptureDelta(' in r['symbol']),capture)
            self.assertEqual(next(int(r['samples']) for r in functions if r['symbol']=='sub_82921FC8'),top)
            rows=read('pcs')
            self.assertEqual(sum(int(r['samples']) for r in rows),
                             sum(int(r['samples']) for r in functions if r['kind']=='generated'))
            if build==41:
                hit={r['pc']:r for r in rows}
                self.assertEqual(hit['0xca0f20']['address'],'guest')
                self.assertEqual(hit['0xc9f4e0']['producer_pc'],'0xc9f4d4')
                self.assertEqual(hit['0x17067d8']['producer_pc'],'0x17067ac')
                self.assertEqual(hit['0x3983aa0']['producer_pc'],'0x3983a88')
                self.assertEqual(hit['0x1832764']['producer_kind'],'context')


if __name__=='__main__':
    unittest.main()
