// Portable synthetic tests for me3_trace_writer.h.
// Build with a C++23 compiler and pthread support where required.

#include "../../app/me3_src/me3_trace_writer.h"

#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

using me3trace::Writer;

struct Record {
  uint32_t ea;
  uint32_t value;
  uint32_t what;
};
static_assert(sizeof(Record) == 12);

std::vector<Record> ReadRecords(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  std::vector<Record> records;
  Record record{};
  while (input.read(reinterpret_cast<char*>(&record), sizeof(record))) records.push_back(record);
  assert(input.eof());
  return records;
}

std::string ReadText(const std::filesystem::path& path) {
  std::ifstream input(path);
  return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

void CheckNumberingAndMetadata(const std::filesystem::path& dir) {
  Writer writer;
  assert(writer.start(dir, 2));
  assert(writer.active());
  writer.record("C:/source/trace_sample.cpp", 42, 0x10203040, 0x50607080, 1, 17, "RenderThread");
  const auto first = writer.current_path();
  writer.stop();
  assert(!writer.active());
  assert(!writer.failed());
  assert(writer.blocks_written() == 1);
  assert(first.filename() == "miss_trace_1.bin");

  auto records = ReadRecords(first);
  assert(records.size() == 1);
  assert(records[0].ea == 0x10203040);
  assert(records[0].value == 0x50607080);
  assert((records[0].what & 0xFFFFFu) == 1);
  assert(((records[0].what >> 20) & 0xFu) == 1);
  assert((records[0].what >> 24) == 1);

  assert(writer.start(dir, 2));
  writer.record("C:/source/trace_sample.cpp", 42, 0xAABBCCDD, 0x11223344, 2, 17, "RenderThread");
  const auto second = writer.current_path();
  writer.stop();
  assert(second.filename() == "miss_trace_2.bin");
  records = ReadRecords(second);
  assert(records.size() == 1);
  assert((records[0].what & 0xFFFFFu) == 1);  // same file/line keeps its site ID
  assert(((records[0].what >> 20) & 0xFu) == 2);
  assert((records[0].what >> 24) == 1);  // guest thread ID remains stable across captures

  const std::string sites = ReadText(dir / "miss_trace_sites.txt");
  assert(sites == "1 trace_sample.cpp 42\n");
  const std::string threads = ReadText(dir / "miss_trace_threads.tsv");
  assert(threads == "thread\tguest_id\tname\n1\t17\tRenderThread\n");
}

void CheckBlockBound(const std::filesystem::path& dir) {
  Writer writer;
  assert(writer.start(dir, 1));
  for (uint32_t i = 0; i < 2048; ++i) writer.record("bound.cpp", 9, i, i + 1, 0, 0, "Bounded");
  assert(!writer.active());
  assert(!writer.failed());
  assert(writer.capacity_reached());
  assert(writer.blocks_written() == 1);
  const auto path = writer.current_path();
  writer.stop();
  const auto records = ReadRecords(path);
  assert(records.size() == 2048);
  assert(records.front().ea == 0);
  assert(records.back().ea == 2047);
}

void CheckConcurrentThreads(const std::filesystem::path& dir) {
  Writer writer;
  constexpr uint32_t kThreads = 8;
  constexpr uint32_t kPerThread = 300;
  assert(writer.start(dir, 16));
  std::array<std::thread, kThreads> workers;
  for (uint32_t t = 0; t < kThreads; ++t) {
    workers[t] = std::thread([&, t] {
      for (uint32_t i = 0; i < kPerThread; ++i)
        writer.record("parallel.cpp", 77, (t << 16) | i, i, 2, 100 + t, "Worker");
    });
  }
  for (auto& worker : workers) worker.join();
  writer.stop();
  assert(!writer.failed());
  assert(writer.blocks_written() == kThreads);
  const auto records = ReadRecords(writer.current_path());
  assert(records.size() == kThreads * kPerThread);
  std::array<uint32_t, kThreads> counts{};
  for (const Record& record : records) {
    const uint32_t thread_id = record.what >> 24;
    assert(thread_id >= 3 && thread_id < 3 + kThreads);
    ++counts[thread_id - 3];
  }
  for (uint32_t count : counts) assert(count == kPerThread);
}

void CheckExistingSessionMetadata(const std::filesystem::path& dir) {
  Writer writer;
  assert(writer.start(dir, 2));
  writer.record("C:/source/trace_sample.cpp", 42, 9, 10, 0, 17, "RenderThread");
  const auto path = writer.current_path();
  writer.stop();
  assert(path.filename() == "miss_trace_5.bin");
  const auto records = ReadRecords(path);
  assert(records.size() == 1);
  assert((records[0].what & 0xFFFFFu) == 1);
  assert((records[0].what >> 24) == 1);
  const std::string threads = ReadText(dir / "miss_trace_threads.tsv");
  assert(threads.find("thread\tguest_id\tname\n") == 0);
  const std::string stable_row = "1\t17\tRenderThread\n";
  const size_t stable_row_at = threads.find(stable_row);
  assert(stable_row_at != std::string::npos);
  assert(threads.find(stable_row, stable_row_at + stable_row.size()) == std::string::npos);
}

}  // namespace

int main() {
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto dir = std::filesystem::temp_directory_path() / ("me3_trace_writer_test_" + std::to_string(suffix));
  std::filesystem::create_directories(dir);
  CheckNumberingAndMetadata(dir);
  CheckBlockBound(dir);
  CheckConcurrentThreads(dir);
  CheckExistingSessionMetadata(dir);
  std::filesystem::remove_all(dir);
  return 0;
}
