#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# test_multi_tenant.py - Automated multi-tenant vGSP isolation, scaling,
# fault-containment, zero-scrub, and throughput regression test harness.
#
# Supports both GB10 (aarch64) and Turing (x86_64) hosts running vgsp.ko.

import argparse
import concurrent.futures
import glob
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import uuid


SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_DIR = os.path.dirname(SCRIPT_DIR)
PROBE_SRC = os.path.join(SCRIPT_DIR, "mt_cuda_probe.c")


def log(msg):
    ts = time.strftime("%H:%M:%S")
    print(f"[mt-test {ts}] {msg}", flush=True)


def run_cmd(cmd, check=True, timeout=60, capture=True):
    return subprocess.run(
        cmd,
        check=check,
        timeout=timeout,
        text=True,
        stdout=subprocess.PIPE if capture else None,
        stderr=subprocess.PIPE if capture else None,
    )


def detect_arch():
    m = os.uname().machine
    if m == "aarch64":
        return "gb10"
    return "turing"


def find_mdev_parent(pci_addr):
    base = f"/sys/bus/pci/devices/{pci_addr}/mdev_supported_types"
    if not os.path.isdir(base):
        raise RuntimeError(f"mdev_supported_types not found under {base} (is vgsp.ko loaded?)")
    return base


def read_int(path):
    with open(path, "r") as f:
        return int(f.read().strip())


def list_mdev_types(parent_dir):
    out = {}
    for d in sorted(glob.glob(os.path.join(parent_dir, "*"))):
        name = os.path.basename(d)
        avail_p = os.path.join(d, "available_instances")
        if os.path.isfile(avail_p):
            out[name] = {
                "dir": d,
                "available": read_int(avail_p),
            }
    return out


def create_mdev(type_dir, mdev_uuid):
    with open(os.path.join(type_dir, "create"), "w") as f:
        f.write(mdev_uuid)


def remove_mdev(mdev_uuid):
    p = f"/sys/bus/mdev/devices/{mdev_uuid}/remove"
    if os.path.exists(p):
        with open(p, "w") as f:
            f.write("1")


