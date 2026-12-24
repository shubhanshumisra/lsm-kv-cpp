// RocksDB-db_bench-compatible flags: --benchmarks=fillseq,fillrandom,readrandom,readseq,overwrite
//   --num=N --reads=N --threads=T --key_size=16 --value_size=100 --sync=0|1 --db=path
//   --cache_size=bytes --write_buffer_size=bytes --bloom_bits=10 --rate_limit=bytes/s --fullfsync=0|1
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "lsm/db.h"
#include "lsm/env.h"

using namespace lsm;

namespace {

struct Flags {
  std::string benchmarks = "fillseq,readrandom,fillrandom,readrandom";
  int64_t num = 1000000;
  int64_t reads = -1;
  int threads = 1;
  int key_size = 16;
  int value_size = 100;
  bool sync = false;
  bool fullfsync = true;
  std::string db = "bench-db";
  size_t cache_size = 256 << 20;
  size_t write_buffer_size = 64 << 20;
  int bloom_bits = 10;
  uint64_t rate_limit = 0;
  bool wait_compaction = true;
  int seed = 1;
};

std::string MakeKey(int64_t i, int key_size) {
  char buf[64];
  std::snprintf(buf, sizeof(buf), "%016lld", static_cast<long long>(i));
  std::string k(buf);
  if (static_cast<int>(k.size()) < key_size) k.append(key_size - k.size(), 'k');
  return k.substr(k.size() - key_size);
}

struct RandomValue {
  std::string pool;
  explicit RandomValue(int seed) {
    std::mt19937 rng(seed);
    pool.resize(1 << 20);
    for (auto& c : pool) c = 'a' + rng() % 26;
  }
  std::string_view Get(size_t off, int size) const { return std::string_view(pool).substr(off % (pool.size() - size), size); }
};

struct Result {
  std::string name;
  double ops_per_sec = 0, micros_per_op = 0, mb_per_sec = 0, secs = 0;
  int64_t ops = 0;
};

void Report(const Result& r, const Flags& f, DB* db) {
  DBStats st = db->GetStats();
  std::printf("%-12s : %8.3f micros/op %10.0f ops/sec %8.1f MB/s  (%lld ops, %d threads, %.2fs) %s stalls=%.0fms cache_hit=%.1f%%\n",
              r.name.c_str(), r.micros_per_op, r.ops_per_sec, r.mb_per_sec, static_cast<long long>(r.ops), f.threads, r.secs,
              st.level_summary.c_str(), st.stall_micros / 1000.0,
              (st.cache_hits + st.cache_misses) ? 100.0 * st.cache_hits / (st.cache_hits + st.cache_misses) : 0.0);
  std::fflush(stdout);
}

Result RunThreads(const std::string& name, int threads, int64_t total_ops, int bytes_per_op,
                  const std::function<void(int, int64_t, int64_t)>& fn) {
  auto t0 = std::chrono::steady_clock::now();
  std::vector<std::thread> ts;
  int64_t per = total_ops / threads;
  for (int t = 0; t < threads; t++) ts.emplace_back(fn, t, t * per, (t == threads - 1) ? total_ops : (t + 1) * per);
  for (auto& t : ts) t.join();
  double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  Result r;
  r.name = name; r.ops = total_ops; r.secs = secs;
  r.ops_per_sec = total_ops / secs;
  r.micros_per_op = secs * 1e6 / total_ops;
  r.mb_per_sec = total_ops * static_cast<double>(bytes_per_op) / secs / (1 << 20);
  return r;
}

}  // namespace

