## Table A: registry after Stage 3 alone (reference workload, glibc, used-heap delta; baseline 606.2 MiB)

| store / codec | record payload B (95%) | store B/rec (95%) | 80%: registry / saving | 90%: registry / saving | 95%: registry / saving | RSS change at runtime (95%) |
|---|---:|---:|---|---|---|---:|
| one malloc per record, TL of the node (prototype store_node), measured per node | 196.5 | 210.3 | 388.4 / -217.8 (35.9%) | 361.2 / -245.0 (40.4%) | 347.6 / -258.7 (42.7%) | +0.0 MiB |
| one malloc, varints and flags only, measured per node | 102.6 | 116.5 | 338.4 / -267.9 (44.2%) | 304.9 / -301.4 (49.7%) | 288.1 / -318.1 (52.5%) | +0.0 MiB |
| one malloc, C1-style standalone C2+ record, literal remote_name (spec v1), measured | 90.1 | 105.3 | 332.3 / -273.9 (45.2%) | 298.1 / -308.2 (50.8%) | 281.0 / -325.3 (53.7%) | +0.0 MiB |
| one malloc, standalone record with canonical remote_name, measured | 68.8 | 87.4 | 322.8 / -283.5 (46.8%) | 287.3 / -318.9 (52.6%) | 269.6 / -336.6 (55.5%) | +0.0 MiB |
| one malloc, constant 155 B | 155.0 | 176.0 | 370.1 / -236.1 (39.0%) | 340.6 / -265.7 (43.8%) | 325.8 / -280.4 (46.3%) | +0.0 MiB |
| one malloc, constant 95 B | 95.0 | 112.0 | 335.9 / -270.3 (44.6%) | 302.1 / -304.1 (50.2%) | 285.2 / -321.0 (52.9%) | +0.0 MiB |
| one malloc, constant 80 B | 80.0 | 96.0 | 327.4 / -278.9 (46.0%) | 292.5 / -313.7 (51.7%) | 275.1 / -331.1 (54.6%) | +0.0 MiB |
| one malloc, constant 56 B | 56.0 | 64.0 | 310.3 / -296.0 (48.8%) | 273.3 / -333.0 (54.9%) | 254.8 / -351.4 (58.0%) | +0.0 MiB |
| one malloc, constant 43 B | 43.0 | 64.0 | 310.3 / -296.0 (48.8%) | 273.3 / -333.0 (54.9%) | 254.8 / -351.4 (58.0%) | +0.0 MiB |
| 4 KiB blocks, C2+ spec v1 (chains, literal remote_name), measured per node | 64.2 | 68.2 | 314.0 / -292.2 (48.2%) | 276.4 / -329.9 (54.4%) | 257.5 / -348.8 (57.5%) | +42.6 MiB |
| 4 KiB blocks, C2+ with canonical remote_name, measured | 42.9 | 46.0 | 302.1 / -304.1 (50.2%) | 263.0 / -343.2 (56.6%) | 243.4 / -362.9 (59.9%) | +28.7 MiB |
| 4 KiB blocks, standalone records (no chains), measured | 90.1 | 94.8 | 326.8 / -279.5 (46.1%) | 291.8 / -314.4 (51.9%) | 274.3 / -331.9 (54.8%) | +59.6 MiB |
| 4 KiB blocks, TL record, measured | 196.5 | 208.4 | 386.8 / -219.5 (36.2%) | 359.2 / -247.0 (40.7%) | 346.4 / -259.8 (42.9%) | +130.7 MiB |
| 4 KiB blocks, constant 35 B | 35.0 | 38.0 | 296.4 / -309.8 (51.1%) | 257.7 / -348.6 (57.5%) | 238.3 / -367.9 (60.7%) | +23.5 MiB |
| 4 KiB blocks, constant 43 B | 43.0 | 45.9 | 300.7 / -305.6 (50.4%) | 262.4 / -343.8 (56.7%) | 243.3 / -362.9 (59.9%) | +28.6 MiB |
| 4 KiB blocks, constant 49 B | 49.0 | 52.6 | 304.0 / -302.2 (49.8%) | 266.2 / -340.0 (56.1%) | 247.6 / -358.6 (59.2%) | +32.7 MiB |

## Table B: with Stage 1a (inline 8-B FileIdInfo) emulated before Stage 3

| store / codec | 80% | 90% | 95% |
|---|---|---|---|
| 1a + malloc tl | 366.5 / -239.8 (39.5%) | 339.3 / -267.0 (44.0%) | 325.6 / -280.6 (46.3%) |
| 1a + malloc c1lit | 310.4 / -295.9 (48.8%) | 276.2 / -330.1 (54.4%) | 259.1 / -347.2 (57.3%) |
| 1a + block c2p | 292.1 / -314.1 (51.8%) | 254.4 / -351.8 (58.0%) | 235.5 / -370.7 (61.1%) |