def test_sysfs_budget_and_scaling(arch, pci_addr):
    """Verify global VRAM budget enforcement, mixed-type accounting, and max instances."""
    log(f"=== Test 1: Sysfs Global VRAM Budget & Max-Instance Scaling ({arch}) ===")
    parent = find_mdev_parent(pci_addr)
    types = list_mdev_types(parent)
    log(f"Initial mdev types: { {k: v['available'] for k, v in types.items()} }")

    def find_type(suffix):
        for k, v in types.items():
            if k.endswith(suffix):
                return k, v["dir"]
        return None, None

    created = []
    results = {"passed": True, "checks": []}

    def record(name, ok, detail=""):
        results["checks"].append({"name": name, "ok": ok, "detail": detail})
        if not ok:
            results["passed"] = False
        log(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f" ({detail})" if detail else ""))

    try:
        if arch == "gb10":
            small_k, small_d = find_type("gb10-4g")
            med_k, med_d = find_type("gb10-16g")
            full_k, full_d = find_type("gb10-128g")
            expected_small_cap = 16
        else:
            small_k, small_d = find_type("turing-1g")
            med_k, med_d = find_type("turing-2g")
            full_k, full_d = find_type("turing-4g")
            expected_small_cap = 6

        assert small_d and med_d and full_d, f"Missing expected mdev types in {list(types.keys())}"

        # 1a. Create full-size mdev and verify remaining budget drops across ALL types
        u_full = str(uuid.uuid4())
        create_mdev(full_d, u_full)
        created.append(u_full)
        after_full = list_mdev_types(parent)
        if arch == "gb10":
            # 128g consumes full 114688 MiB budget -> every type must drop to 0
            ok_drop = (after_full[small_k]["available"] == 0 and after_full[med_k]["available"] == 0)
            record("full-budget mdev zeroes sibling available_instances", ok_drop,
                   f"4g={after_full[small_k]['available']} 16g={after_full[med_k]['available']}")
            # Overcommit attempt must be rejected
            u_over = str(uuid.uuid4())
            rejected = False
            try:
                create_mdev(small_d, u_over)
                created.append(u_over)
            except OSError:
                rejected = True
            record("overcommit mdev create rejected by kernel", rejected)
        else:
            # Turing 4g leaves 2048 MiB out of 6144 MiB -> turing-2g=1, turing-1g=2, turing-4g=0
            ok_drop = (
                after_full[full_k]["available"] == 0
                and after_full[med_k]["available"] == 1
                and after_full[small_k]["available"] == 2
            )
            record("4g mdev leaves exact 2 GiB remaining budget across mixed types", ok_drop,
                   f"4g={after_full[full_k]['available']} 2g={after_full[med_k]['available']} 1g={after_full[small_k]['available']}")
            u_m = str(uuid.uuid4())
            create_mdev(med_d, u_m)
            created.append(u_m)
            after_6g = list_mdev_types(parent)
            record("4g+2g exhausts 6 GiB budget (available=0 across all types)",
                   after_6g[small_k]["available"] == 0 and after_6g[med_k]["available"] == 0,
                   f"1g={after_6g[small_k]['available']} 2g={after_6g[med_k]['available']}")
            u_over = str(uuid.uuid4())
            rejected = False
            try:
                create_mdev(small_d, u_over)
                created.append(u_over)
            except OSError:
                rejected = True
            record("overcommit mdev create rejected by kernel", rejected)

        # Clean up mixed mdevs and verify full restoration
        while created:
            remove_mdev(created.pop())
        time.sleep(0.3)
        restored = list_mdev_types(parent)
        record("available_instances restored after mdev removal",
               restored[small_k]["available"] == expected_small_cap,
               f"{small_k}={restored[small_k]['available']} (expected {expected_small_cap})")

        # 1b. Max-instance scaling burst (create all expected_small_cap instances)
        for _ in range(expected_small_cap):
            u = str(uuid.uuid4())
            create_mdev(small_d, u)
            created.append(u)
        at_cap = list_mdev_types(parent)
        record(f"created {expected_small_cap} concurrent {small_k} mdevs",
               len(created) == expected_small_cap and at_cap[small_k]["available"] == 0,
               f"available={at_cap[small_k]['available']}")
        # N+1 must fail
        u_extra = str(uuid.uuid4())
        rejected_extra = False
        try:
            create_mdev(small_d, u_extra)
            created.append(u_extra)
        except OSError:
            rejected_extra = True
        record(f"{expected_small_cap + 1}th {small_k} mdev rejected", rejected_extra)
    finally:
        while created:
            try:
                remove_mdev(created.pop())
            except Exception as e:
                log(f"  warn removing mdev: {e}")
        time.sleep(0.5)

    return results


