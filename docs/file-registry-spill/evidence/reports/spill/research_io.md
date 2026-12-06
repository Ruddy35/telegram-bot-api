# Research label `io` (restored from the structured output)

The subagent could not write REPORT.md, so its structured output is the report. Note from the agent:

> NOT WRITTEN: the harness refused the REPORT.md write ("Subagents should return findings as text"), so the full report is in this output. Intended path: $SCRATCH/spill/io/REPORT.md. Raw fio JSON and text outputs are in $SCRATCH/spill/io/res/. The programs are in $SCRATCH/spill/io/: runfio.sh, recread.c, fsprobe.c, pageout.c, interleave.cpp, sizes.cpp.


## Key findings

* TEST MACHINE IS NOT REPRESENTATIVE. It is a Firecracker VM: kernel 6.18.44, 4 vCPU, 16 GiB RAM, no swap. The disk is a virtio /dev/vda with ext4 (relatime, discard, delalloc, commit=5, data=ordered), mq-deadline, read_ahead_kb=128. The guest reports rotational=1, but 4 KiB reads take 28-80 us, so the host probably serves the disk from its page cache or NVMe. drop_caches works, so 'cold' means cold in the guest only. Another session's CPU-bound benchmark (compression label, 1 core) ran during the per-filesystem, record and pageout tests. Only ratios and kernel behaviour transfer to production, not absolute latencies.
* A page-cache hit is about 50-100x cheaper than a miss. fio, 4 GiB file, 4 KiB random reads at QD1: buffered cold p50 37.6 us / p99 73 us / p99.9 358 us / p99.99 1.66 ms. O_DIRECT io_uring QD1 p50 28.0 / p99 52 / p99.9 268 us. Buffered warm p50 0.84 / p99 1.29 / p99.9 26 us. Warm mmap p50 0.40 / p99 0.77 us. Files never read in this VM (O_DIRECT): p50 77 us, p99.9 979 us, p99.99 55 ms. Results are in res/rr4k_*.json.
* Readahead is the main source of read amplification. Bytes read from the device per 4 KiB random read: 5,693 B (1.39x) with default advice, 4,180 B (1.02x) with POSIX_FADV_RANDOM. On loop-mounted ext4/XFS/btrfs the default gave 6,020 / 5,764 / 5,716 B per read. mmap with default advice uses read-around: on small records it read 55,757 B per 425-byte record (12.7x), and fio's default mmap test pulled the whole 4 GiB file into cache. MADV_RANDOM brings mmap back to 4,381 B per record.
* Small-record reads (recread: 2 GiB O_TMPFILE, 5.05 M packed records of 150-700 B, mean 425 B, 10.3% straddle a 4 KiB boundary, 30k random reads per case):
- cold pread FADV_RANDOM: p50 41.2 / p99 80.9 / p99.9 268 us, 4,366 device bytes per record.
- cold pread FADV_NORMAL: p50 48.8 / p99 89.9 / p99.9 193 us.
- O_DIRECT aligned: p50 45.3 us.
- warm pread: p50 0.50 / p99 1.26 / p99.9 4.65 us.
- O_DIRECT on warm data: still 44.1 us, because it bypasses the cache. So O_DIRECT would need a user-space cache, and that cache would live in the heap.
- POSIX_FADV_DONTNEED on a 2 GiB clean cached file took 4.9 ms and dropped everything. While the file was mmapped and touched it dropped nothing. Right after writing 256 MiB it took 65.9 ms: it starts writeback itself, then drops the pages.
* Queue depth (O_DIRECT io_uring 4 KiB): 23.9k IOPS at QD1 (p50 28 us), 76k at QD4 (p50 45 us), 164k at QD16 (p50 81 / p99 249 us), 251k at QD64 (p50 226 / p99 692 us). A loader called from FileManager's synchronous accessors runs at QD1, so per-read latency is the budget, not IOPS. Only an asynchronous, batching loader gets the higher-QD gains.
* Appending is never the bottleneck; fsync per small write is the only expensive pattern.
- Buffered writes without sync (vda ext4): 256 B writes at 1.99 M/s (485 MiB/s); 1 MiB writes over 4 GiB plus a final fsync at 1,022 MiB/s.
- fdatasync after every 4 KiB append: fdatasync p50 313 / p99 717 / p99.9 38,535 us, 3.0x device bytes (fio default preallocation).
- fdatasync every 1 MiB: fdatasync p50 1.48 ms / p99 2.6 ms, 1.01x.
- Overwriting already-written blocks: fdatasync p50 142 us, 1.04x.
- Loop filesystems, 4 KiB append + fdatasync each: ext4 6.0x (fdatasync p50 692 us), XFS 1.38x (514 us), btrfs 37.7x (1,012 us), btrfs with chattr +C 36.9x. So +C does not help appends.
- 64 KiB appends + fdatasync per 1 MiB: ext4 1.02x, XFS 1.00x, btrfs 1.16x.
- Unsynced appends: 1.00x on all three filesystems.
* Durability is not needed for correctness, and the ephemeral-file primitives work. FileIds are valid only for the life of the instance (RESTARTS.md:14 'Never: an integer file_id must stay valid for the lifetime of the instance'), and a crash discards everything anyway.
- O_TMPFILE works on ext4, XFS, btrfs and tmpfs, also with O_DIRECT (fsprobe, res/fsprobe.txt).
- A 1 GiB O_TMPFILE showed only in df (+1024 MiB) and in /proc/<pid>/fd as '<dir>/#901634 (deleted)'. Its space was released on close.
- Supported on all four: PUNCH_HOLE, KEEP_SIZE and default fallocate.
- COLLAPSE_RANGE is missing on btrfs and tmpfs; ZERO_RANGE is missing on tmpfs.
- FS_NOCOW_FL is btrfs-only.
- fallocate of 256 MiB took 372-447 us on ext4, 386 us on XFS, 53 us on btrfs, and 17 ms on tmpfs (it zero-fills RAM).
- Delalloc appends gave 2-6 extents per GiB even without fallocate.
* The spill file's page cache is outside the heap but is charged to the container's memory cgroup. A child cgroup (v1) that wrote and read 512 MiB showed memory.usage 526 MiB (cache=512 MiB, dirty=512 MiB). After setting limit_in_bytes to 256 MiB, usage dropped to 255 MiB with no OOM: it was reclaimed after writeback. So a 'used heap shrank by 502.7 MiB' metric does not count the spill file's cached pages. Those pages are reclaimable, however.
* Writeback of unsynced, short-lived data depends on kernel heuristics, not on the journaling mode. 256 MiB written without a sync, device writes counted after 12 s:
- ext4 data=writeback: 0 MiB (2 of 2 runs).
- ext4 data=ordered: 216-228 MiB in 2 of 3 runs, 0 in 1.
- XFS: 248-256 MiB (3 of 3).
- btrfs: 160 MiB (2 of 2).
A file written and unlinked within 2 s on ext4 data=writeback caused 0 device writes within 34 s. The written volume is 1.00x in every case. For a spill file, writeback is wanted anyway, because only clean pages can be evicted.
* Expected random-read latency by device, from fetched vendor docs:
- HDD 7200 rpm, Seagate Exos X20: 168 IOPS random read 4K QD16 with write cache disabled; average latency 4.16 ms (rotational only). QD1 with the seek is about 12 ms, about 80 IOPS (ESTIMATE; the ~8 ms seek is common knowledge, not from the datasheet).
- SATA SSD, Samsung 870 EVO: 13,000 IOPS 4K at QD1 (about 77 us per read), 98,000 at QD32.
- NVMe, Samsung 990 PRO: 22K IOPS at QD1 (about 45 us), 1.2-1.4 M at QD32.
- AWS gp3: 'single-digit millisecond latency'; 3,000 IOPS baseline, up to 80,000; 125 MiB/s baseline.
- AWS io2/io2a: 'average latency of under 500 microseconds for 16KiB I/O'; up to 256,000 IOPS.
The 'well under a second' target is trivially met for one record on every device; the binding limit is the stall on scheduler 0.
* The code forces misses to be synchronous on the TDLib thread, so every disk millisecond stalls ALL bots.
- All Td instances run on scheduler 0 (docs/architecture/README.md:103).
- FileManager hands out node state synchronously: get_file_node_raw returns a raw pointer (td/telegram/files/FileManager.cpp:2682-2694), and FileManager::get_file_view is a const method (FileManager.cpp:4087).
- grep finds 154 'get_file_view(' call sites in 37 .cpp files of td/telegram.
A spilled node must therefore be loaded synchronously unless the loader is redesigned to be asynchronous. The device type sets the price: NVMe/SATA tens of us, cloud SSD hundreds of us to ms, HDD about 10 ms per miss.
* MADV_PAGEOUT works mechanically with zram or zswap. Test: 1 GiB anonymous arena with synthetic heap-like content (res/pageout_*.txt).
- No swap: MADV_PAGEOUT has no effect (RSS stays 1025 MiB).
- zram lz4: pageout took 1,686 ms (6.43 us/page) in the CALLING thread. RSS fell from 1025 to 1 MiB, zram used 618 MiB (ratio 1.66). Refault p50 4.60 / p99 6.52 / p99.9 28.5 us (major faults).
- zram lzo-rle: 6.21 us/page, ratio 1.77, refault p50 4.52 us.
- zswap (lzo) over a disk swap file: 6.69 us/page, pool 563 MiB (ratio 1.82), refault p50 5.20 / p99 7.02 us, no disk I/O.
- Disk swap without zswap: pageout took 344-414 ms (asynchronous writeback), but memory was NOT freed: SwapCached=1023 MiB until reclaim. Refaults from the swap cache took 1.2 us. After pressure evicted the swap cache (1200 MiB cgroup), refaults took p50 43-47 / p99 69-74 / p99.9 100-283 us from disk.
- MADV_COLD alone did nothing without memory pressure.
- vm.page-cluster 3 vs 0 made no difference for random refaults: VMA-based swap readahead shrank to 4 KiB per I/O.
* On the current glibc heap, OS-level paging of cold FileNodes is blocked by allocation interleaving.
- Each file is 5-8 separate heap chunks: FileNode via td::make_unique at FileManager.cpp:1665, 1709, 1796, 1852 and 1939; FileIdInfo at FileManager.cpp:4764; std::map index nodes (FileManager.h:894-896); location strings; file_ids_ vector; unique_ptrs.
- Measured with the TDLib headers (sizes.cpp): sizeof(FileNode)=464 B (480 B glibc chunk); std::map<FullRemoteFileLocation,FileId> node 152 B (160 B chunk); FullRemoteFileLocation 112 B.
- All bots allocate from the scheduler-0 thread's arena, so cold nodes of one bot share pages with hot objects of every other bot.
- MODEL (interleave.cpp, real glibc malloc, 300k files, 5% hot), fraction of cold file bytes on pages with no hot byte: 4.3% (random hot files) and 5.9% (newest hot) when the other long-lived objects are hot; 44.0% / 57.5% when 20% of them are hot; 76.4% / 99.3% when all of them are cold.
- The model leaves out three more refault sources: glibc free/consolidation touching neighbouring chunk headers, std::map lookups walking about 20 mostly-cold nodes, and malloc_trim on scheduler 2 (telegram-bot-api/ClientManager.cpp:232-236).
* A dedicated arena for cold nodes would make MADV_PAGEOUT effective, but it is the same work as the disk format. The node plus its std::string, vector and unique_ptr members (global allocator) must be deep-copied, and the std::map nodes cannot move without changing the index. That is serialization into compact records, i.e. the disk format minus the file I/O. What the OS adds on top: about 1.7-1.8x compression (synthetic data) at about 5 us per refault, at page granularity. It needs swap or zram on the host, and the compression runs synchronously in whichever thread calls madvise (1.7 s per GiB here).
* The rotational flag is unreliable for runtime disk detection: this VM reports /sys/block/vda/queue/rotational=1 while measuring 28-80 us per 4 KiB read. Disk-type-dependent behaviour should use a short timing probe of O_DIRECT 4 KiB reads on the spill file at startup, or a config flag.

