// WSL host checks. The archived reference is a test dependency only.
#include "me3_trail_service.h"
#include <rex/trail.h>
#include <cassert>
#include <cstdio>
#include <fstream>
#include <memory>
#include <thread>
#include <vector>

namespace me3_trail { Ring ring; }
using namespace me3_trail;

static void TestMonitor() {
  Monitor m;
  for (int delta : {-5, 0, 7, 100}) {
    m.Reset(0, true, 0);
    uint64_t ticks = 1;
    uint32_t visits = 0xfffff000u;
    assert(!m.Sample(30000, ticks, visits));
    for (int i = 0; i < 24; ++i) {
      visits += 2000;
      ticks += 2000 * (100 + (m.Asking() ? delta : 0));
      assert(m.Sample(30500+i*500, delta == 100 ? 0 : ticks, visits) == (i==23));
    }
    assert(m.quiet == (delta >= 0));
    if (m.quiet) {
      assert(!m.Asking());
      m.Sample(m.deadline, ticks, visits);
      assert(m.Asking() && m.phase == -1);
    }
  }
  m.Reset(-1, true, 0);
  assert(m.quiet && !m.automatic && !m.Asking());
  m.Reset(1, true, 0);
  assert(!m.quiet && !m.automatic && m.Asking());
  m.Reset(0, false, 0);
  assert(!m.automatic && m.Asking());
}

static void TestQueue() {
  int render = 0, other = 0;
  unsigned evaluated = 0;
  ME3_TRAIL_LOAD(render, ++evaluated);
  ring.owner.store(&render);
  ME3_TRAIL_LOAD(other, ++evaluated);
  assert(!evaluated);
  ring.next = UINT32_MAX-31;
  for (unsigned i=0;i<32;++i) ME3_TRAIL_LOAD(render, 0xffffffc0u + i);
  assert(ring.published.load()==0 && ring[kMask]==kLine);
  Consumer c;
  c.Reset(ring, 0, 1500);
  assert(c.Pump(ring,kSize,1,[](uint32_t){assert(false);})==0 && c.overruns==1);
  c.Reset(ring, 0, 1500);
  std::atomic<bool> done{false};
  std::thread producer([&]{
    for (unsigned i=0;i<2000000;++i) ME3_TRAIL_LOAD(render, (i%19000)*64);
    done.store(true);
  });
  do {
    unsigned asks=0;
    assert(c.Pump(ring,ring.published.load(),23,[&](uint32_t x){assert(x<=kLine);++asks;})<=1024);
    assert(asks<=23);
  } while (!done.load());
  producer.join();
  ring.owner.store(nullptr);
}

static void Compare(const char* path) {
  auto q = std::make_unique<Ring>();
  auto ref = std::make_unique<uint32_t[]>(kSize);
  rex::trail::Follower control;
  Consumer test;
  q->next = UINT32_MAX-65535;
  control.Start(ref.get(), q->next);
  test.Reset(*q, q->next, 1500);
  std::ifstream in(path,std::ios::binary);
  uint32_t ea;
  unsigned n = 0;
  while (in.read(reinterpret_cast<char*>(&ea),4)) {
    ref[q->next & kMask] = ea >> 6;
    q->Write(ea);
    if (++n % 32) continue;
    auto end = q->published.load();
    std::vector<uint32_t> a,b;
    control.Step(end,1024,256,[&](uint32_t x){a.push_back(x);});
    test.Pump(*q,end,256,[&](uint32_t x){b.push_back(x);});
    assert(a==b && b.size()<=256);
  }
  assert(n>100000 && control.counts.asked>0);
  assert(test.follower.counts.entries==control.counts.entries);
  std::printf("PASS %u visits, %llu matching requests (32-entry publication)\n",n,
              static_cast<unsigned long long>(control.counts.asked));
}
int main(int argc,char** argv) {
  TestQueue();
  TestMonitor();
  assert(argc==4);
  for(int i=1;i<argc;++i)Compare(argv[i]);
}
