# lsmkv: crash-safe LSM-tree key-value store with MVCC and power-cut fuzzing (C++20)

A single-process embedded key-value store in the LevelDB/RocksDB family, written from scratch
to be tested for crash safety: every storage access goes through a `FileSystem` interface, and a
mock filesystem simulates power cuts (truncated/reordered unsynced data, lost directory
entries) so a fuzzer can check recovery invariants over tens of thousands of simulated crashes.

## Results summary

Measured by the original author on macOS; details in [RESULTS.md](RESULTS.md), fuzzing notes in [FUZZ_FINDINGS.md](FUZZ_FINDINGS.md).

- Write-ahead log, skip-list memtable, leveled SSTables with bloom filters, block cache, rate-limited compaction.
- Snapshot isolation using MVCC sequence numbers.
- **Writes without fsync** (1 thread, 1M ops): 537K/s sequential, 463K/s random. With fsync on every commit: 327/s.
- **Reads served from cache** (data smaller than the 256 MB block cache): 1.0M/s on 1 thread, 1.54M/s on 4. With an 8 MB cache: 680K/s, mostly from the OS page cache.
- Writes are slower with 4 threads than with 1 (314K/s against 537K/s sequential).
- Power-cut fuzzer against a mock filesystem: 87,062 simulated crashes with 0 invariant failures. It detects 3 deliberately injected ordering bugs and has found 2 real bugs (see Updates and [FUZZ_FINDINGS.md](FUZZ_FINDINGS.md)).

## Updates

Original project by Shubhanshu Mishra. Changes in this copy (December 2026):

### Problems before and their effect

| Problem before | Effect | Now |
|---|---|---|
| Compaction could split one key's versions across two files | A deleted key could reappear with its old value | Files are split only between keys (files already split are not repaired) |
| `db_bench` was missing `#include <functional>` | The project did not build with GCC on Linux | Builds |
| Recovery created a second lock on a mutex already held | No failure seen, but the code was fragile and easy to break | The existing lock is passed in |
| Injected test bugs were described as bugs the fuzzer found | Readers would overrate what fuzzing had discovered | Injected and real bugs are listed separately |
| Speed figures did not say that fsync was off and reads were cached | The store looked faster than it is for durable or on-disk work | Conditions are stated next to the figures |

### Details

**Code**

- **Clearer locking during recovery.** `DBImpl::RecoverLogFile` created a second lock object that adopted a mutex already held by `Recover()`, then released it. It now receives the caller's lock as a parameter (`src/db_impl.cc`, `src/db_impl.h`). Behaviour is intended to be unchanged.

**Fixed after running on Linux**

- **Deleted keys could reappear.** Compaction split its output between versions of one key. A later compaction could move only the file holding the delete down a level, exposing the older value again. Output is now split only between keys (`src/db_impl.cc`). This does not repair files already split by the old code.
- **`db_bench` did not compile** with GCC because `<functional>` was not included.

**Added**

- `DBTest.CompactionNeverSplitsTheVersionsOfOneKey`, which fails without the fix.
- CI (`.github/workflows/ci.yml`): tests, fuzzing with 6 seeds, the injected-bug checks and a benchmark on Ubuntu 24.04, plus AddressSanitizer/UBSan and ThreadSanitizer jobs.

**Documentation**

- The 3 ordering bugs are now described as deliberately injected, separate from the real bugs.
- Benchmark figures now say whether fsync was on and whether reads came from cache.
- Added the 4-thread write slowdown, and replaced "provably crash-safe" with "tested for crash safety".

**How these changes were checked**

- Linux CI: 27 tests pass; 6 seeds of 20,000 fuzz iterations (about 496,000 simulated crashes) with 0 failures; all 3 injected bugs detected; sanitizer jobs clean.
- One benchmark run on a shared CI machine (indicative only, not comparable with the macOS figures): sequential writes 357K/s on 1 thread and 149K/s on 4; random writes 270K/s and 215K/s; reads 316K/s and 431K/s.
- **Still open:** writes do not scale with threads.

## Build, test, fuzz, bench

```
make                      # cmake -G Ninja, Release  (or: cmake -S . -B build -G Ninja && cmake --build build)
make test                 # 26 googletest cases (build/lsm_tests)
make fuzz                 # build/fuzz_powercut --iterations=1000 --seed=1
make bench                # scripts/run_bench.sh -> results/bench-*.txt + results/bench-summary.md
build/lsm_cli /tmp/db put k v && build/lsm_cli /tmp/db get k && build/lsm_cli /tmp/db scan
```

Requirements: Apple clang / clang++ with C++20, CMake >= 3.20, Ninja, googletest (brew) for the
tests. No other dependencies. Without CMake: `clang++ -std=c++20 -O2 -Iinclude -Isrc src/*.cc src/fuzz/*.cc tools/db_bench.cc`.

## Architecture

```
            Put/Delete/Write(batch)            Get / NewIterator(snapshot)
                    |                                   |
   writer queue, group commit (DBImpl::Write)      seq = snapshot ? snapshot.seq : last_seq
                    |                                   |
     WAL (crc32c records, fsync policy) ----+     memtable -> imm -> Version(L0..Ln)
                    |                       |           |
      memtable (arena skip list, keys      flush    MergingIterator -> DBIter (hide seq>snap,
      = user_key || seq desc || type)       |        tombstones, older versions)
                    |                       v
            imm memtable  --->  L0 SST  --->  L1  --->  L2 ... (leveled compaction, size ratio 10,
                                                          byte-rate limiter, drops versions below
                                                          the oldest live snapshot)
   VersionSet: MANIFEST (log of VersionEdits) + CURRENT (tmp+fsync+rename+SyncDir)
   FileSystem: PosixFileSystem (F_FULLFSYNC) | MockFileSystem (power-cut model)
```

