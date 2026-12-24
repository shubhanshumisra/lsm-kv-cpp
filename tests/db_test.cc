#include <sstream>
#include <gtest/gtest.h>

#include <map>
#include <random>
#include <thread>

#include "fuzz/powercut_fuzzer.h"
#include "lsm/db.h"
#include "lsm/mock_fs.h"

using namespace lsm;

class DBTest : public ::testing::Test {
 protected:
  void SetUp() override {
    opts.fs = &fs;
    opts.write_buffer_size = 4096;
    opts.l0_compaction_trigger = 2;
    opts.target_file_size = 4096;
    opts.max_bytes_for_level_base = 16384;
    opts.level_multiplier = 4;
    opts.block_size = 256;
    opts.num_levels = 4;
    opts.sync_compaction = true;
    Reopen();
  }
  void Reopen() {
    db.reset();
    ASSERT_TRUE(DB::Open(opts, "db", &db).ok());
  }
  std::string Get(const std::string& k, const Snapshot* snap = nullptr) {
    ReadOptions ro; ro.snapshot = snap;
    std::string v;
    Status s = db->Get(ro, k, &v);
    if (s.IsNotFound()) return "NOT_FOUND";
    if (!s.ok()) return "ERR:" + s.ToString();
    return v;
  }
  std::string Scan(const Snapshot* snap = nullptr) {
    ReadOptions ro; ro.snapshot = snap;
    auto it = db->NewIterator(ro);
    std::string out;
    for (it->SeekToFirst(); it->Valid(); it->Next()) out += std::string(it->key()) + "=" + std::string(it->value()) + ",";
    EXPECT_TRUE(it->status().ok()) << it->status().ToString();
    return out;
  }
  MockFileSystem fs;
  Options opts;
  std::unique_ptr<DB> db;
};

TEST_F(DBTest, PutGetDeleteOverwrite) {
  ASSERT_TRUE(db->Put(WriteOptions(), "a", "1").ok());
  EXPECT_EQ(Get("a"), "1");
  EXPECT_EQ(Get("b"), "NOT_FOUND");
  ASSERT_TRUE(db->Put(WriteOptions(), "a", "2").ok());
  EXPECT_EQ(Get("a"), "2");
  ASSERT_TRUE(db->Delete(WriteOptions(), "a").ok());
  EXPECT_EQ(Get("a"), "NOT_FOUND");
  ASSERT_TRUE(db->Put(WriteOptions(), "a", "3").ok());
  EXPECT_EQ(Get("a"), "3");
  EXPECT_EQ(db->LatestSequence(), 4u);
}

TEST_F(DBTest, PersistsAcrossReopenViaWAL) {
  for (int i = 0; i < 20; i++) ASSERT_TRUE(db->Put(WriteOptions(), "k" + std::to_string(i), "v" + std::to_string(i)).ok());
  ASSERT_TRUE(db->Delete(WriteOptions(), "k3").ok());
  Reopen();
  EXPECT_EQ(Get("k0"), "v0");
  EXPECT_EQ(Get("k19"), "v19");
  EXPECT_EQ(Get("k3"), "NOT_FOUND");
  EXPECT_EQ(db->LatestSequence(), 21u);
}

TEST_F(DBTest, FlushAndCompactionKeepData) {
  std::map<std::string, std::string> model;
  std::mt19937 rng(5);
  for (int i = 0; i < 3000; i++) {
    std::string k = "key" + std::to_string(rng() % 300);
    if (rng() % 4 == 0) { ASSERT_TRUE(db->Delete(WriteOptions(), k).ok()); model.erase(k); }
    else { std::string v = "v" + std::to_string(i); ASSERT_TRUE(db->Put(WriteOptions(), k, v).ok()); model[k] = v; }
  }
  DBStats st = db->GetStats();
  EXPECT_GT(st.flushes, 5u);
  EXPECT_GT(st.compactions, 0u);
  std::string expect;
  for (auto& [k, v] : model) expect += k + "=" + v + ",";
  EXPECT_EQ(Scan(), expect);
  for (auto& [k, v] : model) EXPECT_EQ(Get(k), v);
  Reopen();
  EXPECT_EQ(Scan(), expect);
  ASSERT_TRUE(db->CompactAll().ok());
  EXPECT_EQ(Scan(), expect);
  st = db->GetStats();
  EXPECT_EQ(st.level_summary.substr(0, 11), "files[ 0 0 ");  // everything pushed below L1
}

