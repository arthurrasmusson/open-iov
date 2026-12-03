# Guest virtual-display pipeline (GZDoom on X11 on the emulated vGPU)

One mdev, stock guest NVIDIA driver, native OpenGL in the guest executing on
the host GPU through `vgsp`. No llvmpipe/software path and no second mdev.

This directory holds the **guest-side virtual-display program** and the
bring-up/capture harness used to produce the GZDoom-on-X11 video:

| File | Role |
|---|---|
| `sdl_cap.c` | LD_PRELOAD `glXSwapBuffers` interposer. Before the real swap it `glFinish()` + `glReadPixels(GL_BACK)` and streams RGBA frames to a FIFO. This is the **virtual display sink**: it reads the pixels the guest NVIDIA GL driver actually rendered into the X11 GLX drawable. It never renders anything itself. |
| `win-run.sh` | Guest run: wait for a settled boot, start the NoScanout accelerated X (`/etc/X11/xorg.conf`), restart X until the nvClip `screens[0].modeNum` is even (the VBO gate), probe buffers/FBO, then run GZDoom on X11 with the capture shim and encode with ffmpeg. |
| `win-host.sh` | Host driver: flock-serialised cycle (module + one mdev + QEMU), push assets, run the guest gate, pull the mp4/logs back over the QEMU user-net upload sink. |
| `globjprobe.c` | GLX gate: renderer check, non-NULL `glBufferData(data)`, `glMapBufferRange`, FBO completeness, nonblack readback. |
| `glburn.c` | Keep-alive GLX client so the GLX screen device survives across clients. |
| `guest_mode.sh` (in `tools/guest-diag/`) | Reads nvClip `screens[0].modeNum` through `/proc/<Xorg>/fd/`. |
| `modepin.py` / `mnfast.py` | Diagnostic: pin/sample the same word (root cause evidence; not used in the final recipe). |
| `guest_upload.py` / `upload_sink.py` | Guest→host POST transfer (guest reaches the host at `10.0.2.2`). |
| `xorg.conf.guest-noscanout` | The proven accelerated headless X config: `UseDisplayDevice None`, `AllowEmptyInitialConfiguration`, `UseSysmemPixmapAccel False`, Virtual 1920x1080. |

## Build

```sh
# host-side binaries pushed into the guest
cc -O2 -o globjprobe globjprobe.c -lGL -lX11
cc -O2 -o glburn    glburn.c    -lGL -lX11
cc -shared -fPIC -O2 -o sdl_cap.so sdl_cap.c -lX11 -lGL -ldl
```

## Run

```sh
bash tools/guest-diag/vdisp/win-host.sh <tag>
```

Requires a clean host (`vgsp` unloaded, no QEMU, no mdev) and the module under
test. The driver writes evidence next to the run tag and pulls
`gzdoom-x11-vgpu.mp4`.

## Why the X restart

The nvClip shared `screens[0].modeNum` is the client's
`__GL_DEV_MODESWITCH_TEST_COMPLETE` word (`libnvidia-glcore` `__glNVStateInit`
does `testb $1,(modeNum)`). An odd value makes the client clear `initBits`,
`BufferObjectExpandLocations` returns no GPU-pullable locations, and every
`glBufferData(data)`/`glMapBufferRange` fails (`GL_OUT_OF_MEMORY 0x505`), which
crashes GZDoom's VBO path. The first X of a boot ends odd; a restarted X gives
a stable even value, and GZDoom then passes `V_Init` and runs its OpenGL
renderer.

The vGPU display surface controls (`NVA080 VGPU_DISPLAY_SET_SURFACE_PROPERTIES`,
`NVA083` queries) are handled on the host by the `vdisp` module lane. The
stock X driver's built-in virtual HAL is gated on `NVA083_GRID_DISPLAYLESS`
being in the class list returned by `NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2`
(`0x800292`). The guest module's compiled TU104 list contains `0xA083`, but
the active class DB is built per RM client and the driver's GRID/displayless
gate removes it before the DDX queries the list. The guest-side
virtual-display program here remains the supported way to present
guest-rendered surfaces; the host-side class-DB injector below is the pilot
route for the stock DDX.

## Host-side NVA083 class-list injection (pilot)

`a083_inject.py` locates the active TU104 class DB in the QEMU guest-RAM
backing file (`/dev/shm/vgpu-guest-ram`) and rewrites class records there.
It does not touch a guest driver file. Three modes exist:

* default: replace the `NVA082` entry at index 25 with `NVA083`;
* `--vgpu-gate`: replace the `NV04_DISPLAY_COMMON` (`0x73`) record with
  `NVA083`;
* `--vgpu-gate2`: replace the `0x73` record with `NVA082` and the index-25
  `NVA082` with `NVA083`, so `NVA083` keeps the `ENG_GPU` descriptor and an
  `NVA082` entry remains.