class GuestVM:
    def __init__(self, idx, arch, pci_addr, mdev_type_suffix, base_disk,
                 work_dir, ram_mb, vcpus, ssh_port, efi_vars_src=None):
        self.idx = idx
        self.arch = arch
        self.pci_addr = pci_addr
        self.mdev_type_suffix = mdev_type_suffix
        self.base_disk = base_disk
        self.work_dir = work_dir
        self.ram_mb = ram_mb
        self.vcpus = vcpus
        self.ssh_port = ssh_port
        self.efi_vars_src = efi_vars_src
        self.mdev_uuid = str(uuid.uuid4())
        self.overlay_disk = os.path.join(work_dir, f"vm{idx}.qcow2")
        self.efi_vars = os.path.join(work_dir, f"vm{idx}-efi.fd")
        self.serial_log = os.path.join(work_dir, f"vm{idx}-serial.log")
        self.qemu_log = os.path.join(work_dir, f"vm{idx}-qemu.log")
        self.qga_sock = os.path.join(work_dir, f"vm{idx}-qga.sock")
        self.qmp_sock = os.path.join(work_dir, f"vm{idx}-qmp.sock")
        self.ram_file = f"/dev/shm/vgpu-mt-ram-{idx}"
        self.proc = None

    def start(self):
        parent = find_mdev_parent(self.pci_addr)
        types = list_mdev_types(parent)
        type_dir = None
        for k, v in types.items():
            if k.endswith(self.mdev_type_suffix):
                type_dir = v["dir"]
                break
        if not type_dir:
            raise RuntimeError(f"mdev type *{self.mdev_type_suffix} not found")

        create_mdev(type_dir, self.mdev_uuid)
        run_cmd(["qemu-img", "create", "-f", "qcow2", "-b", self.base_disk, "-F", "qcow2", self.overlay_disk])

        if self.arch == "gb10":
            shutil.copyfile(self.efi_vars_src, self.efi_vars)
            cmd = [
                "qemu-system-aarch64",
                "-machine", "virt,gic-version=3,accel=kvm",
                "-cpu", "host",
                "-smp", str(self.vcpus),
                "-m", f"{self.ram_mb}M",
                "-display", "none", "-vga", "none",
                "-drive", "if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd",
                "-drive", f"if=pflash,format=raw,file={self.efi_vars}",
                "-drive", f"if=virtio,file={self.overlay_disk},format=qcow2",
                "-device", "virtio-iommu-pci",
                "-device", f"vfio-pci,sysfsdev=/sys/bus/mdev/devices/{self.mdev_uuid},display=off",
                "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{self.ssh_port}-:22",
                "-device", "virtio-net-pci,netdev=net0",
                "-serial", f"file:{self.serial_log}",
            ]
        else:
            if os.path.exists(self.ram_file):
                os.unlink(self.ram_file)
            cmd = [
                "/bin/qemu-system-x86_64",
                "-no-hpet",
                "-qmp", f"unix:{self.qmp_sock},server,nowait",
                "-chardev", f"socket,path={self.qga_sock},server=on,wait=off,id=qga0",
                "-device", "virtio-serial-pci",
                "-device", "virtserialport,chardev=qga0,name=org.qemu.guest_agent.0",
                "-serial", f"file:{self.serial_log}",
                "-display", "none",
                "-device", "virtio-vga",
                "-object", f"memory-backend-file,id=pc.ram,size={self.ram_mb}M,mem-path={self.ram_file},share=yes,prealloc=on",
                "-uuid", self.mdev_uuid,
                "-machine", "pc-q35-4.2,accel=kvm,usb=off,vmport=off,dump-guest-core=off,memory-backend=pc.ram",
                "-cpu", "host,kvm=on,hv-vapic,hv_time,hv-spinlocks=0x1fff,hv-vendor-id=null",
                "-rtc", "clock=host,base=localtime",
                "-m", str(self.ram_mb),
                "-smp", f"cores={self.vcpus},threads=1,sockets=1",
                "-hda", self.overlay_disk,
                "--enable-kvm",
                "-device", "pcie-root-port,id=rp0,chassis=1,slot=30,bus=pcie.0",
                "-device", f"vfio-pci,id=hostdev0,bus=rp0,sysfsdev=/sys/bus/mdev/devices/{self.mdev_uuid},display=off",
                "-device", "virtio-net-pci,netdev=net0",
                "-netdev", f"user,id=net0,hostfwd=tcp:127.0.0.1:{self.ssh_port}-:22",
            ]

        qlog = open(self.qemu_log, "w")
        self.proc = subprocess.Popen(cmd, stdout=qlog, stderr=subprocess.STDOUT)
        log(f"  VM{self.idx} launched pid={self.proc.pid} mdev={self.mdev_uuid} ssh=127.0.0.1:{self.ssh_port}")

    def register_turing_guest_ram(self):
        if self.arch != "turing":
            return
        ram_bytes = self.ram_mb * 1024 * 1024
        low_sz = min(ram_bytes, 2 * 1024 * 1024 * 1024)
        high_sz = max(0, ram_bytes - low_sz)
        p = "/sys/kernel/debug/vgsp/gsp-phys-guest-ram"
        if not os.path.exists(p):
            return
        with open(p, "w") as f:
            f.write(f"{self.mdev_uuid} {self.ram_file} 0x0 0x0 {hex(low_sz)}\n")
        if high_sz > 0:
            with open(p, "w") as f:
                f.write(f"{self.mdev_uuid} {self.ram_file} 0x100000000 {hex(low_sz)} {hex(high_sz)}\n")

    def ssh(self, cmd, timeout=60, check=True):
        full = [
            "sshpass", "-p", "ubuntu",
            "ssh", "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null",
            "-o", "ConnectTimeout=5",
            "-o", "LogLevel=ERROR",
            "-p", str(self.ssh_port),
            "ubuntu@127.0.0.1",
            cmd,
        ]
        return run_cmd(full, check=check, timeout=timeout)

    def scp_to(self, local_path, remote_path, timeout=60):
        full = [
            "sshpass", "-p", "ubuntu",
            "scp", "-o", "StrictHostKeyChecking=no",
            "-o", "UserKnownHostsFile=/dev/null",
            "-o", "ConnectTimeout=10",
            "-o", "LogLevel=ERROR",
            "-P", str(self.ssh_port),
            local_path,
            f"ubuntu@127.0.0.1:{remote_path}",
        ]
        return run_cmd(full, check=True, timeout=timeout)

    def wait_ready(self, timeout_s=150):
        t0 = time.time()
        while time.time() - t0 < timeout_s:
            if self.proc and self.proc.poll() is not None:
                raise RuntimeError(f"VM{self.idx} QEMU exited early rc={self.proc.returncode}")
            try:
                r = self.ssh("nvidia-smi --query-gpu=name --format=csv,noheader", timeout=15, check=False)
                if r.returncode == 0 and r.stdout.strip():
                    gpu = r.stdout.strip().splitlines()[0]
                    log(f"  VM{self.idx} ready in {time.time() - t0:.1f}s (GPU: {gpu})")
                    self.register_turing_guest_ram()
                    return gpu
            except subprocess.TimeoutExpired:
                pass
            time.sleep(2)
        raise TimeoutError(f"VM{self.idx} did not become ready within {timeout_s}s")

    def deploy_probe(self):
        self.scp_to(PROBE_SRC, "/tmp/mt_cuda_probe.c")
        self.ssh("gcc -O2 -Wall -Wextra -o /tmp/mt_cuda_probe /tmp/mt_cuda_probe.c -ldl", timeout=30)

    def stop(self):
        if self.proc and self.proc.poll() is None:
            try:
                self.ssh("sudo sync", timeout=5, check=False)
            except Exception:
                pass
            self.proc.terminate()
            try:
                self.proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=5)
        try:
            remove_mdev(self.mdev_uuid)
        except Exception as e:
            log(f"  warn removing VM{self.idx} mdev {self.mdev_uuid}: {e}")
        for p in (self.overlay_disk, self.efi_vars, self.ram_file, self.qga_sock, self.qmp_sock):
            if p and os.path.exists(p):
                try:
                    os.unlink(p)
                except OSError:
                    pass


