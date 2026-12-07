# nouveau-nvml-btop

A lightweight Nouveau-to-NVML telemetry bridge that lets stock [`btop`](https://github.com/aristocratos/btop) display live GPU metrics on legacy NVIDIA Tesla (`nv50` / C79) GPUs running the open-source `nouveau` driver—without patching `btop` or exposing a fake `libnvidia-ml.so.1` system-wide.

Tested on **NVIDIA C79 (GeForce 9300/9400M, PCI `10de:0860`)**, **Linux 7.0**, **Mesa 26.2**, and **`btop` 1.4.6**.

## What It Reports

| Metric | Source | Status in `btop` |
|---|---|---|
| **GPU Core Utilization %** | Statistical BAR0 MMIO sampling of `NV04_PGRAPH_STATUS` (`0x400700`, bit 0) | Reported |
| **Video Decode (`DEC %`)** | Statistical BAR0 MMIO sampling of VP3 Falcon `IDLESTATE` (`0x08404c` / `0x08504c` / `0x08604c`) | Reported |
| **VRAM Total / Used / Free** | `DRM_IOCTL_NOUVEAU_GETPARAM` (`FB_SIZE` & `VRAM_USED`) on `/dev/dri/renderD*` | Reported |
| **Temperature & Thermal Limits** | `hwmon` `temp1_input`, `temp1_max`, `temp1_emergency` | Reported |
| **Core / SM / Video Clocks** | `/sys/kernel/debug/dri/<card>/pstate` | Reported |
| **P-state (`P0`–`P15`)** | Derived from active `core` clock vs `pstate` perf levels | Reported |
| Video Encode (`ENC %`) | No hardware encoder on this chipset | Constant `0%` (btop only draws `DEC` if the encoder query also succeeds) |
| Power draw, VRAM clock, PCIe throughput | Not exposed on this chipset | Cleanly omitted (`NVML_ERROR_NOT_SUPPORTED`) |

> **Note on Video Decode (`DEC %`):** VP3 (PureVideo HD) hardware decode on C79/NVAC supports **H.264, MPEG-2, and VC-1** via VA-API (`nouveau_drv_video.so`). Video players or browsers decoding VP9/AV1 (or falling back to software decode) will exercise CPU + 3D/Core rather than `DEC`.

## Architecture

1. **`nouveau-nvml-daemon`** (`nouveau-nvml-daemon.c` + `nouveau-nvml-daemon.service`)  
   A small root systemd service that:
   - Checks `/sys/class/drm/cardN/device/power/runtime_status` and only samples MMIO while `active`.
   - Maps BAR0 (`resource0`) read-only and polls `NV04_PGRAPH_STATUS` (`0x400700`) and VP3 Falcon `IDLESTATE` (`0x08404c`, `0x08504c`, `0x08604c`) 125 times per 500 ms window (~200 Hz) to estimate Core and Video Decode busy %.
   - Reads `/sys/kernel/debug/dri/<N>/pstate` for clocks and P-state.
   - Atomically writes a `CLOCK_MONOTONIC`-timestamped snapshot to `/run/nouveau-nvml/metrics.bin` (`0644`).

2. **`libnvidia-ml.so.1`** (`libnvidia_ml_shim.c`)  
   A minimal C NVML ABI shim exporting the 17 NVML symbols `btop` resolves via `dlopen`/`dlsym` (plus `_v2` aliases). Installed into an isolated directory (`/usr/local/lib/nouveau-nvml/`) so other applications and games do not detect a fake proprietary NVIDIA driver. If the daemon stops (snapshot older than 5 s), daemon-sourced metrics fall back to `NVML_ERROR_NOT_SUPPORTED`.

3. **`/usr/local/bin/btop`** (`btop-wrapper.sh`)  
   A thin wrapper that sets `LD_LIBRARY_PATH=/usr/local/lib/nouveau-nvml` and `exec`s `/usr/bin/btop "$@"`.

## Prerequisites

- `gcc` and `make`
- Linux UAPI DRM headers (`/usr/include/drm/nouveau_drm.h`, typically `linux-libc-dev`)
- `btop` compiled with `GPU_SUPPORT=true` (standard on Ubuntu/Debian packages)

## Build & Install

```sh
make
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now nouveau-nvml-daemon.service
```

### Enable GPU display in `btop`

In `~/.config/btop/btop.conf`:

```ini
shown_boxes = "cpu mem net proc gpu0"
show_gpu_info = "Auto"
```

Inside `btop`, you can also press **`5`** to toggle the `gpu0` panel.

> **Note for existing shells:** If `bash` already cached `/usr/bin/btop` in the current terminal session, clear the hash table once before launching:
> ```sh
> hash -r && btop
> ```

## Uninstall

```sh
sudo make uninstall
```

## License

[MIT](LICENSE)
