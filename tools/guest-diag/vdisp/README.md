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
