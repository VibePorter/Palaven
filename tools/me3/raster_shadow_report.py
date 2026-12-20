"""Summarize the last appended conservative raster shadow session (no FPS verdict)."""
import argparse,re
from pathlib import Path

def report(text):
 lines=text.splitlines()
 starts=[i for i,line in enumerate(lines) if '[me2-deko]' in line and 'built ' in line]
 if not starts:raise ValueError('Missing build/session marker')
 lines=lines[starts[-1]:]
 if not any('[me3-raster-coverage] full-cell proof true' in line or
            '[me3-raster-coverage] full-cell proof 1 ' in line for line in lines):
  raise ValueError('Missing conservative cell coverage startup marker')
 if not any('[me3-occlusion] on: mode 1 ' in line for line in lines):
  raise ValueError('Expected shadow mode 1')
 pat=re.compile(r'\[me3-raster-audit\] matched (\d+) issues: CPU hidden GPU zero (\d+) nonzero (\d+); CPU visible GPU zero (\d+) nonzero (\d+)')
 counts=[0]*5;reports=0
 for line in lines:
  if m:=pat.search(line):
   row=list(map(int,m.groups()))
   if row[0]!=sum(row[1:]):raise ValueError('Inconsistent late-query report')
   counts=[a+b for a,b in zip(counts,row)];reports+=1
 if not reports or not counts[0]:raise ValueError('No matched late GPU results; no validation evidence')
 details=[line for line in lines if '[me3-raster-miss]' in line]
 matched,hidden_zero,hidden_visible,visible_zero,visible_nonzero=counts
 hidden=hidden_zero+hidden_visible
 verdict=('MISMATCH: keep live culling disabled' if hidden_visible else
          'NO HIDDEN PREDICTIONS: no culling validation' if not hidden else
          'No mismatches observed; review scene/motion coverage and worker cost before live A/B')
 return dict(matched=matched,reports=reports,hidden_zero=hidden_zero,hidden_visible=hidden_visible,
             visible_zero=visible_zero,visible_nonzero=visible_nonzero,hidden_share=hidden/matched,
             mismatch_details=details,verdict=verdict)

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('log',type=Path);a=p.parse_args()
 try:r=report(a.log.read_text(encoding='utf-8',errors='replace'))
 except ValueError as e:p.exit(2,str(e)+'\n')
 print(f"{r['reports']} reports, {r['matched']} matched issues, {r['hidden_share']:.1%} predicted hidden")
 print(f"CPU hidden: GPU zero {r['hidden_zero']}, nonzero {r['hidden_visible']}")
 print(f"CPU visible: GPU zero {r['visible_zero']}, nonzero {r['visible_nonzero']}")
 print(r['verdict'])
 for line in r['mismatch_details']:print(line)
if __name__=='__main__':main()