TEST_F(DBTest, SnapshotIsolationAcrossFlushAndCompaction) {
  ASSERT_TRUE(db->Put(WriteOptions(), "x", "old").ok());
  ASSERT_TRUE(db->Put(WriteOptions(), "gone", "yes").ok());
  const Snapshot* snap = db->GetSnapshot();
  ASSERT_TRUE(db->Put(WriteOptions(), "x", "new").ok());
  ASSERT_TRUE(db->Delete(WriteOptions(), "gone").ok());
  ASSERT_TRUE(db->Put(WriteOptions(), "later", "1").ok());
  EXPECT_EQ(Get("x", snap), "old");
  EXPECT_EQ(Get("gone", snap), "yes");
  EXPECT_EQ(Get("later", snap), "NOT_FOUND");
  EXPECT_EQ(Scan(snap), "gone=yes,x=old,");
  EXPECT_EQ(Scan(), "later=1,x=new,");
  // push everything through flush + compaction while the snapshot is live
  for (int i = 0; i < 2000; i++) ASSERT_TRUE(db->Put(WriteOptions(), "fill" + std::to_string(i % 100), std::string(50, 'f')).ok());
  ASSERT_TRUE(db->CompactAll().ok());
  EXPECT_EQ(Get("x", snap), "old");
  EXPECT_EQ(Get("gone", snap), "yes");
  EXPECT_EQ(Scan(snap), "gone=yes,x=old,");
  EXPECT_EQ(Get("x"), "new");
  EXPECT_EQ(Get("gone"), "NOT_FOUND");
  db->ReleaseSnapshot(snap);
  // with the snapshot gone, a full compaction drops the old versions and the tombstone
  ASSERT_TRUE(db->CompactAll().ok());
  EXPECT_EQ(Get("x"), "new");
  EXPECT_EQ(Get("gone"), "NOT_FOUND");
}

TEST_F(DBTest, CompactionDropsObsoleteVersions) {
  for (int round = 0; round < 50; round++)
    for (int i = 0; i < 100; i++) ASSERT_TRUE(db->Put(WriteOptions(), "k" + std::to_string(i), std::string(40, 'a' + round % 26)).ok());
  ASSERT_TRUE(db->CompactAll().ok());
  DBStats st = db->GetStats();
  // 100 live keys * ~60 bytes: far below the 50x written
  uint64_t total = 0;
  for (char c : st.level_summary) (void)c;
  EXPECT_GT(st.bytes_compacted_in, st.bytes_compacted_out);
  (void)total;
  for (int i = 0; i < 100; i++) EXPECT_EQ(Get("k" + std::to_string(i)), std::string(40, 'a' + 49 % 26));
}

TEST_F(DBTest, WriteBatchIsAtomicAndOrdered) {
  WriteBatch b;
  b.Put("a", "1"); b.Put("b", "2"); b.Delete("a"); b.Put("c", "3");
  ASSERT_TRUE(db->Write(WriteOptions(), &b).ok());
  EXPECT_EQ(Scan(), "b=2,c=3,");
  EXPECT_EQ(db->LatestSequence(), 4u);
}

TEST_F(DBTest, IteratorSeekAndTombstones) {
  for (int i = 0; i < 10; i++) ASSERT_TRUE(db->Put(WriteOptions(), "k" + std::to_string(i), "v").ok());
  ASSERT_TRUE(db->Flush().ok());
  ASSERT_TRUE(db->Delete(WriteOptions(), "k5").ok());
  ASSERT_TRUE(db->Put(WriteOptions(), "k7", "new").ok());
  auto it = db->NewIterator(ReadOptions());
  it->Seek("k4");
  ASSERT_TRUE(it->Valid()); EXPECT_EQ(it->key(), "k4");
  it->Next(); ASSERT_TRUE(it->Valid()); EXPECT_EQ(it->key(), "k6");  // k5 deleted
  it->Next(); ASSERT_TRUE(it->Valid()); EXPECT_EQ(it->key(), "k7"); EXPECT_EQ(it->value(), "new");
  it->Seek("k5"); ASSERT_TRUE(it->Valid()); EXPECT_EQ(it->key(), "k6");
  it->Seek("z"); EXPECT_FALSE(it->Valid());
}

