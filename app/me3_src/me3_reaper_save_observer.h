#pragma once
#include "me3_reaper_map.h"

namespace me3::reaper_map {
bool ObserverEnabled();
void ObserverInvalidate();
void ObserverRefreshStartup(uint8_t* base);
class ScopedSelectedLoad {
 public:
  explicit ScopedSelectedLoad(bool enabled);
  ~ScopedSelectedLoad();
  ScopedSelectedLoad(const ScopedSelectedLoad&)=delete;
  ScopedSelectedLoad& operator=(const ScopedSelectedLoad&)=delete;
 private:
  uint64_t generation_{};
};
Markers ObservedClusters();
Regions ObservedRegions();
bool ObserverHasSnapshot();
}
