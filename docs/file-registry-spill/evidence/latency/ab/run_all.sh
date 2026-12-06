#!/bin/sh
for c in nvme_r1000 nvme_r100 net1ms_r100 net1ms_r10 net2ms_r20 hdd10ms_r1 sticker_nvme_b400_r1; do
  python3 /home/user/telegram-bot-api/test/verify/latency_ab.py --build=$SCRATCH/build-pr3 --config=base=$SCRATCH/spill/latency/wrappers/base --config=$c=$SCRATCH/spill/latency/wrappers/$c --rounds=6 --duration-seconds=6 --json=$SCRATCH/spill/latency/ab/$c.json > $SCRATCH/spill/latency/ab/$c.txt 2>&1
  echo "done $c"
done