| component | file | notes |
|---|---|---|
| `FileSystem` / `WritableFile` / `RandomAccessFile` | `include/lsm/env.h`, `src/posix_fs.cc` | `Sync()` = file data+size only; `SyncDir()` = directory entries. macOS `Sync` uses `F_FULLFSYNC` (fsync(2) does not flush the drive cache) |
| `MockFileSystem` | `include/lsm/mock_fs.h`, `src/mock_fs.cc` | in-memory; models data / metadata / directory durability separately; crash at the n-th op; `ApplyCrash(rng)` settles the "disk" |
| WAL / MANIFEST log | `src/log.{h,cc}` | `crc32c(len \|\| payload) \| len \| payload`; reader stops at the first torn/bad record so a crash hides a *suffix*, never a hole |
| memtable | `src/skiplist.h`, `src/arena.h`, `src/memtable.{h,cc}` | LevelDB-style arena skip list; one writer, lock-free readers (acquire/release links) |
| internal key / MVCC | `include/lsm/internal_key.h` | `user_key \|\| fixed64(seq<<8 \| type)`; sorted user key asc, seq desc; `LookupKey(key, seq)` seeks the newest version <= seq |
| SSTable | `src/table.{h,cc}`, `src/block.{h,cc}`, `src/bloom.{h,cc}` | data blocks (offset array, binary search, crc32c trailer), one bloom filter per table (10 bits/key, no false negatives), index block, 40-byte footer |
| block cache | `src/block_cache.{h,cc}` | LRU keyed by (file number, block offset), charged by bytes |
| versions / manifest / compaction picking | `src/version.{h,cc}` | `Version` = files per level (shared_ptr, kept alive by iterators); `VersionSet::LogAndApply`, `PickCompaction` (L0 by count, Ln by bytes/max), `Compaction::IsBaseLevelForKey` |
| DB | `src/db_impl.{h,cc}`, `src/db_iter.{h,cc}` | group commit, memtable switch, background thread (or inline with `sync_compaction`), flush, leveled compaction with snapshot-aware dropping, obsolete-file GC |
| rate limiter | `src/rate_limiter.{h,cc}` | token bucket on bytes, applied to every flush/compaction block write |
| fuzzer | `src/fuzz/powercut_fuzzer.{h,cc}`, `tools/fuzz_powercut.cc` | see FUZZ_FINDINGS.md |
| bench / CLI | `tools/db_bench.cc`, `tools/lsm_cli.cc` | db_bench-style flags |

### Design notes (why)

- **Everything through `FileSystem`.** The whole point of the project is the fuzzer; it can only
  model what it can intercept. `fsync` of a file and `fsync` of its directory are different calls
  because they are different guarantees on ext4/XFS/APFS, and the three injected bugs are exactly
  the three places engines get this wrong.
- **Sequence numbers are the MVCC clock.** Every write batch takes `last_seq+1..last_seq+n`
  atomically under the writer lock; a `Snapshot` is just a pinned sequence number in a multiset.
  `Get(key, snap)` is a seek to `(key, snap.seq)` in internal-key order, so there is no per-key
  version chain: the sort order *is* the version chain, in the memtable and in every SST alike.
- **Compaction drops a version only if a newer version of the same key is visible to every live
  snapshot** (`last_sequence_for_key <= smallest_snapshot`), and a tombstone only if, in
  addition, no deeper level can hold the key (`IsBaseLevelForKey`). Snapshots held across a
  full compaction keep seeing their state (`DBTest.SnapshotIsolationAcrossFlushAndCompaction`,
  and the fuzzer's I4).
- **WAL ordering = prefix semantics.** A sync write is fsync'ed before it is acknowledged; the old
  WAL is fsync'ed before the new WAL takes its first write; the new WAL's directory entry is synced
  before use. Together these make the recovered state a prefix of the acknowledged history even
  for non-sync writes, which is what the fuzzer's invariant I3 checks.
- **Manifest = append-only log of edits, one fresh snapshot manifest per open.** `CURRENT`
  is swapped with tmp + fsync + rename + dir fsync, the old manifest is deleted only afterwards.
  File numbers are never reused: on open every number seen in the directory (orphans included)
  bumps `next_file_number`, so a half-written orphan can never be mistaken for a new file.
- **Group commit.** Writers queue; the front writer merges the batches behind it (same sync flag),
  writes one WAL record and inserts into the memtable with the mutex released, then wakes them.
  The memtable needs only one writer at a time, which the queue guarantees.
- **Simplicity over micro-optimisation.** No prefix compression in blocks, no compression, a
  linear-scan merging iterator (children are few: memtables + L0 files + one per level), one bloom
  filter per table. Forward-only iterators (`Prev` is not implemented).

## Layout

```
include/lsm/   public API: db.h options.h env.h mock_fs.h write_batch.h iterator.h status.h internal_key.h coding.h crc32c.h
src/           engine (see table above), src/fuzz/ fuzzer library
tools/         db_bench.cc lsm_cli.cc fuzz_powercut.cc
tests/         googletest: util_test.cc table_test.cc db_test.cc
scripts/       run_bench.sh summarize_bench.py
results/       benchmark and fuzz outputs that RESULTS.md cites
```