The DDX gate is two-stage, not a single scan: it first scans the class list
for `NV04_DISPLAY_COMMON` (`0x73`) and only when that class is absent does it
scan the same list for `0xA083` at `nvidia_drv.so+0xe449d`. With `0x73`
present the DDX allocates the physical display object and never looks at
`0xA083`, so the default index-25 replacement alone is invisible;
`--vgpu-gate*` removes `0x73` as well.

The class DB is per RM client and is freed when that client's X screen exits;
a pre-X injection is therefore lost. The injector must run inside the query
window, while the X client's class DB is alive. Two triggers are provided:

* `nvrm_pause.c` - `LD_PRELOAD` `ioctl` interposer that recognises the
  class-list control, writes `A083-PAUSE` to `/dev/ttyS0`, and waits for
  `/tmp/a083_resume`; the host injector runs during the pause.
* `a083-ioctl.gdb` / `a083.gdb` - QEMU gdbstub breakpoints. The
  `__x64_sys_ioctl` hardware breakpoint is the one that works under KVM for
  this guest; set its address from the guest's `/proc/kallsyms`, inspect the
  pt_regs argument, and run the injector at the `0x800292` control. The RM
  control arrives as `0xc020462a` (low byte `0x2a`), not raw `0x2a`, and
  `$rdi` is a kernel `pt_regs *` that must be masked to unsigned before the
  `+0x68`/`+0x60`/`+0x70` field reads.

Measured facts (2026-11-29, `r654j`/`r654l` guests): the active 44-entry
class DB is alive while an X client is initialising and becomes SLUB
freelist after the X screen exits. With `--vgpu-gate2` the injected reply
was verified live: the DDX's gate scan read a 44-entry list with no `0x73`
and `0xA083` present, entered the A083 scan, and called its allocation
helper (`+0xf5100`) with `hClass = 0xA083`. The guest kernel's RM returned
`NV_ERR_NOT_SUPPORTED` (`0x56`) and the request never reached the host
`GSP_RM_ALLOC` handler, so the host A080/A083 lane stayed inert. The A083
object is only constructible when the vGPU's type/capability is GRID
displayless; this vGPU is not presented as one. Status: the class-DB patch
validates the DDX gate but is **not** a present route until the guest's
vGPU type/capability (host side) makes the A083 allocation succeed and a
non-black frame is captured.

## Measured modeNum timeline and the deterministic gate

A 5 ms timestamped sampler (the same `CLOCK_MONOTONIC` scale as the Xorg log
prefix) on a clean boot with the campaign module shows the full lifecycle of
the shared word:

| t (s) | event |
|---|---|
| 242.850 | first X `ScreenInit`: GLS server-device enable -> **2** |
| 243.539 | first X: `+1` -> **3** (0.69 s after the enable, before GLX init) |
| 254.749 | first X killed: screen-close raw increment -> **4** |
| 254.757 | same kill: GLS server-device disable -> **7** (`+2` then LSB) |
| 255.108 | restarted X `ScreenInit` -> **2**, then 27.4 s of samples at 2 |
| 260.30 | GZDoom starts (first/only GL client); the word remains 2 |
| 282.73 | guest OOM kills GZDoom at the known `V_Init` huge allocation |

Both writes are in the X server process: the screen-close path increments the
shared word by one, and the GLS server-device disable adds two and then sets
the low bit (the 3 -> 4 -> 7 sequence on close shows both). There is no
guest-kernel writer in this window. The `+1` is a one-time first-generation
event on this host: it is independent of AutoAddGPU/AutoBindGPU, of
`-keeptty`, and of `-noreset`. A restarted X does not repeat it, and neither
`globjprobe`/`glburn` nor GZDoom connecting to the restarted X changes it.

Deterministic gate:

```sh
# guest, as root, after a settled boot (uptime >= 240 s)
/tmp/mode-even-gate.sh <tag> /tmp/globjprobe
```

`mode-even-gate.sh` starts the NoScanout accelerated X on its own VT
(`Xorg :1 -keeptty -noreset -ac`), waits 12 s, samples
`/proc/<Xorg>/fd/...`, restarts X once if the first generation is odd,
re-verifies, and only then runs the command with `DISPLAY` exported.

Live proof with this recipe (campaign module, one mdev):

* `mf3`: 4027 samples over 34.2 s all `MODE 2`; `globjprobe` reports
  `BUFFER_DATA err=0x0`, `MAP_RANGE ptr=0x5b2304778200 err=0x0`,
  `MAP_CONTENT b0=0xa5 b511=0xa5`; zero engine data faults and 7 GR launches
  OK.
* `mf2`: `MODE 2` from the restarted X at 255.1 through GZDoom start (260.3)
  and its GL init; GZDoom stayed alive for 22 s and was OOM-killed at the
  next wall (the huge guest-allocation class; the `V_Init` line was not
  flushed before SIGKILL), not at the old `0x20` SIGSEGV.

