// TU6 local campaign layer only; nothing here queries or supplies online readiness.
// PosX/PosY are stock galaxy-wide *cluster* coordinates, never system-local ones.
#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace me3::reaper_map {
struct Entry {
  uint32_t system_id, cluster_tlk, system_tlk;
  uint16_t cluster_x, cluster_y;
  uint8_t region;
};
inline constexpr Entry systems[] = {
#include "me3_reaper_systems_tu6.inc"
};
inline constexpr size_t count = sizeof(systems)/sizeof(*systems);
static_assert(count == 74);
constexpr bool ValidCatalog() {
  for (size_t i=0;i<count;++i) {
    const auto& s=systems[i];
    if ((i && systems[i-1].system_id>=s.system_id) || s.system_id%100 ||
        s.cluster_x>1024 || s.cluster_y>1024 || s.region>=5 || !s.cluster_tlk || !s.system_tlk) return false;
  }
  return true;
}
static_assert(ValidCatalog());
constexpr size_t Find(uint32_t id) {
  size_t lo=0,hi=count;
  while (lo<hi) {auto m=lo+(hi-lo)/2;if(systems[m].system_id<id)lo=m+1;else hi=m;}
  return lo<count && systems[lo].system_id==id ? lo : count;
}
struct Record {uint32_t id; bool detected;};
struct ClusterMarker {
  uint32_t cluster_tlk;
  uint16_t x, y;
  uint8_t region, detections;
};
struct Markers {std::array<ClusterMarker,count> rows{}; size_t size=0;};
struct RegionStat {
  uint8_t detected=0, observed=0;
  constexpr unsigned Percent() const {return observed?(unsigned(detected)*100u+observed/2u)/observed:0;}
};
using Regions=std::array<RegionStat,5>;
constexpr RegionStat PooledRegions(const Regions& regions) {
  RegionStat pooled{};
  for(const auto& row:regions){pooled.detected+=row.detected;pooled.observed+=row.observed;}
  return pooled;
}

// The owner must start a generation at *every* selection/load or new game.
// Never retain a filesystem/profile path; stale/damaged/unsupported input fails closed.
class Snapshot {
 public:
  uint64_t BeginSelection() {++generation_; valid_=false; present_={}; observed_={};return generation_;}
  bool Accept(uint64_t generation, unsigned version, const Record* rows, size_t n) {
    if(generation==0 || generation!=generation_) return false;
    valid_=false; present_={}; observed_={};
    if(version<58 || version>59 || n>4096 || (n && !rows)) return false;
    std::array<uint8_t,count> evidence{};
    for(size_t j=0;j<n;++j) {
      size_t i=Find(rows[j].id); if(i==count)continue;
      evidence[i]|=rows[j].detected?2u:1u;
    }
    Publish(evidence);return true;
  }
  // Verified live game array layout; raw save file encoding is not used.
  bool AcceptRuntimeV59(uint64_t generation, unsigned version, const uint8_t* bytes,
                        size_t length, size_t n) {
    if(generation==0 || generation!=generation_) return false;
    valid_=false; present_={}; observed_={};
    if(version<58 || version>59 || n>4096 || length!=n*12 || (n && !bytes)) return false;
    std::array<uint8_t,count> evidence{};
    for(size_t j=0;j<n;++j) {
      const auto* p=bytes+j*12;
      uint32_t id=(uint32_t(p[0])<<24)|(uint32_t(p[1])<<16)|(uint32_t(p[2])<<8)|p[3];
      size_t i=Find(id);if(i==count)continue;
      evidence[i]|=(p[8]&0x80u)?2u:1u;
    }
    Publish(evidence);return true;
  }
  Regions RegionCounts() const {
    Regions result{};
    if(valid_)for(size_t i=0;i<count;++i)if(observed_[i]){
      auto& slot=result[systems[i].region];++slot.observed;if(present_[i])++slot.detected;
    }
    return result;
  }
  bool has_snapshot()const{return valid_;}
  std::array<uint8_t,count> ExportEvidence() const {
    std::array<uint8_t,count> encoded{};
    if(valid_)for(size_t i=0;i<count;++i)if(observed_[i])encoded[i]=present_[i]?2:1;
    return encoded;
  }
  bool SameEvidence(const Snapshot& other)const {
    return valid_==other.valid_ && present_==other.present_ && observed_==other.observed_;
  }
  Markers Clusters()const{
    Markers m;
    if(!valid_)return m;
    for(size_t i=0;i<count;++i)if(present_[i]) {
      const auto& s=systems[i];size_t j=0;
      for(;j<m.size && m.rows[j].cluster_tlk!=s.cluster_tlk;++j){}
      if(j==m.size)m.rows[m.size++]={s.cluster_tlk,s.cluster_x,s.cluster_y,s.region,0};
      ++m.rows[j].detections;
    }
    return m;
  }
 private:
  void Publish(const std::array<uint8_t,count>& evidence) {
    for(size_t i=0;i<count;++i) {
      // Duplicate agreements count once. 3 = contradictory; that system is
      // unknown, not a counted negative and not a counted detection.
      observed_[i]=evidence[i]==1 || evidence[i]==2;
      present_[i]=evidence[i]==2;
    }
    valid_=true;
  }
  uint64_t generation_=0; bool valid_=false;std::array<bool,count> present_{},observed_{};
};
}  // namespace me3::reaper_map

