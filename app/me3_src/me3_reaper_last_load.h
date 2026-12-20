#pragma once
#include "me3_reaper_map.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace me3::reaper_map::last_load {
constexpr uint32_t kMaxSave=8*1024*1024;
constexpr size_t kCareer=64,kFilename=32;
struct Key {
  uint64_t profile=0;
  std::array<char16_t,kCareer> career{};
  std::array<char,kFilename> filename{};
  bool operator==(const Key&) const=default;
};
struct Fingerprint {
  uint32_t size=0;
  uint64_t digest=0;
  bool operator==(const Fingerprint&) const=default;
};
struct Entry {
  Key key{};
  Fingerprint file{};
  std::array<uint8_t,count> evidence{};
};
inline uint64_t Hash(std::span<const uint8_t> bytes) {
  uint64_t h=14695981039346656037ull;
  for(const auto b:bytes)h=(h^b)*1099511628211ull;
  return h;
}
template <typename Char,size_t N>
std::basic_string_view<Char> Part(const std::array<Char,N>& text) {
  const auto end=std::find(text.begin(),text.end(),Char{});
  if(end==text.end() || std::any_of(end,text.end(),[](Char c){return c!=Char{};}))return {};
  return {text.data(),static_cast<size_t>(end-text.begin())};
}
inline bool SafeCareer(std::u16string_view s) {
  if(s.empty() || s==u"." || s==u".." || s.front()==u' ' || s.back()==u' ' || s.back()==u'.')return false;
  for(const char16_t c:s)if(c<0x20 || c==u'/' || c==u'\\' || c==u':' || c==u'?' || c==u'*' ||
                            c==u'"' || c==u'<' || c==u'>' || c==u'|')return false;
  return true;
}
inline bool SafeFilename(std::string_view s) {
  for(const auto name:{"AutoSave.xbsav","ChapterSave.xbsav","QuickSave.xbsav","NewGamePlusSave.xbsav","LegendSave.xbsav"})
    if(s==name)return true;
  if(s.size()!=15 || !s.starts_with("Save_") || !s.ends_with(".xbsav"))return false;
  return std::all_of(s.begin()+5,s.begin()+9,[](char c){return c>='0' && c<='9';});
}
inline bool Valid(const Entry& e) {
  return e.key.profile && SafeCareer(Part(e.key.career)) && SafeFilename(Part(e.key.filename)) &&
      e.file.size>=8 && e.file.size<=kMaxSave && std::all_of(e.evidence.begin(),e.evidence.end(),[](uint8_t v){return v<=2;});
}
constexpr size_t kBytes=4+8+4+8+2*kCareer+kFilename+count+8;
using Bytes=std::array<uint8_t,kBytes>;
inline Bytes Encode(const Entry& e) {
  Bytes out{};
  size_t offset=0;
  const auto put=[&](uint64_t x,unsigned n) {
    for(unsigned i=0;i<n;++i){out[offset++]=static_cast<uint8_t>(x);x>>=8;}
  };
  put(0x3147574d,4);put(e.key.profile,8);put(e.file.size,4);put(e.file.digest,8);
  for(auto c:e.key.career)put(c,2);
  for(auto c:e.key.filename)put(static_cast<uint8_t>(c),1);
  for(auto c:e.evidence)put(c,1);
  put(Hash(std::span(out).first(kBytes-8)),8);
  return out;
}
inline bool Decode(const Bytes& data,Entry& e) {
  size_t offset=0;
  const auto get=[&](unsigned n) {
    uint64_t v=0;
    for(unsigned i=0;i<n;++i)v|=uint64_t(data[offset++])<<(8*i);
    return v;
  };
  if(get(4)!=0x3147574d)return false;
  e={};e.key.profile=get(8);e.file.size=static_cast<uint32_t>(get(4));e.file.digest=get(8);
  for(auto& c:e.key.career)c=char16_t(get(2));
  for(auto& c:e.key.filename)c=char(get(1));
  for(auto& c:e.evidence)c=uint8_t(get(1));
  return get(8)==Hash(std::span(data).first(kBytes-8)) && Valid(e);
}
inline Snapshot DecodeEvidence(const Entry& e) {
  std::array<Record,count> records{};
  size_t n=0;
  for(size_t i=0;i<e.evidence.size();++i)
    if(e.evidence[i])records[n++]={systems[i].system_id,e.evidence[i]==2};
  Snapshot dst;
  const auto seq=dst.BeginSelection();
  if(Valid(e))dst.Accept(seq,59,records.data(),n);
  return dst;
}
}