The remaining wall is the `V_Init` guest allocation/OOM, downstream of this
gate. The AutoAddGPU/AutoBindGPU False variant does not remove the
first-generation `+1` (measured), so the restart remains required.

## 2026-11-29 18:05 — A083 alloc reached; DDX virtual gate and the VF wall

The committed tooling now includes:

| File | Role |
|---|---|
| `gate-init.gdb` | Host QEMU-gdbstub script: hbreak on the guest `do_init_module`, filter `mod.name == "nvidia"`, and patch `_nv029353rm` (`base+0x5b6350`) to `mov eax,1; ret` **before** module init so the master class DB keeps A083. It also NOPs the `IS_VIRTUAL` conditional in the A080 `VgpuApi` constructor (`_nv057435rm`, `base+0xf7f2e`: `74 29` -> `90 90`) so the X driver's A080 device-handle allocation succeeds on a pass-through guest (the A080 control handlers do not test `IS_VIRTUAL`; only construct/destruct do). Reads `mod->mem[0].base`; requires `GATE_DOINIT` from the guest `/proc/kallsyms`. |
| `nvrm_clslog.c` | `LD_PRELOAD` observer/injector for the RM class-list control (`0x800292`, the DDX reply) and the A08x/A080 controls. Logs to `/tmp/clslog.txt`. Env: `CLSLOG_INJECT` (A082→A083 if absent), `CLSLOG_GATE` (0x73→A083 in the reply), `CLSLOG_VGX` (rewrite `0x800289` reply to VGX), `CLSLOG_VDS` (rewrite `0x20810103` to 1). |

Measured sequence with the gate patched and `vdisp_display_fuse=1`:

1. The guest master class DB has A083 and no `0x73`; the DDX reply is 36
   classes with A083. The A083 allocation ioctl returns `rc=0`.
2. `UseDisplayDevice "None"` makes the DDX skip the virtual subsystem (the
   driver contains "UseDisplayDevice \"None\" is not supported with virtual
   display"). A config without that option is required for the virtual HAL.
3. NV2081 BINAPI `0x20810103` (one support byte) is the next gate; the host
   now answers 1 (`095cdd54`). The DDX then asks `0x800289`
   GET_VIRTUALIZATION_MODE; the guest answers NMOS (1) because the GPU is
   passthrough. A one-byte patch at module base+`0x5b1471` (`1 → 2`) makes
   the guest answer VGX natively.
4. The virtual setup then fails at the A080 vGPU device handle/console
   cleanup (`NVA080_CTRL_CMD_VGPU_DISPLAY_CLEANUP_SURFACE failed`,
   `Console VNC clean up failed`, `Failed to select a display subsystem`).
   Forcing `IS_VIRTUAL` (`pGpu+0xd48=1`) without a vGPU object panics the
   guest in `_nv057431rm`.

Host module parameters used: `vdisp_display_fuse=1` (displayless shape) and
`vdisp_boot1` / `/sys/kernel/debug/vgsp-vdisp/{boot1,bar0}` for the boot-word
and register A/B knobs. Guest nvidia autoload can be deferred with a
`blacklist` + `install nvidia /bin/false` modprobe.d snippet and loaded
explicitly with `modprobe --ignore-install nvidia`; remove the snippet when
done.

## 2026-11-29 18:40 — A080 virtual console fixed; host receives the X surface

The driver's virtual HAL does not read its head parameters from the A083
class. It asks three NV2081 BINAPI controls, and the host now answers them:

| Control | Host reply |
|---|---|
| `0x20810105` | one head, max 1 head, `maxPixels=0x4000000`, per-head 1920x1080 |
| `0x20810108` | **reply byte 0 = 1 (`nvIsVgpu`)**, zero license features |
| `0x20810109` | zeros (no frame-rate limiter, no interrupt optimization) |

With `vdisp_display_fuse=1`, the A083 gate patch, and the `VGPUAPI` constructor
NOP (`gate-init.gdb`), the DDX allocates the A080 device handle (`rc=0`),
issues `0xa0800301` GET_CONFIG and `0xa0800103` SET_SURFACE_PROPERTIES, and the
guest kernel forwards the surface as `NV_VGPU_MSG_FUNCTION_SET_SURFACE_PROPERTIES`
(RPC 45). The host records it and exposes it at
`/sys/kernel/debug/vgsp-disp/surface`; the surface is the BAR1 shadow at
`fb_offset=0x200000`, blocklinear (block height 16 GOBs), 1920x1080,
pitch 7680, format 0xcf. A host capture of that shadow decodes the xfce
desktop (100% non-black) when the X server runs with `Option "Accel" "false"`.

Remaining video wall: with 2D acceleration on, the X server uses the DDX 2D
engine and its per-submission present wait stalls; with it off the NVIDIA GLX
server module refuses the screen, so GZDoom cannot get a GLX context in the
same server. The client GL draw store is unchanged. No video was uploaded.