int main(int argc, char** argv) {
  Flags f;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    auto val = [&](const char* name) -> const char* {
      size_t n = std::strlen(name);
      return a.compare(0, n, name) == 0 ? a.c_str() + n : nullptr;
    };
    if (const char* v = val("--benchmarks=")) f.benchmarks = v;
    else if (const char* v = val("--num=")) f.num = std::atoll(v);
    else if (const char* v = val("--reads=")) f.reads = std::atoll(v);
    else if (const char* v = val("--threads=")) f.threads = std::atoi(v);
    else if (const char* v = val("--key_size=")) f.key_size = std::atoi(v);
    else if (const char* v = val("--value_size=")) f.value_size = std::atoi(v);
    else if (const char* v = val("--sync=")) f.sync = std::atoi(v) != 0;
    else if (const char* v = val("--fullfsync=")) f.fullfsync = std::atoi(v) != 0;
    else if (const char* v = val("--db=")) f.db = v;
    else if (const char* v = val("--cache_size=")) f.cache_size = std::strtoull(v, nullptr, 10);
    else if (const char* v = val("--write_buffer_size=")) f.write_buffer_size = std::strtoull(v, nullptr, 10);
    else if (const char* v = val("--bloom_bits=")) f.bloom_bits = std::atoi(v);
    else if (const char* v = val("--rate_limit=")) f.rate_limit = std::strtoull(v, nullptr, 10);
    else if (const char* v = val("--wait_compaction=")) f.wait_compaction = std::atoi(v) != 0;
    else if (const char* v = val("--seed=")) f.seed = std::atoi(v);
    else { std::fprintf(stderr, "unknown flag %s\n", argv[i]); return 2; }
  }
  if (f.reads < 0) f.reads = f.num;
  if (f.key_size < 16) { std::fprintf(stderr, "key_size must be >= 16\n"); return 2; }

  auto fs = NewPosixFileSystem(f.fullfsync);
  Options o;
  o.fs = fs.get();
  o.write_buffer_size = f.write_buffer_size;
  o.block_cache_bytes = f.cache_size;
  o.bloom_bits_per_key = f.bloom_bits;
  o.compaction_rate_bytes_per_sec = f.rate_limit;
  o.target_file_size = 64 << 20;
  o.max_bytes_for_level_base = 256 << 20;
  std::unique_ptr<DB> db;
  Status s = DB::Open(o, f.db, &db);
  if (!s.ok()) { std::fprintf(stderr, "open: %s\n", s.ToString().c_str()); return 1; }

  std::printf("Keys: %d bytes each, Values: %d bytes each, Entries: %lld, threads: %d, sync: %d, cache: %zu MB, write_buffer: %zu MB\n",
              f.key_size, f.value_size, static_cast<long long>(f.num), f.threads, f.sync, f.cache_size >> 20, f.write_buffer_size >> 20);
  RandomValue values(f.seed);
  WriteOptions wo;
  wo.sync = f.sync;
  int bytes_per_op = f.key_size + f.value_size;

  std::string list = f.benchmarks;
  size_t pos = 0;
  while (pos <= list.size()) {
    size_t comma = list.find(',', pos);
    std::string name = list.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    pos = comma == std::string::npos ? list.size() + 1 : comma + 1;
    if (name.empty()) continue;
    std::atomic<int64_t> found{0};
    Result r;
    if (name == "fillseq") {
      r = RunThreads(name, f.threads, f.num, bytes_per_op, [&](int, int64_t lo, int64_t hi) {
        for (int64_t i = lo; i < hi; i++) {
          Status st = db->Put(wo, MakeKey(i, f.key_size), values.Get(i * 7, f.value_size));
          if (!st.ok()) { std::fprintf(stderr, "put: %s\n", st.ToString().c_str()); std::abort(); }
        }
      });
    } else if (name == "fillrandom" || name == "overwrite") {
      r = RunThreads(name, f.threads, f.num, bytes_per_op, [&](int t, int64_t lo, int64_t hi) {
        std::mt19937_64 rng(f.seed * 1000 + t);
        for (int64_t i = lo; i < hi; i++) {
          int64_t k = rng() % f.num;
          Status st = db->Put(wo, MakeKey(k, f.key_size), values.Get(i * 7, f.value_size));
          if (!st.ok()) { std::fprintf(stderr, "put: %s\n", st.ToString().c_str()); std::abort(); }
        }
      });
    } else if (name == "readrandom") {
      if (f.wait_compaction) db->WaitForCompaction();
      r = RunThreads(name, f.threads, f.reads, bytes_per_op, [&](int t, int64_t lo, int64_t hi) {
        std::mt19937_64 rng(f.seed * 7919 + t);
        std::string v;
        int64_t hits = 0;
        for (int64_t i = lo; i < hi; i++) {
          Status st = db->Get(ReadOptions(), MakeKey(rng() % f.num, f.key_size), &v);
          if (st.ok()) hits++;
          else if (!st.IsNotFound()) { std::fprintf(stderr, "get: %s\n", st.ToString().c_str()); std::abort(); }
        }
        found += hits;
      });
      std::printf("  (%lld of %lld reads found)\n", static_cast<long long>(found.load()), static_cast<long long>(f.reads));
    } else if (name == "readseq") {
      if (f.wait_compaction) db->WaitForCompaction();
      r = RunThreads(name, 1, f.num, bytes_per_op, [&](int, int64_t, int64_t) {
        auto it = db->NewIterator(ReadOptions());
        int64_t n = 0;
        for (it->SeekToFirst(); it->Valid(); it->Next()) n++;
        found = n;
      });
      r.ops = found.load();
      std::printf("  (%lld entries scanned)\n", static_cast<long long>(found.load()));
    } else if (name == "compact") {
      auto t0 = std::chrono::steady_clock::now();
      db->CompactAll();
      r.name = name; r.ops = 1; r.secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    } else if (name == "waitforcompaction") {
      auto t0 = std::chrono::steady_clock::now();
      db->WaitForCompaction();
      r.name = name; r.ops = 1; r.secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    } else {
      std::fprintf(stderr, "unknown benchmark %s\n", name.c_str());
      return 2;
    }
    Report(r, f, db.get());
  }
  DBStats st = db->GetStats();
  std::printf("stats: flushes=%llu compactions=%llu trivial_moves=%llu flushed=%.1fMB compacted_in=%.1fMB compacted_out=%.1fMB rate_sleep=%.1fs\n",
              static_cast<unsigned long long>(st.flushes), static_cast<unsigned long long>(st.compactions),
              static_cast<unsigned long long>(st.trivial_moves), st.bytes_flushed / 1048576.0,
              st.bytes_compacted_in / 1048576.0, st.bytes_compacted_out / 1048576.0, st.compaction_sleep_micros / 1e6);
  return 0;
}
