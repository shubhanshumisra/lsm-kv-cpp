# RESULTS

Machine: Apple M5 Pro (15 cores), 24 GB, macOS 27.2.1, Apple clang 21.0.0, `-O3`/Release, CMake + Ninja.
Disk: the internal NVMe SSD, model **APPLE SSD AP1024Z** (`system_profiler SPNVMeDataType`), APFS.
Date: 21 Dec 2026. Other builds were running on the machine in parallel (shared box); benchmarks
were limited to <= 4 threads as required.

## Summary of measured values

| measure | value | where measured |
|---|---|---|
| `<x>K writes/s` | **537K/s** fillseq, **463K/s** fillrandom (1 thread, 1M ops, 16 B keys, 100 B values, WAL on, `sync=false`); 4 threads: 314K / 281K | `results/bench-summary.md` (median of 3) |
| `<y>K point reads/s` | **1,003K/s** (1 thread) and **1,544K/s** (4 threads) readrandom over the 1M-key set, 93% block-cache hit rate; **680K/s** with an 8 MB block cache (9.9% hit, reads go to `pread` / OS page cache); **376K/s** on a 5M-key, 3-level DB with a 55% hit rate | `results/bench-t*-run*.txt`, `results/bench-smallcache-8MB-t1.txt`, `results/bench-5M-t1.txt` |
| `<n> runs` | **21,000** fuzz iterations (1,000 with seed 1 + 20,000 with seed 2) = **87,062** simulated power cuts, 0 invariant failures; 3 crashes per iteration, ~130 ops per iteration | `results/fuzz-1000-seed1.txt`, `results/fuzz-20000-seed2.txt` |
| 3 ordering bugs | WAL fsync after ack (613/1000 iterations fail), unsynced directory entry after create/rename (998/1000), in-place CURRENT rewrite (979/1000), each reproducible with `--bug=` | `results/fuzz-bug-{wal,dir,current}.txt`, FUZZ_FINDINGS.md |

## Throughput (1M ops, 16 B keys, 100 B values, write buffer 16 MB, block cache 256 MB)

Command (3 runs per thread count, fresh DB each run, medians below):

```
scripts/run_bench.sh
# = for T in 1 4: build/db_bench --db=/tmp/lsm-bench-db --num=1000000 --threads=$T --write_buffer_size=16777216 \
#     --benchmarks=fillseq,waitforcompaction,readrandom,fillrandom,waitforcompaction,readrandom,readseq
```

| threads | benchmark | runs (ops/s) | median ops/s |
|---|---|---|---|
| 1 | fillseq | 548780, 537049, 528029 | **537049** |
| 1 | readrandom (after fillseq, 100% keys exist) | 1067165, 1003165, 533231 | **1003165** |
| 1 | fillrandom | 471622, 463468, 400528 | **463468** |
| 1 | readrandom (after fillrandom, 63% keys exist) | 666671, 656385, 501360 | **656385** |
| 1 | readseq (full iterator scan) | 21660493, 22016591, 18348484 | **21660493** |
| 4 | fillseq | 280706, 319430, 314383 | **314383** |
| 4 | readrandom (after fillseq) | 882929, 1565022, 1544040 | **1544040** |
| 4 | fillrandom | 226514, 285299, 281319 | **281319** |
| 4 | readrandom (after fillrandom) | 1040559, 1143087, 1138745 | **1138745** |
| 4 | readseq | 23926021, 23847377, 23564805 | **23847377** |

Per run the DB did 17 flushes and 4 L0->L1 compactions (246 MB flushed, 474 MB compaction
input), ending with 2 L1 files of 118 MB; no write stalls (`stalls=0ms`).

Other measured points:

| run | result | file |
|---|---|---|
| sync writes, 1 thread (`--sync=1`, `F_FULLFSYNC` per commit, 3000 ops) | **327 ops/s** (3.06 ms/op) | `results/bench-sync-t1.txt` |
| sync writes, 4 threads (group commit) | **816 ops/s** (1.23 ms/op) | `results/bench-sync-t4.txt` |
| compaction rate limiter 32 MB/s, fillrandom 1M | 203K writes/s; limiter slept 4.4 s, writers stalled 2.96 s on the L0 stop trigger (the limiter works and shows up as back-pressure); reads afterwards 1.15M/s | `results/bench-ratelimit-32MBps.txt` |
| 8 MB block cache, 1 thread, readrandom after fillrandom | **680K reads/s** at a 9.9% cache hit rate | `results/bench-smallcache-8MB-t1.txt` |
| 8 MB block cache, 4 threads | 594K reads/s | `results/bench-smallcache-8MB-t4.txt` |
| 5M ops fillrandom, 64 MB write buffer, 1 thread | **404K writes/s**; 3 levels (L0 2 files, L1 4, L2 2; 10 flushes, 2 compactions, 2 trivial moves); readrandom 5M: **376K/s** at 55% hit; readseq 15.5M entries/s | `results/bench-5M-t1.txt` |