## Table C: production scaling (800 MiB reported; 193.8 MiB unexplained), registry after Stage 3 alone, MiB (saving)

| variant, cold share | (ii) more nodes, x1.320 | (iii) +193.8 MiB untouched | (i-a) +193.8 in node-owned slack, freed | (i-b) +193.8 in literal strings, carried in records (payload 0.9 of chunk, est.) |
|---|---|---|---|---|
| block c2p, 0.80 | 414 (-386, 48%) | 508 (-292, 37%) | 353 (-447, 56%) | 492 (-308, 38%) |
| block c2p, 0.90 | 365 (-435, 54%) | 470 (-330, 41%) | 296 (-504, 63%) | 453 (-347, 43%) |
| block c2p, 0.95 | 340 (-460, 58%) | 451 (-349, 44%) | 267 (-533, 67%) | 433 (-367, 46%) |
| block c2pcanon, 0.80 | 399 (-401, 50%) | 496 (-304, 38%) | 341 (-459, 57%) | 480 (-320, 40%) |
| block c2pcanon, 0.90 | 347 (-453, 57%) | 457 (-343, 43%) | 282 (-518, 65%) | 439 (-361, 45%) |
| block c2pcanon, 0.95 | 321 (-479, 60%) | 437 (-363, 45%) | 253 (-547, 68%) | 419 (-381, 48%) |
| malloc c1lit, 0.80 | 439 (-361, 45%) | 526 (-274, 34%) | 371 (-429, 54%) | 511 (-289, 36%) |
| malloc c1lit, 0.90 | 393 (-407, 51%) | 492 (-308, 39%) | 317 (-483, 60%) | 474 (-326, 41%) |
| malloc c1lit, 0.95 | 371 (-429, 54%) | 475 (-325, 41%) | 291 (-509, 64%) | 456 (-344, 43%) |
| malloc tl, 0.80 | 513 (-287, 36%) | 582 (-218, 27%) | 427 (-373, 47%) | 567 (-233, 29%) |
| malloc tl, 0.90 | 477 (-323, 40%) | 555 (-245, 31%) | 381 (-419, 52%) | 538 (-262, 33%) |
| malloc tl, 0.95 | 459 (-341, 43%) | 541 (-259, 32%) | 357 (-443, 55%) | 523 (-277, 35%) |

## Table D: RSS realisation (glibc unless noted; 95% cold)

| scenario | store / codec | registry MiB | RSS MiB (baseline built: 613.5 glibc, 605.9 jemalloc) |
|---|---|---:|---:|
| spill at runtime, existing heap | block_c2p | 257.5 | +42.6 vs before; trim 0 ms returns 0.0 |
| spill at runtime, existing heap | malloc_c1lit | 281.0 | +0.0 vs before; trim 330 ms returns 0.5 |
| spill at runtime, existing heap | malloc_tl | 347.6 | +0.0 vs before; trim 440 ms returns 0.5 |
| after restart: spill while the registry grows (hot = newest 0.05) | progressive_block_c2p_0.05 | 258.3 | 267.4 |
| after restart: spill while the registry grows (hot = newest 0.05) | progressive_malloc_c1lit_0.05 | 281.8 | 290.6 |
| after restart: spill while the registry grows (hot = newest 0.05) | progressive_malloc_tl_0.05 | 349.5 | 358.1 |
| after restart: spill while the registry grows (hot = newest 0.05) | progressive_block_c2pcanon_0.05 | 244.2 | 253.4 |
| after restart: spill while the registry grows (hot = newest 0.10) | progressive_block_c2p_0.10 | 276.7 | 285.7 |
| after restart: spill while the registry grows (hot = newest 0.10) | progressive_malloc_c1lit_0.10 | 298.9 | 307.7 |
| after restart: spill while the registry grows (hot = newest 0.20) | progressive_block_c2p_0.20 | 313.6 | 322.1 |
| after restart: spill while the registry grows (hot = newest 0.20) | progressive_malloc_c1lit_0.20 | 333.1 | 341.7 |
| after restart: spill while the registry grows (hot = newest 0.05) + noise | progressive_noise_block_c2p_0.05 | 311.1 | 320.0 |
| after restart: spill while the registry grows (hot = newest 0.05) + noise | progressive_noise_malloc_c1lit_0.05 | 335.0 | 343.8 |
