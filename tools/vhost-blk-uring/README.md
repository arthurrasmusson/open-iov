# vhost-blk-uring

Zero-coroutine, multi-queue Linux `io_uring` `vhost-user-blk` backend for KVM/QEMU guests.

## Why

QEMU's built-in `virtio-blk-pci` (`aio=io_uring`, single `iothread`) routes every 4 KiB read through QEMU's coroutine block layer, capping random 4 KiB `O_DIRECT` throughput at ~20k–60k IOPS on NVMe drives capable of 220k–380k IOPS. For disk-resident LLM workloads (such as DeepSeek-V4.1-Flash's 190 GiB disk-backed Engram tables issuing ~374k random 4 KiB `io_uring` reads per 8k-token prefill), that overhead dominates prefill TTFT.

`vhost-blk-uring` replaces QEMU's block layer on the data path with one dedicated `pthread` and one dedicated Linux `io_uring` ring (`IORING_SETUP_SINGLE_ISSUER`) per active virtqueue, reading directly (`O_DIRECT` when 4 KiB aligned, buffered fallback for unaligned probes) into shared guest RAM (`memory-backend-file` with `share=on`) with zero coroutines and zero extra copies.

## Build

Zero external library dependencies (uses raw Linux `<linux/io_uring.h>` syscalls):

```bash
make -C tools/vhost-blk-uring
```

## Usage

1. Back guest RAM with 2 MiB THP-enabled shared `tmpfs` (preserves 2 MiB contiguous pages for `vgsp.ko` GMMU `PD0.big` huge-leaf PTEs and RDMA):

```bash
echo always | sudo tee /sys/kernel/mm/transparent_hugepage/shmem_enabled
sudo mkdir -p /mnt/vmram
sudo mount -t tmpfs -o size=120G,huge=always tmpfs /mnt/vmram
```

2. Start `vhost-blk-uring` (pinning to dedicated host cores avoids scheduler contention with guest vCPUs):

```bash
sudo taskset -c 18,19 ./tools/vhost-blk-uring/vhost-blk-uring \
  --socket /tmp/vhost-model.sock \
  --image /path/to/model-disk.raw \
  --queues 8 --poll-us 500
```

3. Attach to QEMU (`-object memory-backend-file,...,share=on,prealloc=on,prealloc-threads=16,align=2M`):

```text
-machine virt,gic-version=3,accel=kvm,memory-backend=mem \
-object memory-backend-file,id=mem,size=117G,mem-path=/mnt/vmram/vgsp-vm.ram,share=on,prealloc=on,prealloc-threads=16,align=2M \
-chardev socket,id=charblk0,path=/tmp/vhost-model.sock \
-device vhost-user-blk-pci,chardev=charblk0,num-queues=8,queue-size=1024
```

## Measured Impact (DGX Spark GB10 KVM Guest)

- Random 4 KiB `io_uring` `O_DIRECT` (`qd=64`): `17k–53k` -> `179k–204k IOPS` (`314–357 us` avg latency vs. `288 us` bare metal)
- Random 4 KiB `io_uring` `O_DIRECT` (`qd=128`): `38k–56k` -> `200k–351k IOPS` (up to 91% of bare-metal NVMe)
- DeepSeek-V4.1-Flash-1017 (`TP=2`) prefill (`8192` / `32768`): `350–512` / `385–422` -> `596–737` / `674–706 tok/s` (~96%–103% of bare metal)