## Fuzzing

```
build/fuzz_powercut --iterations=1000 --seed=1
iterations=1000 crashes=4196 (during open: 1196) ops=136478 sync_acked_writes=26316 snapshot_checks=6601 torn_logs_recovered=598
damage applied: files_lost=2130 bytes_truncated=219388 pages_damaged=47 dir_ops_dropped=4262
failures=0

build/fuzz_powercut --iterations=20000 --seed=2
iterations=20000 crashes=82866 (during open: 22866) ops=2757610 sync_acked_writes=525425 snapshot_checks=135432 torn_logs_recovered=11800
damage applied: files_lost=42546 bytes_truncated=4389915 pages_damaged=686 dir_ops_dropped=84684
failures=0
```

Both runs take under a second each per thousand iterations (in-memory filesystem). With the
injected bugs on (`results/fuzz-bug-*.txt`, 1000 iterations each): `wal` 613 failures,
`dir` 998, `current` 979 - all three are found within the first iteration.

## Tests

```
make test   ->  [  PASSED  ] 26 tests.  (build/lsm_tests, googletest 1.18)
```

Covers crc32c, varints, internal-key ordering, memtable versions, write batches, bloom
false-positive rate, WAL torn tail / flipped byte, mock-filesystem crash semantics (unsynced tail,
unsynced rename), rate limiter, SSTable build/read/bloom/cache/corruption, DB put/get/delete,
WAL recovery, flush + compaction correctness against a model, snapshot isolation across a full
compaction, obsolete-version dropping, batch atomicity, iterator seek/tombstones, 4 concurrent
writers, sync-write survival under a crash, rate-limited flush, and two in-process fuzz runs
(clean: 0 failures; each injected bug: > 0 failures).

## Honest caveats

- **"NVMe"**: the Mac's internal SSD is NVMe (Apple SSD AP1024Z), but the non-sync benchmarks are
  not disk-bound: the 1M-key data set (118 MB) sits in the 256 MB block cache (93% hit rate) and
  in the OS page cache, and non-sync writes only reach the page cache before the ack. The numbers
  measure the engine (memtable, WAL path, SST lookups, bloom filters, cache), not the drive. The
  drive shows up in the `sync=1` row (F_FULLFSYNC, ~3 ms) and in the rate-limiter run.
- **Writes do not scale with threads** (4 threads: 314K/s vs 537K/s single-threaded). Writers are
  serialised by design (one WAL, one memtable writer); group commit merges queued batches, but
  with 1-entry batches the condition-variable hand-offs cost more than the merging saves. Reads
  scale (1.0M -> 1.54M/s).
- The third single-thread run of each pair is noticeably slower (533K vs 1.0M reads/s); the
  machine was shared with other builds, which is why medians are reported.
- RocksDB itself was not installed (`brew list rocksdb` empty, and the brief said not to install
  it), so there is no side-by-side number. The harness accepts the same core `db_bench` flags
  (`--benchmarks`, `--num`, `--reads`, `--threads`, `--key_size`, `--value_size`, `--sync`,
  `--db`, `--cache_size`, `--write_buffer_size`, `--bloom_bits`), so the same command line can
  be pointed at RocksDB's `db_bench` later.
- The power-cut model is a model: it assumes a journaling filesystem whose directory updates
  commit in order (with occasional reordering of independent entries) and whose file data past the
  last fsync can be truncated or page-wise lost. It does not model disk-level sector tearing inside
  a 512-byte page, nor misdirected writes.
- Not implemented: reverse iteration (`Prev`), compression, prefix-compressed blocks, column
  families, multi-process locking (`LOCK` file), range deletes. One background thread does both
  flushes and compactions (a flush pre-empts a running compaction).
