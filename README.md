<p align="center"><img src="assets/icon.png" width="128" alt="Vitals icon"></p>

# Vitals

**HWMonitor kept nagging me to update, so I made my own.**

I wanted my temperatures, not another update prompt or a row of buttons for drivers and updates. Vitals is a hardware monitor that only monitors: a translucent window, the important things on top, and nothing else.

Blazing-fast, ultra-lightweight, native C++ / Win32. One ~542 KB exe, no runtime.

**[Download the latest release](https://github.com/RemusZapodeanu/Vitals/releases/latest)**

## What you get

- **Sorted by what matters.** Processor first, then graphics card, memory, disks, motherboard and network, each with Now / Min / Max. Per-core and other extras stay folded under "detalii".
- **Temperatures and more.** Temperatures, power, load, clocks, fans, voltages, memory use, disk life and data written, network speed.
- **Logging when you ask.** Press **REC** and every sensor is written once a second to a CSV in `Documents\Vitals`. Nothing is recorded otherwise.
- **Light.** About 14 MB of private memory, 0.2% of one CPU core while hidden and about 1.3% while open.
- **Quiet.** No update checks, no accounts, no telemetry, no network connections of its own.
- **Reads only.** No fan control, no overclocking, no writes to fans, voltages or memory modules.

Figures measured on the author's PC (Ryzen 9 9950X); yours will vary.

## Keys and buttons

| | |
| --- | --- |
| Ctrl+Alt+H | show or hide the window |
| Esc, ✕ | hide (it stays in the tray) |
| REC | start or stop logging |
| Reset | start Min and Max over |
| detalii | show the rest of a device's sensors |

## Needs

- Windows 11, 64-bit, and administrator rights.
- The [PawnIO](https://pawnio.eu) driver, for the processor temperature, motherboard sensors and memory temperatures. Without it those are missing and the window says so.

## Supported hardware

Tested on one PC: Ryzen 9 9950X, Gigabyte B650E AORUS ELITE X AX ICE, Radeon RX 6900 XT, DDR5, NVMe and SATA drives.

## What it does not do

- No NVIDIA or Intel graphics cards: AMD only.
- Processor temperatures only on AMD Ryzen; memory temperatures only on DDR5 modules with a sensor, on AMD boards.
- Motherboard temperatures, fans and voltages only from the ITE IT8689E chip. Their names and scaling are known only for Gigabyte B650 AORUS ELITE boards; other boards with that chip get numbered entries and unscaled voltages.
- Motherboard voltages are approximate. A fan that stands still when the program starts is not listed until Vitals is restarted.
- Data written only for NVMe drives; drive life only for NVMe and for SATA SSDs that report SMART attribute 231. USB drives show transfer speed only.
- The interface is in Romanian.

## Install

Put `Vitals.exe` anywhere and run it. To start it with Windows, right click the tray icon and tick **Pornește cu Windows**, or run `Vitals.exe --install`. Either copies it to `C:\Program Files\Vitals` and adds a logon task that starts it as administrator. `Vitals.exe --uninstall` undoes both.

The exe is not code-signed, so SmartScreen may warn on the first run.

## Build

Needs the Visual Studio C++ tools and a Windows SDK.

```
build.cmd
```

## Credits

- [PawnIO](https://pawnio.eu) by namazso. The signed modules in `modules/` come from [PawnIO.Modules](https://github.com/namazso/PawnIO.Modules) (by namazso and Steve-Tech), LGPL-2.1-or-later, and are built into the exe; see [modules/README.md](modules/README.md).
- The graphics card declarations are reduced from AMD's ADL headers (MIT).
- Register maps and scaling follow [LibreHardwareMonitor](https://github.com/LibreHardwareMonitor/LibreHardwareMonitor), checked against the Linux k10temp, it87 and spd5118 drivers.

Part of [RemeyTools](https://github.com/RemusZapodeanu/RemeyTools), together with [QuickSnap](https://github.com/RemusZapodeanu/QuickSnap) and [Searchy](https://github.com/RemusZapodeanu/Searchy).

made by Remey
