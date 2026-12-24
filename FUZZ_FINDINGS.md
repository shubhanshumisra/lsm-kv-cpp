# Power-cut fuzzing: findings log

The engine talks to storage only through `lsm::FileSystem` (`include/lsm/env.h`).
`MockFileSystem` (`include/lsm/mock_fs.h`, `src/mock_fs.cc`) implements it in memory and
models what a power cut does to anything that was not fsync'ed, with the three durability
domains a real journaling filesystem has:

| domain | what survives a cut | modelled failure |
|---|---|---|
| file data | bytes up to the last `Sync()` | unsynced tail truncated at a random point; a page inside the kept tail may be zeros or stale garbage (write-back reordering) |
| file metadata | size as of the last `Sync()` | implied by the above (durable size = synced length) |
| directory entries | create / rename / delete up to the last `SyncDir()` | a random **prefix** of the pending ops lands, and inside it ops on distinct names may be dropped (reordered journal) |

The fuzzer (`src/fuzz/powercut_fuzzer.cc`, driver `tools/fuzz_powercut.cc`) runs random
Put / Delete / WriteBatch / snapshot-check / Flush sequences with a tiny write buffer (1 KB) and
tiny files (1 KB), so flushes, L0->L1 and deeper compactions, manifest rewrites and WAL
switches all happen every few operations. The cut lands on a random filesystem op (or during
`DB::Open` itself, 30% of rounds). After `ApplyCrash` it reopens and checks:

- **I1** the DB opens;
- **I2** every write acknowledged with `WriteOptions::sync` (or before a `Flush()`) is present;
- **I3** the recovered state equals `history[0..k)` for some k: a prefix of the acknowledged
  history, no hole, no half of a batch (the recovered sequence number must be a write boundary);
- **I4** snapshots see exactly the state they were taken at, and `Get` agrees with the iterator.

Three rounds of (ops, crash, reopen, verify) per iteration, then a clean close + reopen.

## Baseline (fixed engine)

```
$ build/fuzz_powercut --iterations=1000 --seed=1
iterations=1000 crashes=4196 (during open: 1196) ops=136478 sync_acked_writes=26316 snapshot_checks=6601 torn_logs_recovered=598
damage applied: files_lost=2130 bytes_truncated=219388 pages_damaged=47 dir_ops_dropped=4262
failures=0

$ build/fuzz_powercut --iterations=20000 --seed=2
iterations=20000 crashes=82866 (during open: 22866) ops=2757610 sync_acked_writes=525425 snapshot_checks=135432 torn_logs_recovered=11800
damage applied: files_lost=42546 bytes_truncated=4389915 pages_damaged=686 dir_ops_dropped=84684
failures=0
```

(`results/fuzz-1000-seed1.txt`, `results/fuzz-20000-seed2.txt`.) The "damage applied" line is the
point: the model really did lose 42k directory entries and truncate 4.4 MB of unsynced bytes,
and the engine recovered a consistent history prefix every time.

## The three ordering bugs

To make the story reproducible, the three classic mistakes are kept in the code behind
`Options::bug_*` flags (default off), and `--bug=wal|dir|current` turns one on. Each was first
written the naive way, then fuzzed, then fixed; the fuzzer output below is from
`results/fuzz-bug-*.txt` (1000 iterations, seed 1).

### Bug 1: WAL acknowledged before fsync (`--bug=wal`)

**Naive code.** `DBImpl::Write` appended the record, called `Flush()` (i.e. `write(2)`) and
returned OK for `WriteOptions{sync=true}`. The memtable switch likewise did not fsync the old
WAL before opening the new one.

**How it surfaced.** 613 of 1000 iterations:

```
FAIL iteration=0 round=1 seed=1000003: acked write lost: last sync-acked seq=17 but recovered seq=16 (16 ops durable, history=30)
FAIL iteration=2 round=0 seed=1000005: acked write lost: last sync-acked seq=41 but recovered seq=33 (40 ops durable, history=42)
```

All 613 failures are invariant I2: the write the caller was told is durable is gone. The
`torn_logs_recovered=1028` counter (vs 598 in the fixed engine over the same seed) shows the
recovery code was doing its job - stopping at the first bad CRC - the bytes simply never
reached the disk.

**Fix.** `log_->Sync()` before acknowledging a sync write (`src/db_impl.cc`, `DBImpl::Write`),
and `SwitchMemTable` fsyncs the old WAL before the first write to the new one so a cut can only
remove a suffix of the history (`PosixWritableFile::Sync` uses `F_FULLFSYNC` on macOS, where
plain `fsync(2)` does not flush the drive cache).

### Bug 2: file fsync'ed, directory entry not (`--bug=dir`)

**Naive code.** New SSTs, new WALs, the new MANIFEST and the renamed CURRENT were all
fsync'ed as files, but `SyncDir()` was never called. On every mainstream filesystem a
`create`/`rename` is a directory-block mutation with its own durability: `fsync(fd)` of the
file does not cover it.

