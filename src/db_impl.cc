#include "db_impl.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include "db_iter.h"
#include "filename.h"
#include "merging_iterator.h"

namespace lsm {

Status DB::Open(const Options& options, const std::string& name, std::unique_ptr<DB>* db) {
  auto impl = std::make_unique<DBImpl>(options, name);
  Status s = impl->Recover();
  if (!s.ok()) return s;
  *db = std::move(impl);
  return Status::OK();
}

DBImpl::DBImpl(const Options& options, const std::string& name)
    : options_(options), dbname_(name), fs_(options.fs ? options.fs : DefaultFileSystem()) {
  if (options_.block_cache_bytes > 0) block_cache_ = std::make_unique<BlockCache>(options_.block_cache_bytes);
  table_cache_ = std::make_unique<TableCache>(dbname_, options_, fs_, block_cache_.get());
  if (options_.compaction_rate_bytes_per_sec > 0) limiter_ = std::make_unique<RateLimiter>(options_.compaction_rate_bytes_per_sec);
  versions_ = std::make_unique<VersionSet>(dbname_, options_, fs_, table_cache_.get());
}

DBImpl::~DBImpl() {
  {
    std::unique_lock<std::mutex> l(mu_);
    shutting_down_ = true;
    work_cv_.notify_all();
  }
  if (bg_thread_.joinable()) bg_thread_.join();
  if (log_) log_->Close();
}

// ---------------- open / recovery ----------------

Status DBImpl::NewDB() {
  VersionEdit e;
  e.SetLogNumber(0);
  e.SetNextFile(2);
  e.SetLastSequence(0);
  std::string rec;
  e.EncodeTo(&rec);
  std::unique_ptr<WritableFile> f;
  Status s = fs_->NewWritableFile(ManifestFileName(dbname_, 1), &f);
  if (!s.ok()) return s;
  LogWriter w(std::move(f));
  s = w.AddRecord(rec);
  if (s.ok()) s = w.Sync();
  if (s.ok()) s = w.Close();
  if (s.ok() && !options_.bug_no_dir_sync) s = fs_->SyncDir(dbname_);
  if (s.ok()) s = versions_->SetCurrentFile(1);
  return s;
}

Status DBImpl::Recover() {
  Status s = fs_->CreateDir(dbname_);
  if (!s.ok()) return s;
  std::unique_lock<std::mutex> l(mu_);
  s = versions_->Recover();
  if (s.IsNotFound()) {
    if (!options_.create_if_missing) return s;
    s = NewDB();
    if (s.ok()) s = versions_->Recover();
  }
  if (!s.ok()) return s;

  std::vector<std::string> names;
  s = fs_->GetChildren(dbname_, &names);
  if (!s.ok()) return s;
  std::vector<uint64_t> logs;
  for (auto& n : names) {
    uint64_t number; FileType type;
    if (!ParseFileName(n, &number, &type)) continue;
    versions_->MarkFileNumberUsed(number);  // never reuse a number, even of an orphan
    if (type == FileType::kLog && number >= versions_->LogNumber()) logs.push_back(number);
  }
  std::sort(logs.begin(), logs.end());
  for (auto& level : versions_->current()->files())
    for (auto& f : level)
      if (!fs_->FileExists(TableFileName(dbname_, f->number)))
        return Status::Corruption("manifest references missing file " + TableFileName(dbname_, f->number));

  VersionEdit edit;
  uint64_t max_seq = versions_->LastSequence();
  std::shared_ptr<MemTable> mem;
  for (uint64_t n : logs) {
    s = RecoverLogFile(n, &max_seq, &mem, &edit, l);
    if (!s.ok()) return s;
  }
  if (mem && mem->NumEntries() > 0) {
    s = WriteLevel0Table(*mem, &edit, l);
    if (!s.ok()) return s;
  }
  versions_->SetLastSequence(max_seq);

  logfile_number_ = versions_->NewFileNumber();
  std::unique_ptr<WritableFile> f;
  s = fs_->NewWritableFile(LogFileName(dbname_, logfile_number_), &f);
  if (s.ok() && !options_.bug_no_dir_sync) s = fs_->SyncDir(dbname_);
  if (!s.ok()) return s;
  log_ = std::make_unique<LogWriter>(std::move(f));
  mem_ = std::make_shared<MemTable>();
  edit.SetLogNumber(logfile_number_);
  s = versions_->LogAndApply(&edit, &mu_);
  if (!s.ok()) return s;
  DeleteObsoleteFiles();
  if (!options_.sync_compaction) bg_thread_ = std::thread(&DBImpl::BackgroundThread, this);
  MaybeScheduleCompaction(l);
  return Status::OK();
}

Status DBImpl::RecoverLogFile(uint64_t number, uint64_t* max_seq, std::shared_ptr<MemTable>* mem, VersionEdit* edit,
                              std::unique_lock<std::mutex>& l) {
  std::string contents;
  Status s = fs_->ReadFileToString(LogFileName(dbname_, number), &contents);
  if (!s.ok()) return s;
  LogReader reader(std::move(contents));
  std::string_view rec;
  while (reader.ReadRecord(&rec)) {
    if (rec.size() < 12) return Status::Corruption("log record too small");
    WriteBatch b;
    WriteBatch::SetContents(&b, rec);
    if (!*mem) *mem = std::make_shared<MemTable>();
    s = WriteBatch::InsertInto(b, mem->get());
    if (!s.ok()) return s;
    uint64_t last = WriteBatch::Sequence(b) + b.Count() - 1;
    if (last > *max_seq) *max_seq = last;
    if ((*mem)->ApproximateMemoryUsage() > options_.write_buffer_size) {
      s = WriteLevel0Table(**mem, edit, l);
      if (!s.ok()) return s;
      mem->reset();
    }
  }
  if (reader.truncated_tail()) stats_.recovered_torn_logs++;
  return Status::OK();
}

Status DBImpl::WriteLevel0Table(const MemTable& mem, VersionEdit* edit, std::unique_lock<std::mutex>& l) {
  if (mem.NumEntries() == 0) return Status::OK();
  uint64_t number = versions_->NewFileNumber();
  pending_outputs_.insert(number);
  FileMeta meta;
  meta.number = number;
  std::string fname = TableFileName(dbname_, number);
  l.unlock();
  std::unique_ptr<WritableFile> file;
  Status s = fs_->NewWritableFile(fname, &file);
  if (s.ok()) {
    TableBuilder b(options_, file.get(), limiter_.get());
    auto it = mem.NewIterator();
    for (it->SeekToFirst(); it->Valid(); it->Next()) {
      if (b.NumEntries() == 0) meta.smallest.assign(it->key().data(), it->key().size());
      meta.largest.assign(it->key().data(), it->key().size());
      b.Add(it->key(), it->value());
    }
    s = b.Finish();
    meta.size = b.FileSize();
    if (s.ok()) s = file->Sync();
    if (s.ok()) s = file->Close();
    // BUG (kept for FUZZ_FINDINGS.md): with bug_no_dir_sync the file is fsync'ed
    // but its directory entry is not, so a power cut can lose the whole file.
    if (s.ok() && !options_.bug_no_dir_sync) s = fs_->SyncDir(dbname_);
  }
  l.lock();
  pending_outputs_.erase(number);
  if (s.ok()) {
    edit->AddFile(0, meta);
    stats_.flushes++;
    stats_.bytes_flushed += meta.size;
  } else {
    fs_->DeleteFile(fname);
  }
  return s;
}

// ---------------- writes ----------------

Status DBImpl::Put(const WriteOptions& wo, std::string_view key, std::string_view value) {
  WriteBatch b;
  b.Put(key, value);
  return Write(wo, &b);
}

Status DBImpl::Delete(const WriteOptions& wo, std::string_view key) {
  WriteBatch b;
  b.Delete(key);
  return Write(wo, &b);
}

Status DBImpl::Write(const WriteOptions& wo, WriteBatch* batch) {
  Writer w{batch, wo.sync, false, Status(), {}};
  std::unique_lock<std::mutex> l(mu_);
  writers_.push_back(&w);
  while (!w.done && &w != writers_.front()) w.cv.wait(l);
  if (w.done) return w.status;

  Status s = MakeRoomForWrite(l, batch == nullptr);
  uint64_t last_seq = versions_->LastSequence();
  Writer* last_writer = &w;
  if (s.ok() && batch != nullptr) {
    WriteBatch* wb = BuildBatchGroup(&last_writer);
    WriteBatch::SetSequence(wb, last_seq + 1);
    last_seq += wb->Count();
    bool sync = w.sync;
    l.unlock();
    s = log_->AddRecord(wb->Data());
    // BUG (kept for FUZZ_FINDINGS.md): with bug_no_wal_sync a sync write is
    // acknowledged after write(2) only; the bytes may still sit in the page cache.
    if (s.ok()) s = (sync && !options_.bug_no_wal_sync) ? log_->Sync() : log_->Flush();
    if (s.ok()) s = WriteBatch::InsertInto(*wb, mem_.get());
    l.lock();
    if (s.ok()) versions_->SetLastSequence(last_seq);
    else RecordBackgroundError(s);  // the WAL is in an unknown state: refuse further writes
    if (wb == &tmp_batch_) tmp_batch_.Clear();
  }

  while (true) {
    Writer* ready = writers_.front();
    writers_.pop_front();
    if (ready != &w) {
      ready->status = s;
      ready->done = true;
      ready->cv.notify_one();
    }
    if (ready == last_writer) break;
  }
  if (!writers_.empty()) writers_.front()->cv.notify_one();
  return s;
}

// Group commit: merge the queued writers that share the leader's sync flag.
WriteBatch* DBImpl::BuildBatchGroup(Writer** last_writer) {
  Writer* first = writers_.front();
  WriteBatch* result = first->batch;
  size_t size = first->batch->ByteSize();
  size_t max_size = 1 << 20;
  if (size <= (128 << 10)) max_size = size + (128 << 10);
  *last_writer = first;
  auto it = writers_.begin();
  ++it;
  for (; it != writers_.end(); ++it) {
    Writer* w = *it;
    if (w->sync != first->sync || w->batch == nullptr) break;
    size += w->batch->ByteSize();
    if (size > max_size) break;
    if (result == first->batch) {
      result = &tmp_batch_;
      WriteBatch::Append(result, *first->batch);
    }
    WriteBatch::Append(result, *w->batch);
    *last_writer = w;
  }
  return result;
}

Status DBImpl::MakeRoomForWrite(std::unique_lock<std::mutex>& l, bool force) {
  bool allow_delay = !force;
  while (true) {
    if (!bg_error_.ok()) return bg_error_;
    if (allow_delay && versions_->NumLevelFiles(0) >= options_.l0_slowdown_trigger) {
      l.unlock();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      l.lock();
      stats_.stall_micros += 1000;
      allow_delay = false;
      continue;
    }
    if (force && mem_->NumEntries() == 0) force = false;
    if (!force && mem_->ApproximateMemoryUsage() <= options_.write_buffer_size) return Status::OK();
    if (imm_ || versions_->NumLevelFiles(0) >= options_.l0_stop_trigger) {
      auto t0 = std::chrono::steady_clock::now();
      MaybeScheduleCompaction(l);
      if ((imm_ || versions_->NumLevelFiles(0) >= options_.l0_stop_trigger) && bg_error_.ok() &&
          (!options_.sync_compaction || manual_compaction_))
        bg_cv_.wait(l);
      stats_.stall_micros += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
      continue;
    }
    Status s = SwitchMemTable(l);
    if (!s.ok()) return s;
    force = false;
    MaybeScheduleCompaction(l);
  }
}

Status DBImpl::SwitchMemTable(std::unique_lock<std::mutex>& l) {
  uint64_t new_log = versions_->NewFileNumber();
  l.unlock();
  std::unique_ptr<WritableFile> f;
  Status s = fs_->NewWritableFile(LogFileName(dbname_, new_log), &f);
  // The old WAL is made durable before the new one takes writes, so a crash can
  // only lose a suffix of the write history, never a hole in the middle.
  if (s.ok() && !options_.bug_no_wal_sync) s = log_->Sync();
  if (s.ok() && !options_.bug_no_dir_sync) s = fs_->SyncDir(dbname_);
  l.lock();
  if (!s.ok()) return s;
  log_->Close();
  log_ = std::make_unique<LogWriter>(std::move(f));
  logfile_number_ = new_log;
  imm_ = mem_;
  has_imm_.store(true, std::memory_order_release);
  mem_ = std::make_shared<MemTable>();
  return Status::OK();
}

// ---------------- background work ----------------

void DBImpl::RecordBackgroundError(const Status& s) {
  if (bg_error_.ok()) bg_error_ = s;
  bg_cv_.notify_all();
}

void DBImpl::MaybeScheduleCompaction(std::unique_lock<std::mutex>& l) {
  if (shutting_down_ || !bg_error_.ok() || manual_compaction_) return;
  if (!imm_ && !versions_->NeedsCompaction()) return;
  if (options_.sync_compaction) {
    if (bg_running_) return;
    bg_running_ = true;
    while (!shutting_down_ && bg_error_.ok() && (imm_ || versions_->NeedsCompaction())) BackgroundWork(l);
    bg_running_ = false;
    bg_cv_.notify_all();
    return;
  }
  if (bg_scheduled_) return;
  bg_scheduled_ = true;
  work_cv_.notify_one();
}

void DBImpl::BackgroundThread() {
  std::unique_lock<std::mutex> l(mu_);
  while (true) {
    work_cv_.wait(l, [&] { return shutting_down_ || bg_scheduled_; });
    if (shutting_down_) break;
    bg_running_ = true;
    BackgroundWork(l);
    bg_running_ = false;
    bg_scheduled_ = false;
    bg_cv_.notify_all();
    MaybeScheduleCompaction(l);
  }
}

void DBImpl::BackgroundWork(std::unique_lock<std::mutex>& l) {
  if (imm_) { CompactMemTable(l); return; }
  auto c = versions_->PickCompaction();
  if (!c) return;
  Status s;
  if (c->IsTrivialMove()) {
    FileMetaPtr f = c->inputs[0][0];
    c->edit.DeleteFile(c->level, f->number);
    c->edit.AddFile(c->level + 1, *f);
    s = versions_->LogAndApply(&c->edit, &mu_);
    if (s.ok()) stats_.trivial_moves++;
  } else {
    s = DoCompaction(c.get(), l);
  }
  if (!s.ok()) RecordBackgroundError(s);
  DeleteObsoleteFiles();
}

Status DBImpl::CompactMemTable(std::unique_lock<std::mutex>& l) {
  VersionEdit edit;
  std::shared_ptr<MemTable> mem = imm_;
  Status s = WriteLevel0Table(*mem, &edit, l);
  if (s.ok()) {
    edit.SetLogNumber(logfile_number_);  // older WALs are now redundant
    s = versions_->LogAndApply(&edit, &mu_);
  }
  if (s.ok()) {
    imm_ = nullptr;
    has_imm_.store(false, std::memory_order_release);
    DeleteObsoleteFiles();
  } else {
    RecordBackgroundError(s);
  }
  return s;
}

uint64_t DBImpl::SmallestSnapshot() const {
  return snapshots_.empty() ? versions_->LastSequence() : *snapshots_.begin();
}

Status DBImpl::DoCompaction(Compaction* c, std::unique_lock<std::mutex>& l) {
  const uint64_t smallest_snapshot = SmallestSnapshot();
  uint64_t in_bytes = 0;
  for (int w = 0; w < 2; w++) for (auto& f : c->inputs[w]) in_bytes += f->size;
  l.unlock();

  ReadOptions ro;
  ro.fill_cache = false;
  std::vector<std::unique_ptr<Iterator>> its;
  if (c->level == 0) {
    for (auto& f : c->inputs[0]) its.push_back(table_cache_->NewIterator(ro, f->number, f->size));
  } else {
    its.push_back(NewLevelIterator(ro, table_cache_.get(), c->inputs[0]));
  }
  if (!c->inputs[1].empty()) its.push_back(NewLevelIterator(ro, table_cache_.get(), c->inputs[1]));
  auto input = NewMergingIterator(std::move(its));
  input->SeekToFirst();

  Status s;
  std::unique_ptr<WritableFile> out_file;
  std::unique_ptr<TableBuilder> builder;
  FileMeta out_meta;
  std::vector<FileMeta> outputs;
  std::string current_user_key;
  bool has_current_user_key = false;
  uint64_t last_sequence_for_key = kMaxSequence;

  auto finish_output = [&]() {
    Status fs = builder->Finish();
    out_meta.size = builder->FileSize();
    if (fs.ok()) fs = out_file->Sync();
    if (fs.ok()) fs = out_file->Close();
    builder.reset();
    out_file.reset();
    outputs.push_back(out_meta);
    return fs;
  };

  while (input->Valid() && s.ok()) {
    if (has_imm_.load(std::memory_order_acquire)) {  // a waiting flush beats a compaction
      l.lock();
      if (imm_) CompactMemTable(l);
      l.unlock();
    }
    std::string_view key = input->key();
    ParsedInternalKey ikey;
    if (!ParseInternalKey(key, &ikey)) { s = Status::Corruption("bad internal key in compaction input"); break; }
    if (!has_current_user_key || ikey.user_key != current_user_key) {
      current_user_key.assign(ikey.user_key.data(), ikey.user_key.size());
      has_current_user_key = true;
      last_sequence_for_key = kMaxSequence;
    }
    bool drop = false;
    if (last_sequence_for_key <= smallest_snapshot) {
      drop = true;  // a newer version of this key is visible to every live snapshot
    } else if (ikey.type == kTypeDeletion && ikey.sequence <= smallest_snapshot && c->IsBaseLevelForKey(ikey.user_key)) {
      drop = true;  // tombstone with nothing older beneath it
    }
    last_sequence_for_key = ikey.sequence;

    if (!drop) {
      // Split only between user keys: files in a level must not share one.
      if (builder && builder->FileSize() >= c->max_output_file_size && ikey.user_key != ExtractUserKey(out_meta.largest)) {
        s = finish_output();
        if (!s.ok()) break;
      }
      if (!builder) {
        l.lock();
        uint64_t n = versions_->NewFileNumber();
        pending_outputs_.insert(n);
        l.unlock();
        out_meta = FileMeta{};
        out_meta.number = n;
        s = fs_->NewWritableFile(TableFileName(dbname_, n), &out_file);
        if (!s.ok()) break;
        builder = std::make_unique<TableBuilder>(options_, out_file.get(), limiter_.get());
      }
      if (builder->NumEntries() == 0) out_meta.smallest.assign(key.data(), key.size());
      out_meta.largest.assign(key.data(), key.size());
      builder->Add(key, input->value());
    }
    input->Next();
  }
  if (s.ok()) s = input->status();
  if (s.ok() && builder) s = finish_output();
  if (s.ok() && !options_.bug_no_dir_sync) s = fs_->SyncDir(dbname_);

  l.lock();
  for (auto& o : outputs) pending_outputs_.erase(o.number);
  if (builder) { pending_outputs_.erase(out_meta.number); builder.reset(); out_file.reset(); fs_->DeleteFile(TableFileName(dbname_, out_meta.number)); }
  if (s.ok()) {
    c->AddInputDeletions(&c->edit);
    uint64_t out_bytes = 0;
    for (auto& o : outputs) { c->edit.AddFile(c->level + 1, o); out_bytes += o.size; }
    s = versions_->LogAndApply(&c->edit, &mu_);
    if (s.ok()) {
      stats_.compactions++;
      stats_.bytes_compacted_in += in_bytes;
      stats_.bytes_compacted_out += out_bytes;
    }
  }
  if (!s.ok()) for (auto& o : outputs) fs_->DeleteFile(TableFileName(dbname_, o.number));
  return s;
}

void DBImpl::DeleteObsoleteFiles() {
  if (!bg_error_.ok()) return;
  std::set<uint64_t> live = pending_outputs_;
  versions_->AddLiveFiles(&live);
  std::vector<std::string> names;
  if (!fs_->GetChildren(dbname_, &names).ok()) return;
  for (auto& n : names) {
    uint64_t number; FileType type;
    if (!ParseFileName(n, &number, &type)) continue;
    bool keep = true;
    switch (type) {
      case FileType::kLog: keep = number >= versions_->LogNumber(); break;
      case FileType::kManifest: keep = number >= versions_->ManifestFileNumber(); break;
      case FileType::kTable: keep = live.count(number) > 0; break;
      case FileType::kTemp: keep = false; break;
      default: break;
    }
    if (keep) continue;
    if (type == FileType::kTable) table_cache_->Evict(number);
    fs_->DeleteFile(dbname_ + "/" + n);
  }
}

// ---------------- reads ----------------

Status DBImpl::Get(const ReadOptions& ro, std::string_view key, std::string* value) {
  uint64_t seq;
  std::shared_ptr<MemTable> mem, imm;
  VersionPtr v;
  {
    std::lock_guard<std::mutex> l(mu_);
    seq = ro.snapshot ? ro.snapshot->sequence() : versions_->LastSequence();
    mem = mem_;
    imm = imm_;
    v = versions_->current();
  }
  LookupKey lk(key, seq);
  Status s;
  if (mem->Get(lk, value, &s)) return s;
  if (imm && imm->Get(lk, value, &s)) return s;
  return v->Get(ro, lk, value, table_cache_.get());
}

std::unique_ptr<Iterator> DBImpl::NewIterator(const ReadOptions& ro) {
  uint64_t seq;
  std::shared_ptr<MemTable> mem, imm;
  VersionPtr v;
  {
    std::lock_guard<std::mutex> l(mu_);
    seq = ro.snapshot ? ro.snapshot->sequence() : versions_->LastSequence();
    mem = mem_;
    imm = imm_;
    v = versions_->current();
  }
  std::vector<std::unique_ptr<Iterator>> its;
  its.push_back(mem->NewIterator());
  if (imm) its.push_back(imm->NewIterator());
  v->AddIterators(ro, table_cache_.get(), &its);
  std::vector<std::shared_ptr<void>> holders{mem, imm, v};
  return std::make_unique<DBIter>(NewMergingIterator(std::move(its)), seq, std::move(holders));
}

const Snapshot* DBImpl::GetSnapshot() {
  std::lock_guard<std::mutex> l(mu_);
  uint64_t seq = versions_->LastSequence();
  snapshots_.insert(seq);
  return new SnapshotImpl(seq);
}

void DBImpl::ReleaseSnapshot(const Snapshot* s) {
  if (!s) return;
  {
    std::lock_guard<std::mutex> l(mu_);
    auto it = snapshots_.find(s->sequence());
    if (it != snapshots_.end()) snapshots_.erase(it);
  }
  delete s;
}

uint64_t DBImpl::LatestSequence() {
  std::lock_guard<std::mutex> l(mu_);
  return versions_->LastSequence();
}

// ---------------- maintenance ----------------

Status DBImpl::Flush() {
  Status s = Write(WriteOptions(), nullptr);  // force a memtable switch through the writer queue
  if (!s.ok()) return s;
  std::unique_lock<std::mutex> l(mu_);
  while (imm_ && bg_error_.ok()) {
    MaybeScheduleCompaction(l);
    if (imm_ && !options_.sync_compaction) bg_cv_.wait(l);
  }
  return bg_error_;
}

Status DBImpl::WaitForCompaction() {
  std::unique_lock<std::mutex> l(mu_);
  while (bg_error_.ok() && (imm_ || bg_scheduled_ || bg_running_ || versions_->NeedsCompaction())) {
    MaybeScheduleCompaction(l);
    if (!options_.sync_compaction && (imm_ || bg_scheduled_ || bg_running_)) bg_cv_.wait(l);
  }
  return bg_error_;
}

Status DBImpl::CompactAll() {
  Status s = Flush();
  if (!s.ok()) return s;
  std::unique_lock<std::mutex> l(mu_);
  while (bg_scheduled_ || bg_running_) bg_cv_.wait(l);
  manual_compaction_ = true;
  for (int level = 0; level + 1 < options_.num_levels && s.ok(); level++) {
    auto c = versions_->CompactAll(level);
    if (!c) continue;
    bg_running_ = true;
    s = DoCompaction(c.get(), l);
    bg_running_ = false;
    DeleteObsoleteFiles();
  }
  manual_compaction_ = false;
  bg_cv_.notify_all();
  if (!s.ok()) RecordBackgroundError(s);
  return s;
}

DBStats DBImpl::GetStats() {
  std::lock_guard<std::mutex> l(mu_);
  DBStats st = stats_;
  if (block_cache_) { st.cache_hits = block_cache_->hits(); st.cache_misses = block_cache_->misses(); }
  if (limiter_) st.compaction_sleep_micros = limiter_->total_sleep_micros();
  st.level_summary = versions_->LevelSummary();
  return st;
}

}  // namespace lsm
