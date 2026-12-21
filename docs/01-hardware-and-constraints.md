# 01 — Hardware & Platform Constraints

Most PC gaming optimization guides assume a desktop tower with generous airflow, a direct GPU-to-monitor output, and 8–16 GB of VRAM. Almost none of those assumptions hold on a thin-and-light convertible laptop. Every design choice in this study was forced by the physical and OS limits below.

## Study Host Specifications

| Subsystem | Observed Spec / Behavior | Real-World Constraint |
| :--- | :--- | :--- |
| **Chassis** | Dell Inspiron 14 7420 2-in-1 (4 years old, shared heat pipe, rear elevated ~2 cm) | Combined CPU + GPU load saturates at **`86–87°C` `SwThermal`**, triggering cyclic `BD-PROCHOT` CPU drops (`411–795 MHz`) during `22–25 W` GPU bursts. |
| **CPU** | Intel Core i7-1255U (`12` logical CPUs: `0..3` = 2 HT P-cores, `4..11` = 8 E-cores) | P-cores need **`≥ 2,000 MHz`** for reliable 60 FPS. Windows `powercfg` **inverts** hybrid suffixes (un-suffixed = E-cores, `1`-suffixed = P-cores). |
| **RAM & Commit** | `16 GB` (`2 × 8 GB @ 3200 MHz`, `15.69 GB` usable) + NVMe; `pagefile.sys 4096–16384 MB` | *Sekiro* adds **`~7.5–8.0 GB`** of private commit on top of Windows and background apps. Before expanding the pagefile, a smaller limit caused `BugCheck 0x00000050` (Dec 16). |
| **Render GPU (dGPU)** | NVIDIA GeForce MX550 (`2 GB` nominal; **`1,905 MB` DXGI / `1,906 MB` NVML** dedicated, `25 W` stock cap, driver `596.08`) | Pushing past `~1,800–1,905 MB` spills into shared system RAM across PCIe. The narrow 64-bit memory bus penalizes full-res multi-pass shaders. |
| **Display GPU (iGPU)** | Intel Iris Xe (`128 MB` ded., `8,034 MB` shared, driver `32.0.101.7095`), driving internal `1920×1200` (`16:10`) panel | **MUXless Optimus:** every frame renders on MX550, then passes through Iris Xe / `dwm.exe`. Forcing `FLIP_DISCARD + ALLOW_TEARING` caused a **blank physical screen** while the backbuffer rendered normally. |
| **OS & Toolchain** | Windows 11 Pro `10.0.26100`, `d3d11.dll 10.0.26100.2222` (`2,497,256 B`), MinGW-w64 GCC `16.1.0` (UCRT), Python `3.11` | Non-elevated PDH cannot read `\Thermal Zone Information(*)\*`, and `nvidia-smi -pl/-lgc` requires Admin elevation. |

## Why CPU Clocks Mattered More Than GPU Clocks at `960×540`

One counterintuitive finding appeared repeatedly in the logs (especially Dec 19 `13:45–14:39`):

- At `960×540`, even when the MX550 sat pinned at **`86°C SwThermal / 690 MHz`**, the game still held **`59.95–59.97 FPS` median** (`76–79% ≥ 59 FPS`) **as long as CPU P-cores stayed near `2.4–2.5 GHz`**.
- Conversely, when Windows Update, Dell SupportAssist, or Defender spun up in the background and pulled P-cores down to `1.3–1.6 GHz` (or thermal clamping dropped them below `1.0 GHz`), frame rate collapsed into the **30s and 40s** even with moderate GPU utilization (`35–45%`).

In plain English: lowering resolution freed the MX550 from memory-bus and fill-rate pressure, turning *Sekiro* on this laptop into a **CPU clock and background-contention problem** whenever heat soaked the shared cooler.

## Safety Boundaries Enforced Throughout

No part of the DLL or telemetry daemon modifies:
- Windows Registry or system services
- Pagefile configuration *(note: expanded once manually by the user on Dec 16 after `0x00000050`)*
- Windows Defender exclusions
- GPU driver settings or BIOS/EC firmware
- System-wide power limits (`nvidia-smi` remained at stock `25.00 W` during our Dec 19–21 runs)

Everything shipped in `src/` runs purely in user mode and is fully reversible.
