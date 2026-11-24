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
being in the guest kernel's class list, which the stock kernel build does not
advertise; the guest-side virtual-display program here is the supported way to
present guest-rendered surfaces without a second pDev/mdev.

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