def parse_kv(line):
    out = {}
    for tok in line.strip().split():
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
    return out


def jains_fairness(vals):
    if not vals:
        return 0.0
    s = sum(vals)
    sq = sum(v * v for v in vals)
    if sq == 0:
        return 0.0
    return (s * s) / (len(vals) * sq)


def run_live_suite(args, arch, pci_addr):
    work_dir = tempfile.mkdtemp(prefix="vgsp-mt-")
    log(f"Working directory: {work_dir}")
    summary = {"arch": arch, "passed": True, "tests": {}}

    turing_armed = False

    def ensure_turing_armed():
        nonlocal turing_armed
        if arch != "turing" or turing_armed:
            return
        p = "/sys/kernel/debug/vgsp/gsp-phys-rm-call"
        if os.path.exists(p):
            log("  Arming Turing physical RM-call ladder (5 -> 3 -> 4)...")
            for step in ("5", "3", "4"):
                try:
                    with open(p, "w") as f:
                        f.write(step + "\n")
                except OSError as e:
                    log(f"  warn rm-call step {step}: {e}")
                time.sleep(3)
        turing_armed = True

    def boot_n_vms(n, start_idx=0):
        vms = []
        try:
            for i in range(n):
                idx = start_idx + i
                vm = GuestVM(
                    idx=idx,
                    arch=arch,
                    pci_addr=pci_addr,
                    mdev_type_suffix=args.mdev_type,
                    base_disk=args.base_disk,
                    work_dir=work_dir,
                    ram_mb=args.ram_mb,
                    vcpus=args.vcpus,
                    ssh_port=args.base_ssh_port + idx,
                    efi_vars_src=args.efi_vars,
                )
                vm.start()
                vms.append(vm)
                time.sleep(1.5)
            with concurrent.futures.ThreadPoolExecutor(max_workers=n) as ex:
                futs = [ex.submit(vm.wait_ready, args.boot_timeout) for vm in vms]
                for f in futs:
                    f.result()
                ensure_turing_armed()
                futs = [ex.submit(vm.deploy_probe) for vm in vms]
                for f in futs:
                    f.result()
            return vms
        except Exception:
            stop_vms(vms)
            raise

    def stop_vms(vms):
        nonlocal turing_armed
        for vm in vms:
            vm.stop()
        turing_armed = False
        time.sleep(1.0)

    baseline_gflops = 0.0
    baseline_d2d = 0.0

    try:
        # ------------------------------------------------------------
        # Test 2: Single-VM Baseline Performance + Post-Teardown Zero-Scrub
        # ------------------------------------------------------------
        log("=== Test 2: Single-VM Baseline + Post-Teardown Zero-Scrub ===")
        vms = boot_n_vms(1, start_idx=0)
        try:
            r = vms[0].ssh(f"/tmp/mt_cuda_probe bench --mb {args.bench_mb} --iters {args.bench_iters}", timeout=180)
            line = [l for l in r.stdout.splitlines() if l.startswith("PASS bench")][0]
            kv = parse_kv(line)
            baseline_gflops = float(kv["gflops"])
            baseline_d2d = float(kv["d2d_gbps"])
            log(f"  [PASS] 1-VM baseline: {baseline_gflops:.1f} GFLOP/s, D2D {baseline_d2d:.2f} GB/s")
            summary["tests"]["baseline_1vm"] = {
                "passed": True,
                "gflops": baseline_gflops,
                "d2d_gbps": baseline_d2d,
                "h2d_gbps": float(kv["h2d_gbps"]),
                "d2h_gbps": float(kv["d2h_gbps"]),
            }

            # Write secret pattern across VRAM before tearing down Tenant A
            magic = "0xdeadbeefcafe4242"
            r = vms[0].ssh(f"/tmp/mt_cuda_probe scrub-write --mb {args.canary_mb} --magic {magic}", timeout=120)
            ok_w = "PASS scrub-write" in r.stdout
            log(f"  [{'PASS' if ok_w else 'FAIL'}] Tenant A scrub-write: {r.stdout.strip()}")
        finally:
            stop_vms(vms)

        # Boot brand-new Tenant B on a fresh mdev and scan newly allocated VRAM
        vms_b = boot_n_vms(1, start_idx=10)
        try:
            r = vms_b[0].ssh(f"/tmp/mt_cuda_probe scrub-scan --mb {args.canary_mb} --magic 0xdeadbeefcafe4242", timeout=120)
            ok_s = "PASS scrub-scan" in r.stdout and "leaked_words=0" in r.stdout
            log(f"  [{'PASS' if ok_s else 'FAIL'}] Tenant B post-teardown zero-scrub scan: {r.stdout.strip()}")
            summary["tests"]["zero_scrub"] = {"passed": ok_s, "output": r.stdout.strip()}
            if not ok_s:
                summary["passed"] = False
        finally:
            stop_vms(vms_b)

        # ------------------------------------------------------------
        # Test 3: Multi-VM Scaling, Cross-Tenant Canary Isolation, Fault Containment & Perf
        # ------------------------------------------------------------
        for n_vms in [int(x) for x in args.vm_counts.split(",") if x.strip()]:
            log(f"=== Test 3 ({n_vms} VMs): Concurrent Isolation, Fault Containment & Scaling ===")
            vms = boot_n_vms(n_vms, start_idx=20 + n_vms * 10)
            try:
                # 3a. Concurrent VRAM Canary Isolation across all N VMs simultaneously
                def run_canary(vm):
                    return vm.ssh(
                        f"/tmp/mt_cuda_probe canary --tenant-id {vm.idx + 1} "
                        f"--mb {args.canary_mb} --iters {args.canary_iters} --sleep-ms 25",
                        timeout=240,
                    )

                with concurrent.futures.ThreadPoolExecutor(max_workers=n_vms) as ex:
                    outs = list(ex.map(run_canary, vms))
                canary_ok = all("PASS canary" in o.stdout and "mismatches=0" in o.stdout for o in outs)
                for vm, o in zip(vms, outs):
                    log(f"  VM{vm.idx} canary: {o.stdout.strip()}")
                summary["tests"][f"canary_{n_vms}vm"] = {"passed": canary_ok}
                if not canary_ok:
                    summary["passed"] = False

                # 3b. Concurrent Throughput & Fairness across all N VMs
                def run_bench(vm):
                    return vm.ssh(
                        f"/tmp/mt_cuda_probe bench --mb {args.bench_mb} --iters {args.bench_iters}",
                        timeout=240,
                    )

                with concurrent.futures.ThreadPoolExecutor(max_workers=n_vms) as ex:
                    bouts = list(ex.map(run_bench, vms))
                gflops_list = []
                d2d_list = []
                for vm, o in zip(vms, bouts):
                    line = [l for l in o.stdout.splitlines() if l.startswith("PASS bench")][0]
                    kv = parse_kv(line)
                    gflops_list.append(float(kv["gflops"]))
                    d2d_list.append(float(kv["d2d_gbps"]))
                    log(f"  VM{vm.idx} bench: {kv['gflops']} GFLOP/s, D2D {kv['d2d_gbps']} GB/s")
                agg_gflops = sum(gflops_list)
                agg_d2d = sum(d2d_list)
                fair = jains_fairness(gflops_list)
                # Fairness >= 0.70 ensures no tenant is starved; aggregate >= 75% of 1-VM baseline
                perf_ok = (fair >= 0.70) and (baseline_gflops == 0 or agg_gflops >= 0.75 * baseline_gflops)
                log(f"  [{'PASS' if perf_ok else 'FAIL'}] {n_vms}-VM aggregate: {agg_gflops:.1f} GFLOP/s "
                    f"({(100.0 * agg_gflops / baseline_gflops) if baseline_gflops else 0:.1f}% of 1-VM), "
                    f"agg D2D {agg_d2d:.2f} GB/s, Jain fairness={fair:.3f}")
                summary["tests"][f"scaling_{n_vms}vm"] = {
                    "passed": perf_ok,
                    "per_vm_gflops": gflops_list,
                    "agg_gflops": agg_gflops,
                    "agg_d2d_gbps": agg_d2d,
                    "fairness": fair,
                }
                if not perf_ok:
                    summary["passed"] = False

                # 3c. Noisy-Neighbor / Quota & Fault Containment (only on first multi-VM step)
                if n_vms >= 2 and "fault_containment" not in summary["tests"]:
                    fault_flags = "--streams 32" + (" --illegal-addr" if args.test_illegal_va else "")
                    log(f"  Running Noisy-Neighbor / Containment (VM0 {fault_flags} while VM1 runs canary)...")
                    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as ex:
                        f_victim = ex.submit(
                            vms[1].ssh,
                            f"/tmp/mt_cuda_probe canary --tenant-id 999 --mb {args.canary_mb} --iters 15 --sleep-ms 20",
                            240,
                        )
                        time.sleep(0.2)
                        f_fault = ex.submit(
                            vms[0].ssh,
                            f"timeout -k 3 25 /tmp/mt_cuda_probe fault-inject {fault_flags}; echo FAULT_EXIT=$?",
                            45,
                            False,
                        )
                        out_fault = f_fault.result()
                        out_victim = f_victim.result()

                    # Verify noisy tenant runs cleanly afterward too
                    out_recover = vms[0].ssh(
                        f"/tmp/mt_cuda_probe canary --tenant-id 777 --mb 32 --iters 3",
                        timeout=120,
                        check=False,
                    )
                    victim_ok = ("PASS canary" in out_victim.stdout and "mismatches=0" in out_victim.stdout)
                    recover_ok = (out_recover.returncode == 0 and "PASS canary" in out_recover.stdout)
                    fc_ok = victim_ok and recover_ok
                    log(f"  Noisy neighbor: {out_fault.stdout.strip()}")
                    log(f"  [{'PASS' if victim_ok else 'FAIL'}] Sibling victim VM1: {out_victim.stdout.strip()}")
                    log(f"  [{'PASS' if recover_ok else 'FAIL'}] Tenant VM0 post-stress canary: {out_recover.stdout.strip()}")
                    summary["tests"]["fault_containment"] = {
                        "passed": fc_ok,
                        "victim_ok": victim_ok,
                        "recover_ok": recover_ok,
                    }
                    if not fc_ok:
                        summary["passed"] = False
            finally:
                stop_vms(vms)
    finally:
        shutil.rmtree(work_dir, ignore_errors=True)

    return summary