## Numbers

* **what**: Random 4 KiB buffered read, cold page cache, default readahead, QD1 (vda); **value**: p50 37.6 us, p99 73.2 us, p99.9 358 us, p99.99 1,663 us; 26,290 IOPS; 5,693 device B per I/O; **how**: runfio.sh rr4k_buf_cold_normal 1 --filename=data/f4g --rw=randread --bs=4k --size=4G --ioengine=psync --fadvise_hint=0 --runtime=20 --time_based --randrepeat=0 (drop_caches before the run)
* **what**: Random 4 KiB buffered read, cold, POSIX_FADV_RANDOM; **value**: p50 41.2 us, p99 76.3 us, p99.9 367 us; 4,180 device B per I/O (1.02x); **how**: Same command with --fadvise_hint=random
* **what**: Random 4 KiB O_DIRECT read, QD1 / QD4 / QD16 / QD64 (io_uring); **value**: QD1: 23.9k IOPS, p50 28.0 / p99 52.0 / p99.9 268 us. QD4: 76k IOPS, p50 45 us. QD16: 164k IOPS, p50 81 / p99 249 us. QD64: 251k IOPS, p50 226 / p99 692 / p99.9 1,466 us; **how**: fio --direct=1 --ioengine=io_uring --iodepth=N --bs=4k --rw=randread, 12 s each
* **what**: Random 4 KiB read, warm page cache: pread vs mmap; **value**: pread p50 0.84 / p99 1.29 / p99.9 26 us (911k IOPS); 512 B pread p50 0.51 us; mmap p50 0.40 / p99 0.77 / p99.9 4.19 us; **how**: fio --invalidate=0 after cat file >/dev/null; ioengine psync vs mmap
* **what**: Cold mmap random 4 KiB with MADV_RANDOM; **value**: p50 42.8 us, p99 77.3 us, p99.9 301 us, p99.99 73.9 ms; 5,551 device B per I/O; **how**: fio --ioengine=mmap --fadvise_hint=random after drop_caches
* **what**: O_DIRECT 4 KiB reads of files never read in this VM; **value**: p50 77.3 us, p99 132 us, p99.9 979 us, p99.99 55.3 ms; **how**: fio --readonly --direct=1 --number_ios=20000 on /opt/pw-browsers/.../chrome (309 MB)
* **what**: Small-record (mean 425 B) random read, cold, pread FADV_RANDOM / FADV_NORMAL; **value**: FADV_RANDOM: p50 41.2 / p99 80.9 / p99.9 268 us, 4,366 B read per record. FADV_NORMAL: p50 48.8 / p99 89.9 / p99.9 193 us, 4,387 B; **how**: recread data 2048 30000 777 (res/recread_vda_2g_run2.txt)
* **what**: Small-record read, cold mmap MADV_NORMAL (read-around amplification); **value**: 55,757 device B per 425 B record (12.7x the pread case); p50 19.1 / p99 164 / p99.9 687 us; **how**: recread, mmap of the O_TMPFILE, memcpy of a random record after POSIX_FADV_DONTNEED
* **what**: Small-record read, warm pread / warm O_DIRECT; **value**: Warm pread p50 0.50 / p99 1.26 / p99.9 4.65 us. Warm O_DIRECT p50 44.1 us (always hits the device); **how**: recread warm phase
* **what**: Fraction of 425 B packed records straddling a 4 KiB boundary; **value**: 10.3% (about 1.1 I/Os per miss without block padding); **how**: Computed by recread while building 5.05 M records
* **what**: Buffered append throughput without sync; **value**: 256 B writes: 1.99 M/s (485 MiB/s). 4 KiB: 2,125 MiB/s. 64 KiB: 3,684 MiB/s. 1 MiB over 4 GiB plus final fsync: 1,022 MiB/s; **how**: fio --rw=write --ioengine=psync with --bs=256/4k/64k/1M; --end_fsync=1 for the 4 GiB run
* **what**: fdatasync cost on vda ext4; **value**: Per 4 KiB append: p50 313 / p99 717 / p99.9 38,535 us, 3.0x device bytes. Per 1 MiB batch: p50 1,483 / p99 2,605 / p99.9 6,128 us, 1.01x. Overwrite of written blocks: p50 142 us, 1.04x; **how**: fio --fdatasync=1 or --fdatasync=256 with --bs=4k; device bytes from /sys/block/vda/stat
* **what**: Write amplification of 4 KiB append + fdatasync each, per filesystem (no prealloc); **value**: ext4 6.0x (fdatasync p50 692 us), XFS 1.38x (514 us), btrfs 37.7x (1,012 us), btrfs chattr +C 36.9x (995 us); **how**: Loop images (losetup --direct-io=on) mounted noatime; fio --fallocate=none --fdatasync=1 --bs=4k, 10 s; loopN stat
* **what**: Write amplification of 64 KiB appends + fdatasync per 1 MiB, per filesystem; **value**: ext4 1.02x (fdatasync p50 1.91 ms), XFS 1.00x (1.73 ms), btrfs 1.16x (2.28 ms), btrfs +C 1.16x (2.18 ms); unsynced append 1.00x on all; **how**: fio --bs=64k --fdatasync=16 --fallocate=none on the loop filesystems
* **what**: Cold random 4 KiB read p50 per filesystem (loop over vda); **value**: FADV_RANDOM: ext4 85.5 us, XFS 76.3 us, btrfs 77.3 us. O_DIRECT: ext4 81.4 us, XFS 60.2 us, btrfs 78.3 us; **how**: fio on a 1500M file in each loop filesystem after drop_caches
* **what**: Page cache charged to the memory cgroup; **value**: 512 MiB written+read: memory.usage 526 MiB (cache 512, dirty 512). After limit 256 MiB: usage 255 MiB, no OOM; **how**: Child memory cgroup (v1); dd + cat inside it; memory.stat
* **what**: MADV_PAGEOUT of 1 GiB anonymous arena with zram lz4 / lzo-rle; **value**: lz4: 1,686 ms (6.43 us/page) in the calling thread, zram used 618 MiB (ratio 1.66 on synthetic data), refault p50 4.60 / p99 6.52 / p99.9 28.5 us. lzo-rle: 6.21 us/page, 578 MiB (1.77), refault p50 4.52 us; **how**: pageout 1024 20000 heap with /dev/zram0 as swap (system restored afterwards)
* **what**: MADV_PAGEOUT with zswap (lzo) over a disk swap file; **value**: 6.69 us/page; zswap pool 563 MiB for 1024 MiB (ratio 1.82); refault p50 5.20 / p99 7.02 / p99.9 31.6 us; 0 disk reads; **how**: pageout 1024 20000 heap; zswap enabled=Y, compressor lzo
* **what**: MADV_PAGEOUT with disk swap, no zswap; **value**: 344-414 ms; RSS 1 MiB but SwapCached 1023 MiB (memory not freed). After the swap cache was evicted by pressure in a 1200 MiB cgroup, refault p50 42.9-46.9 / p99 69-74 / p99.9 100-283 us from disk; **how**: pageout 1024 20000 heap 1000 inside a cgroup with limit 1200 MiB; vm.page-cluster 3 and 0
* **what**: Object sizes in the glibc heap per file (TDLib headers); **value**: sizeof(FileNode)=464 B (480 B chunk); std::map<FullRemoteFileLocation,FileId> node 152 B (160 B chunk); FullRemoteFileLocation 112 B; LocalFileLocation 56 B; NewRemoteFileLocation 136 B; **how**: sizes.cpp compiled with flags from build-pr3/compile_commands.json, linked against the static TDLib libs
* **what**: Cold file bytes on pages with no hot byte (glibc interleaving MODEL, 300k files, 5% hot); **value**: Other long-lived objects all hot: 4.3% (random hot) / 5.9% (newest hot). 20% hot: 44.0% / 57.5%. All cold: 76.4% / 99.3%; **how**: interleave 300000 {random,newest} {1.0,0.2,0.0} 1 (res/interleave.txt); this is a model, not production data
* **what**: Synchronous FileView accessors in TDLib; **value**: 154 call sites of get_file_view( in 37 .cpp files of td/telegram; **how**: grep -rn 'get_file_view(' td/td/telegram --include=*.cpp | wc -l
* **what**: Vendor QD1 random-read latency; **value**: NVMe 990 PRO 22K IOPS (about 45 us). SATA 870 EVO 13K IOPS (about 77 us). HDD Exos X20 4.16 ms average rotational latency, 168 IOPS at QD16 (QD1 about 12 ms is an ESTIMATE). gp3 'single-digit millisecond'. io2 under 500 us average for 16 KiB; **how**: Fetched datasheets (pdftotext) and the AWS EBS user guide
* **what**: Spill file size for 665,053 records (ESTIMATE); **value**: About 65-160 MiB at 100-250 B per stored record; the per-record size depends on the format and compression labels; **how**: Arithmetic; not measured

## Risks and objections

* The VM disk is virtualized and probably host-cached. Absolute latencies (28-80 us) are close to NVMe and say nothing about production HDD, SATA or cloud disks. Production values come from the vendor numbers, which are 'up to' figures; independent reviews measure lower.
* Another session's CPU-bound benchmark (compression label) ran during the per-filesystem, record and pageout tests, and the disk is shared with other sessions. One run read 503 MiB more than expected from vda, which was foreign I/O. Tails (p99.9 and above) may be inflated.
* The zram/zswap compression ratios (1.66-1.82) come from synthetic heap-like data, not real FileNode memory. Real ratios must come from the compression label or a heap dump.
* The interleaving result is a model with an assumed allocation mix and lifetimes. It shows the mechanism and the sensitivity to how hot the other objects are, not the production fraction. The zero-code process_madvise/zswap experiment would measure the real fraction.
* The HDD QD1 latency (about 12 ms) adds a common-knowledge seek time (~8 ms) to the datasheet's 4.16 ms rotational latency. The datasheet gives only 168 IOPS at QD16.
* The writeback timing of unsynced data was inconsistent: ext4 data=ordered flushed 216-228 MiB within 12 s in 2 of 3 runs and 0 in 1. I did not pin down the cause; per-device writeback-threshold heuristics are plausible but unverified.
* POSIX_FADV_DONTNEED does not drop pages that are mapped, and it only drops dirty pages after its own writeback finishes. A spill design that relies on DONTNEED to 'free' memory must avoid mmap.
* Buffered write() success does not mean the data is on the device. If the design's rule 'free only after the write succeeded' must hold against device errors, it needs a batched fdatasync (or O_DIRECT writes) on a helper thread plus a per-record CRC. With a writeback EIO and no fsync, a spilled record could be lost while its FileId must stay valid.
* The user's '502.7 MiB heap shrink' metric excludes the spill file's page cache. That cache is charged to the container cgroup (measured), so container memory saving is lower by the cached part of the file (estimated 65-160 MiB at most; reclaimable).
* Synchronous loading on scheduler 0 is forced by the current code (154 get_file_view call sites; get_file_node_raw returns a pointer). On gp3 or HDD, a burst of cold misses stalls every bot for milliseconds each. That makes spill-to-disk unsafe there without an asynchronous loader.
* I could not write REPORT.md: the harness refused report files from subagents. Leftover files from an earlier session (data/big.dat, data/small.dat, data/rec_*.dat, bin/, out/, scripts/, src/, about 4.4 GiB) remain in $SCRATCH/spill/io/ and were not touched. Swap, zswap, zram, page-cluster, the loop devices and the test cgroups were restored or removed.

## Recommendations

* Local NVMe (expected about 45 us per miss): spilling to disk is fine. Use synchronous buffered pread with POSIX_FADV_RANDOM, O_TMPFILE, no fsync, 4 KiB-aligned record blocks, and a writer on a helper thread. 100 misses/s costs about 0.5% of scheduler 0 (estimate).
* SATA SSD (expected about 77 us per miss): same as NVMe.
* Cloud io2/io2a (under 500 us average): spill only with an asynchronous loader (helper thread, then resume via promise), or accept 0.5 ms stalls only if misses are rare. Account for the IOPS cost.
* Cloud gp3/gp2 and other network disks ('single-digit ms', 3,000 IOPS baseline): use the disk only as a backstop. Never read synchronously on scheduler 0. Rely on the page cache holding the small file, or use an in-RAM compressed store or zswap.
* HDD 7200 rpm (about 12 ms per miss, estimate; 168 IOPS at QD16): do not use the spill file for synchronous reads. Keep compact or compressed records in RAM (or zram/zswap), with the disk only as an asynchronous, rarely read backstop.
* tmpfs: do not use it for the spill file; it is RAM (Shmem), and fallocate zero-fills memory.
* File setup: open(dir, O_TMPFILE|O_RDWR|O_CLOEXEC|O_NOATIME, 0600) on local ext4 or XFS, one file per TDLib instance, closed on instance restart so nothing needs cleanup after a crash. posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM). Buffered pread for reads. Never mmap the file with default advice (12.7x read amplification), and do not use O_DIRECT reads, which would need a heap cache.
* Writes: append in 64 KiB-1 MiB batches from a non-TDLib thread; optionally call sync_file_range(SYNC_FILE_RANGE_WRITE) after each batch to bound dirty pages; optionally fallocate in 64 MiB steps to rule out ENOSPC. No per-record fsync (6x on ext4, 38x on btrfs).
* Durability: none is needed for correctness. If 'freed only after the write succeeded' must cover device errors, run one fdatasync per ≥1 MiB batch on a helper thread (measured 1.00-1.02x write amplification on ext4/XFS, about 1.5-1.9 ms each), add a CRC per record or block, then free the nodes.
* Layout: pack records so none straddles a 4 KiB block, giving 1 I/O per miss instead of about 1.1. If blocks are compressed, compress per 4 KiB output block so a miss reads and decompresses one block. Reclaim garbage with FALLOC_FL_PUNCH_HOLE on fully dead blocks, or compact by copying live records into a new O_TMPFILE (COLLAPSE_RANGE is missing on btrfs and tmpfs).
* Leave system tuning alone. Mount options, journaling mode, vm.dirty_*, THP and global blockdev --setra are irrelevant for this write rate; use per-file FADV_RANDOM instead of global readahead changes. Avoid btrfs for anything synced; chattr +C does not help appends.
* Do not detect the disk type from /sys/block/*/queue/rotational: this VM reports 1 at 28-80 us. Time a few O_DIRECT 4 KiB reads at startup or use a config flag.
* Export the spill file size and miss rate as metrics: O_TMPFILE space is invisible to du. Evaluate memory savings as heap + RSS + cgroup file cache, because the spill file's page cache is charged to the container.
* Before building the format, run the zero-code OS experiment on one production host:
1. Enable zram swap (or zswap plus a small swap device).
2. Push the server's heap out with process_madvise(MADV_PAGEOUT) from outside, or with cgroup v2 memory.reclaim.
3. Watch RSS regrowth and major faults (/proc/<pid>/stat field 12). The refaulted fraction measures how much of the 1,445 MiB heap is page-cold.
Expect a small FileNode share because of glibc interleaving across all bots on scheduler 0. Never issue MADV_PAGEOUT from scheduler 0: it compresses synchronously, about 6.4 us per page.
* A dedicated arena with MADV_PAGEOUT is only worth it if FileNodes are already serialized into compact records. At that point the main saving comes from the compact format, and zram/zswap adds about 1.7-1.8x (synthetic data) at about 5 us per refault, without a disk format.
