#include "../me3_src/me3_reaper_map.h"
#include <cassert>
using namespace me3::reaper_map;
int main() {
 Snapshot v;assert(!v.has_snapshot() && !v.Clusters().size);
 const Regions uneven={RegionStat{1,1},RegionStat{1,9},RegionStat{},RegionStat{},RegionStat{}};
 assert(PooledRegions(uneven).detected==2 && PooledRegions(uneven).observed==10);
 assert(PooledRegions(uneven).Percent()==20 && 100-PooledRegions(uneven).Percent()==80);
 assert(PooledRegions(Regions{}).observed==0);
 const Record rows[]={{10100,true},{40100,true},{410000,true},{410100,true},{430000,false},{999999,true}};
 auto a=v.BeginSelection();assert(v.Accept(a,59,rows,6));auto m=v.Clusters();assert(m.size==3);
 assert(m.rows[2].cluster_tlk==systems[Find(410100)].cluster_tlk && m.rows[2].detections==2);
 auto b=v.BeginSelection();assert(!v.has_snapshot() && !v.Clusters().size);
 assert(!v.Accept(a,59,rows,6));assert(!v.Accept(b,57,rows,6));assert(!v.Accept(b,59,nullptr,1));
 const Record duplicate[]={{10100,true},{10100,false}};assert(v.Accept(b,59,duplicate,2));assert(!v.RegionCounts()[1].observed);
 const Record repeated[]={{170000,true},{170000,true},{170100,false},{170200,false},{999999,true}};
 const unsigned reg=systems[Find(10100)].region;
 const Record local[]={{10100,true},{10100,true},{10100,true}};
 assert(v.Accept(b,58,local,3));
 assert(v.RegionCounts()[reg].detected==1 && v.RegionCounts()[reg].observed==1 && v.RegionCounts()[reg].Percent()==100);
 assert((RegionStat{1,3}.Percent()==33));assert((RegionStat{2,3}.Percent()==67));assert((RegionStat{}.Percent()==0));
 assert(v.Accept(b,59,repeated,5));
 unsigned total=0;for(auto u:v.RegionCounts())total+=u.observed;assert(total<=3);
 assert(v.Accept(b,59,nullptr,0) && v.has_snapshot() && !v.Clusters().size);
 assert(v.Accept(b,59,rows+4,2) && v.has_snapshot() && !v.Clusters().size);
 const uint8_t runtime[]={0,0,0x27,0x74,0,0,0,0,0x80,0,0,0,0,0,0x9c,0xa4,0,0,0,0,0,0,0,1};
 assert(v.AcceptRuntimeV59(b,59,runtime,sizeof(runtime),2));
 auto drawn=v.Clusters();assert(drawn.size==1 && drawn.rows[0].cluster_tlk==systems[Find(10100)].cluster_tlk);
 assert(!v.AcceptRuntimeV59(b,59,runtime,23,2) && !v.has_snapshot());
 assert(v.AcceptRuntimeV59(b,58,runtime,24,2));
 assert(v.RegionCounts()[reg].detected==1 && v.RegionCounts()[reg].observed==1);
 assert(!v.AcceptRuntimeV59(b,57,runtime,24,2));
 assert(!v.AcceptRuntimeV59(b,59,nullptr,12,1));
 assert(!v.AcceptRuntimeV59(b,59,runtime,24,9000));
}