def main():
    p = argparse.ArgumentParser(description="Open-IOV Multi-Tenant Isolation & Scaling Test Suite")
    p.add_argument("--arch", choices=["auto", "gb10", "turing"], default="auto")
    p.add_argument("--mode", choices=["sysfs", "live", "all"], default="all")
    p.add_argument("--pci", default="")
    p.add_argument("--mdev-type", default="")
    p.add_argument("--base-disk", default="")
    p.add_argument("--efi-vars", default="")
    p.add_argument("--ram-mb", type=int, default=0)
    p.add_argument("--vcpus", type=int, default=4)
    p.add_argument("--vm-counts", default="2,4")
    p.add_argument("--canary-mb", type=int, default=64)
    p.add_argument("--canary-iters", type=int, default=10)
    p.add_argument("--bench-mb", type=int, default=64)
    p.add_argument("--bench-iters", type=int, default=10)
    p.add_argument("--base-ssh-port", type=int, default=2230)
    p.add_argument("--boot-timeout", type=int, default=150)
    p.add_argument("--test-illegal-va", action="store_true",
                   help="Also inject an unmapped GPU VA fault (may require GSP reset on GB10)")
    p.add_argument("--json-out", default="")
    args = p.parse_args()

    arch = detect_arch() if args.arch == "auto" else args.arch
    if not args.pci:
        args.pci = "000f:01:00.0" if arch == "gb10" else "0000:01:00.0"
    if not args.mdev_type:
        args.mdev_type = "gb10-4g" if arch == "gb10" else "turing-1g"
    if not args.base_disk:
        args.base_disk = (
            os.path.expanduser("~/work/vm-gb10/gb10-guest.qcow2")
            if arch == "gb10"
            else "/var/lib/libvirt/images/ubuntu-24.04-cloudimg-fresh.qcow2"
        )
    if not args.efi_vars and arch == "gb10":
        args.efi_vars = os.path.expanduser("~/work/vm-gb10/efi_vars.fd")
    if not args.ram_mb:
        args.ram_mb = 8192 if arch == "gb10" else 4096

    overall = {"arch": arch, "passed": True}
    if args.mode in ("sysfs", "all"):
        r_sysfs = test_sysfs_budget_and_scaling(arch, args.pci)
        overall["sysfs"] = r_sysfs
        if not r_sysfs["passed"]:
            overall["passed"] = False

    if args.mode in ("live", "all"):
        r_live = run_live_suite(args, arch, args.pci)
        overall["live"] = r_live
        if not r_live["passed"]:
            overall["passed"] = False

    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(overall, f, indent=2)

    print("\n=== MULTI-TENANT SUMMARY ===")
    print(json.dumps(overall, indent=2))
    sys.exit(0 if overall["passed"] else 1)


if __name__ == "__main__":
    main()
