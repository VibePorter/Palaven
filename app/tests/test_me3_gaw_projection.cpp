#include "../me3_src/me3_gaw_projection.h"
#include <cassert>
#include <cmath>
using namespace me3::reaper_map;
int main() {
  Snapshot v;
  Record r[]={{10100,true},{40100,true},{430000,true}};
  assert(v.Accept(v.BeginSelection(),59,r,3));
  auto p=ProjectMarkers(v.Clusters());
  assert(p.valid && p.size==3);
  assert(p.pins[0].x>130 && p.pins[0].x<155 && p.pins[0].y>310 && p.pins[0].y<335);
  assert(p.pins[1].y>p.pins[0].y);
  Markers full{};
  for(const Entry& e:systems){
    bool seen=false;for(size_t i=0;i<full.size;++i)if(full.rows[i].cluster_tlk==e.cluster_tlk)seen=true;
    if(!seen)full.rows[full.size++]={e.cluster_tlk,e.cluster_x,e.cluster_y,e.region,1};
  }
  assert(full.size==27 && ProjectMarkers(full).valid);
  full.rows[0].x=1100;
  assert(!ProjectMarkers(full).valid);
}