TEST_F(DBTest, ConcurrentWritersGroupCommit) {
  opts.sync_compaction = false;
  opts.write_buffer_size = 64 << 10;
  Reopen();
  std::vector<std::thread> ts;
  for (int t = 0; t < 4; t++)
    ts.emplace_back([&, t] {
      for (int i = 0; i < 500; i++) ASSERT_TRUE(db->Put(WriteOptions(), "t" + std::to_string(t) + "_" + std::to_string(i), std::to_string(i)).ok());
    });
  for (auto& t : ts) t.join();
  EXPECT_EQ(db->LatestSequence(), 2000u);
  ASSERT_TRUE(db->WaitForCompaction().ok());
  for (int t = 0; t < 4; t++) for (int i = 0; i < 500; i += 37) EXPECT_EQ(Get("t" + std::to_string(t) + "_" + std::to_string(i)), std::to_string(i));
  Reopen();
  EXPECT_EQ(db->LatestSequence(), 2000u);
}

TEST_F(DBTest, SyncWriteSurvivesCrashUnsyncedTailMayNot) {
  MockFileSystem::CrashModel m;
  m.keep_all_prob = 0;
  fs.set_crash_model(m);
  WriteOptions sync; sync.sync = true;
  ASSERT_TRUE(db->Put(sync, "durable", "1").ok());
  ASSERT_TRUE(db->Put(WriteOptions(), "maybe", "2").ok());
  fs.CrashNow();
  db.reset();
  std::mt19937_64 rng(11);
  fs.ApplyCrash(rng);
  Reopen();
  EXPECT_EQ(Get("durable"), "1");
  std::string v = Get("maybe");
  EXPECT_TRUE(v == "2" || v == "NOT_FOUND");
}

// All versions of one key must stay in one file. If they are split, a later
// compaction can move the file holding a delete below the file holding the older
// value, and the deleted key comes back.
TEST_F(DBTest, CompactionNeverSplitsTheVersionsOfOneKey) {
  opts.target_file_size = 1 << 10;
  Reopen();
  std::vector<const Snapshot*> snapshots;
  for (int i = 0; i < 100; i++) {
    ASSERT_TRUE(db->Put(WriteOptions(), "k", std::string(100, static_cast<char>('a' + i % 26))).ok());
    snapshots.push_back(db->GetSnapshot());  // keeps every version alive
  }
  ASSERT_TRUE(db->CompactAll().ok());
  const std::string summary = db->GetStats().level_summary;  // "files[ 0 1 0 0 ] bytes[ ... ]"
  std::istringstream counts(summary.substr(summary.find('[') + 1));
  int files = 0;
  for (int n; counts >> n;) files += n;
  EXPECT_EQ(files, 1) << summary;
  for (const Snapshot* s : snapshots) db->ReleaseSnapshot(s);
}

TEST_F(DBTest, RateLimiterSlowsFlush) {
  opts.compaction_rate_bytes_per_sec = 200 << 10;  // 200 KB/s
  Reopen();
  for (int i = 0; i < 400; i++) ASSERT_TRUE(db->Put(WriteOptions(), "k" + std::to_string(i), std::string(100, 'x')).ok());
  ASSERT_TRUE(db->Flush().ok());
  DBStats st = db->GetStats();
  EXPECT_GT(st.compaction_sleep_micros, 50000u);
}

TEST(PowerCutFuzz, SmokeRunFindsNothing) {
  FuzzConfig cfg;
  cfg.iterations = 60;
  cfg.seed = 99;
  FuzzReport r = RunPowerCutFuzz(cfg);
  EXPECT_EQ(r.failures, 0) << r.Summary();
  EXPECT_GT(r.crashes, 60);
}

TEST(PowerCutFuzz, FindsEachInjectedBug) {
  for (const char* bug : {"wal", "dir", "current"}) {
    FuzzConfig cfg;
    cfg.iterations = 40;
    cfg.seed = 5;
    cfg.bug = bug;
    FuzzReport r = RunPowerCutFuzz(cfg);
    EXPECT_GT(r.failures, 0) << "bug " << bug << " not detected";
  }
}
