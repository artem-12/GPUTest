# GPUTest — GPU, VRAM & RAM diagnostics for Windows (NVIDIA Pascal → Blackwell, DDR3 → DDR5)

GPUTest is a Windows x64 utility (C++17, MSVC, no runtime dependencies) that performs
full diagnostics and stress testing of NVIDIA graphics cards and system memory.
Ideal for checking a newly built or purchased PC, vetting used hardware,
mining-rig health checks and troubleshooting instability.

Repository language: **English** (Russian: [README.ru.md](README.ru.md)).

## Buy

Ready single-file build (GUI + embedded engine, Windows 10/11 x64):
**[DobroFile.ru — PC-check 1.6](https://DobroFile.ru/?s=3b7ee8daa)** — 500 ₽.

## Screenshots

| GPU & VRAM (EN) | RAM (EN) |
|---|---|
| ![GPU & VRAM tab](screenshots/01_main_en.png) | ![RAM tab](screenshots/02_ram_en.png) |

| GPU & VRAM (RU) | RAM (RU) |
|---|---|
| ![GPU & VRAM tab, Russian](screenshots/04_main_ru.png) | ![RAM tab, Russian](screenshots/03_ram_ru.png) |

## Components

- `gputest.exe` — console engine: GPU stress test, VRAM bandwidth / integrity / wear
  diagnostics, NVML monitoring (temperature, clocks, power, throttle reasons, ECC,
  retired pages), colored report, CSV samples.
- `gputest-gui.exe` — Windows 11-styled GUI shell (GPU & VRAM and RAM tabs),
  launches the engine in background with a live log, RU/EN interface,
  per-module RAM stability test (DDR3 → DDR5) with ECC/WHEA info.
- The GUI embeds the engine as a resource and unpacks it to `%TEMP%\GPUTest`
  when no sibling `gputest.exe` is present.

## Features

- **GPU & VRAM**
  - Auto-detects all NVIDIA GPUs (NVML): name, generation (Pascal → Blackwell),
    VRAM size, driver version.
  - Stress test with live monitoring: temperature, SM/memory clocks, power,
    utilization, throttle reasons.
  - VRAM bandwidth measurement (write/read, GB/s) via GPU timestamps.
  - VRAM integrity: multi-pass pattern tests, faulty-word detection grouped into
    address-space regions ("bad banks"); retired pages and ECC counters.
  - Wear / remaining-resource heuristic (0–100) with a built-in reference database
    of ~48 factory specs (Pascal → Blackwell).
- **RAM (DDR3 → DDR5)**
  - WMI-based module detection: count, slot, type (raw SMBIOS code), size,
    frequency, manufacturer (with part-number heuristic), ECC presence.
  - Stability test: selectable size/passes, patterns (address, 0x00, 0xFF,
    0x55/0xAA, random, optional deep walking-bits mode), per-module selection.
  - ECC and WHEA event-log counters.
- **Logging** (`gputest.log` in the program folder)
  - Start parameters, every stop reason (user stop / engine error / completion),
    exit codes, DXGI adapter enumeration with HRESULTs, detected errors and
    **possible causes** for each failure mode.

## Mining rigs & mining cards (P104-100 and similar)

This is a known and important limitation, handled explicitly by GPUTest:

- **Symptom:** on mining rigs (e.g. several P104-100 cards) the program may report
  `NVIDIA adapter not found via DXGI` or fail to create a D3D11 device, even though
  NVML sees all cards.
- **Cause:** mining drivers (and cards without video outputs) often do not register
  a WDDM render node, so the cards never appear in the DXGI adapter enumeration
  (`EnumAdapters` shows only the iGPU and `Microsoft Basic Render Driver`).
  D3D11 compute — which all VRAM/stress tests rely on — simply cannot reach such
  cards. This is a driver limitation, not a program bug.
- **What GPUTest does:**
  1. Logs the full DXGI enumeration (vendor IDs + descriptions) so the situation
     is verifiable in `gputest.log`.
  2. If NVML sees GPUs but DXGI has no NVIDIA adapter, the engine switches to
     **NVML-only mode** (exit code 2): GPU info, ECC counters, retired pages and
     throttle reasons are reported; VRAM/stress tests are skipped with an
     explicit log line and possible causes.
  3. If an NVIDIA adapter exists but device creation fails, every adapter is
     retried and each attempt's HRESULT is logged.
- **How to get full tests on a rig:** install a full (non-mining) NVIDIA driver.
  With a standard driver the cards appear in DXGI and D3D11 tests run normally.
  With mining drivers, NVML-only mode is the maximum achievable diagnostics.

## Build

Requires Visual Studio 2022 Build Tools (MSVC x64):

```powershell
.\build.ps1        # builds gputest.exe and gputest-gui.exe
```

Or manually from an x64 Developer Command Prompt:

```bat
cl /EHsc /O2 /utf-8 src\main.cpp /Fe:gputest.exe /link d3d11.lib dxgi.lib d3dcompiler.lib
cl /EHsc /O2 /utf-8 src\gui.cpp src\ramtest.cpp /Fe:gputest-gui.exe /link user32.lib gdi32.lib dwmapi.lib ole32.lib oleaut32.lib wbemuuid.lib wevtapi.lib
```

Single-file release build (engine embedded into the GUI via `src/gui.rc`):

```bat
rc /nologo /fo build\gui.res src\gui.rc
cl /EHsc /O2 /utf-8 src\gui.cpp src\ramtest.cpp build\gui.res /Fe:GPUTest.exe ^
   /link user32.lib gdi32.lib dwmapi.lib ole32.lib oleaut32.lib wbemuuid.lib wevtapi.lib
```

## Usage (console engine)

```bat
gputest.exe               :: full test (45 s stress + 2 VRAM cycles)
gputest.exe /quick        :: short check (~10 s stress, 1 VRAM cycle)
gputest.exe /d:300 /p:4   :: 5-minute stress, 4 VRAM cycles
gputest.exe /no-stress    :: VRAM only
gputest.exe /no-vram      :: stress only
gputest.exe /list         :: GPU information only
gputest.exe /gpu:1        :: select second GPU
```

## Results

- Console (colored report).
- `gputest.log` — detailed journal: start, stop reasons, exit codes, DXGI/D3D11
  diagnostics, errors with possible causes.
- `gpustest_report_<date>.txt` — full report.
- `gpustest_samples.csv` — monitoring samples (4 per second).

## Notes

- D3D does not expose the physical VRAM map, so "bad banks" are reported as
  address-space regions; retired pages from NVML are real physical pages.
- Wear/remaining-resource is an heuristic estimate (thermal history, throttling,
  frequency drops, retired pages, ECC, test errors), not an exact silicon counter.
- ECC counters exist only on pro/data-center cards; zero values on gaming cards
  are normal.
- The VRAM test reserves ~12.5% of GPU memory (at least 512 MiB).
- RAM type comes from raw SMBIOS (`Win32_PhysicalMemory.SMBIOSMemoryType`):
  DDR4 = 0x1A, DDR5 = 0x22; manufacturers missing in SMBIOS are estimated from
  part-number prefixes and marked accordingly.

## License

MIT — see [LICENSE](LICENSE).