**How it surfaced.** 998 of 1000 iterations, with four distinct symptoms:

```
 344  open failed: Corruption: manifest references missing file fuzzdb/NNNNNN.sst
 340  acked write lost: last sync-acked seq=N but recovered seq=N
 283  open failed: Corruption: CURRENT points at a missing MANIFEST-NNNNNN
  29  recovered state is not the history prefix (k=...): iterator key mismatch
```

- *missing SST*: the flush wrote and fsync'ed `000025.sst`, the MANIFEST (fsync'ed) recorded it,
  the old WAL was deleted - and the `.sst` directory entry never became durable. The data was
  acknowledged, then lost, and the DB cannot even open.
- *acked write lost*: the same for a freshly created WAL: the write was fsync'ed into a file
  that no longer has a name.
- *missing MANIFEST*: `CURRENT` was swapped to point at `MANIFEST-000003` whose entry was lost.
- *not a prefix*: the subtle one. Two WAL files were created in a row; the directory journal
  committed the second create but not the first, so recovery replayed WAL N+2 on top of the
  SSTs while WAL N+1 was gone: a **hole** in the middle of the history, which no amount of
  per-write fsync would have prevented. A unit test cannot produce this; only a filesystem model
  with reorderable directory entries does.

**Fix.** `fs_->SyncDir(dbname)` after every file creation that is about to be referenced
(`WriteLevel0Table`, `DoCompaction`, `SwitchMemTable`, new MANIFEST in
`VersionSet::LogAndApply`, after the CURRENT rename in `VersionSet::SetCurrentFile`), always
*before* the reference (manifest edit / first WAL write) is made durable. This is the
"unsynced directory entry" bug.

### Bug 3: CURRENT rewritten in place (`--bug=current`)

**Naive code.** `VersionSet::SetCurrentFile` opened `CURRENT` with truncate, wrote
`MANIFEST-NNNNNN\n`, closed it. No temp file, no fsync, no rename.

**How it surfaced.** 979 of 1000 iterations:

```
FAIL iteration=0 round=0 seed=1000003: open failed: Corruption: CURRENT file is malformed (1 bytes)
FAIL iteration=2 round=0 seed=1000005: open failed: Corruption: CURRENT file is malformed (11 bytes)
```

Truncate-then-write is two filesystem states with a window between them; the cut leaves a
0-15 byte `CURRENT` and the whole database is unreachable even though every SST and manifest
on disk is intact.

**Fix.** Write `CURRENT` contents to `NNNNNN.tmp`, `Sync()` it, `rename()` over `CURRENT`,
`SyncDir()`. Rename is atomic, so `CURRENT` is always either the old or the new pointer. The
old MANIFEST is only deleted after the swap is durable (`DeleteObsoleteFiles` runs after
`LogAndApply`).

## Bonus: an MVCC bug the fuzzer found that was not planted

While bringing the fuzzer up (before the three injected bugs were even tried) it reported, with
no crash involved at all:

```
FAIL iteration=320 round=2 seed=1000323: snapshot check (snapshot seq=96, latest=100, files[ 0 2 0 0 ]): Get(key0023) = NotFound, expected value
```

The iterator saw the right value as of the snapshot but `Get` did not, always with exactly two
L1 files. Cause: a compaction splits its output at `target_file_size` and the split can fall
*between two versions of the same user key*, so file A ends with `key0023@seq99` (a tombstone)
and file B starts with `key0023@seq90` (the value the snapshot at 96 needs). `Version::Get`
chose the file by **user-key** range (`largest.user_key >= key`) and only looked in file A.
Fix (`src/version.cc`, `Version::Get`): binary-search the level by **internal-key** order
(`largest >= (key, snapshot_seq)`), which lands on file B. The iterator path was already
internal-key ordered, which is why only point reads were wrong. This is a textbook MVCC
corner that a hand-written test for "snapshot survives compaction" (`DBTest.SnapshotIsolationAcrossFlushAndCompaction`)
did not hit, because it needs a split exactly at a key boundary.

## A second real bug: deleted key reappears after compaction

Found by running the fuzzer on Linux. Its random distributions differ between standard libraries, so the same seeds explore different sequences than on macOS.

```
FAIL iteration=2112 round=0 seed=2002118: snapshot check (snapshot seq=60, latest=64, files[ 0 3 0 0 ]): iterator yields extra key key0039
```

Compaction could end an output file between two versions of one user key. A later compaction picks a single file from the level, so it could move the newer delete down and leave the older value above it, where it is found first. LevelDB had the same class of bug. The fix is to split output only when the user key changes.

## Reproduce

```
make                                   # cmake + ninja, Release
build/fuzz_powercut --iterations=1000 --seed=1
build/fuzz_powercut --iterations=1000 --seed=1 --bug=wal
build/fuzz_powercut --iterations=1000 --seed=1 --bug=dir --verbose   # prints the on-"disk" listing after the first failure
build/fuzz_powercut --iterations=1 --first=320 --seed=1              # replay one iteration exactly
```
