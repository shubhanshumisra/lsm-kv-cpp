#pragma once
#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "block_cache.h"
#include "log.h"
#include "lsm/db.h"
#include "memtable.h"
#include "rate_limiter.h"
#include "table_cache.h"
#include "version.h"

namespace lsm {

class SnapshotImpl : public Snapshot {
 public:
  explicit SnapshotImpl(uint64_t s) : seq_(s) {}
  uint64_t sequence() const override { return seq_; }

 private:
  uint64_t seq_;
};

class DBImpl : public DB {
 public:
  DBImpl(const Options& options, const std::string& name);
  ~DBImpl() override;

  Status Put(const WriteOptions& wo, std::string_view key, std::string_view value) override;
  Status Delete(const WriteOptions& wo, std::string_view key) override;
  Status Write(const WriteOptions& wo, WriteBatch* batch) override;
  Status Get(const ReadOptions& ro, std::string_view key, std::string* value) override;
  std::unique_ptr<Iterator> NewIterator(const ReadOptions& ro) override;
  const Snapshot* GetSnapshot() override;
  void ReleaseSnapshot(const Snapshot* s) override;
  uint64_t LatestSequence() override;
  Status Flush() override;
  Status CompactAll() override;
  Status WaitForCompaction() override;
  DBStats GetStats() override;

  Status Recover();  // called by DB::Open

 private:
  struct Writer {
    WriteBatch* batch;
    bool sync;
    bool done = false;
    Status status;
    std::condition_variable cv;
  };

  Status NewDB();
  Status RecoverLogFile(uint64_t number, uint64_t* max_seq, std::shared_ptr<MemTable>* mem, VersionEdit* edit,
                        std::unique_lock<std::mutex>& l);
  Status WriteLevel0Table(const MemTable& mem, VersionEdit* edit, std::unique_lock<std::mutex>& l);
  Status SwitchMemTable(std::unique_lock<std::mutex>& l);
  Status MakeRoomForWrite(std::unique_lock<std::mutex>& l, bool force);
  WriteBatch* BuildBatchGroup(Writer** last_writer);
  void MaybeScheduleCompaction(std::unique_lock<std::mutex>& l);
  void BackgroundThread();
  void BackgroundWork(std::unique_lock<std::mutex>& l);
  Status CompactMemTable(std::unique_lock<std::mutex>& l);
  Status DoCompaction(Compaction* c, std::unique_lock<std::mutex>& l);
  void DeleteObsoleteFiles();
  void RecordBackgroundError(const Status& s);
  uint64_t SmallestSnapshot() const;

  Options options_;
  std::string dbname_;
  FileSystem* fs_;
  std::unique_ptr<BlockCache> block_cache_;
  std::unique_ptr<TableCache> table_cache_;
  std::unique_ptr<RateLimiter> limiter_;
  std::unique_ptr<VersionSet> versions_;

  std::mutex mu_;
  std::condition_variable bg_cv_;    // signalled when a background job finishes
  std::condition_variable work_cv_;  // wakes the background thread
  std::shared_ptr<MemTable> mem_, imm_;
  std::unique_ptr<LogWriter> log_;
  uint64_t logfile_number_ = 0;
  std::multiset<uint64_t> snapshots_;
  std::set<uint64_t> pending_outputs_;
  std::deque<Writer*> writers_;
  WriteBatch tmp_batch_;
  Status bg_error_;
  bool bg_scheduled_ = false;
  bool bg_running_ = false;
  bool manual_compaction_ = false;
  std::atomic<bool> has_imm_{false};
  bool shutting_down_ = false;
  std::thread bg_thread_;
  DBStats stats_;
};

}  // namespace lsm
