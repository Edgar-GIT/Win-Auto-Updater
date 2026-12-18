<div align="center">

<img src="docs/images/icon.png" width="96" alt="Single Update icon">

# Single Update

**One click to bring a Windows PC fully up to date: Windows, drivers and antivirus, across every reboot.**

![Platform](https://img.shields.io/badge/platform-Windows%2010%20%7C%2011%20x64-0078D4)
![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![Build](https://img.shields.io/badge/build-CMake%20%2B%20MinGW--w64-064F8C?logo=cmake&logoColor=white)
![License](https://img.shields.io/badge/license-MIT-green)

<img src="docs/images/home.png" width="820" alt="Home screen with the update modes and the test bench">

</div>

## What is it?

Single Update (shown as **Win Auto Updater** in the interface) is a native Windows application for getting PCs
ready without babysitting them. Start it, pick a mode and walk away. It searches, downloads and installs the
updates, restarts the PC when Windows asks for it, and carries on by itself until there is nothing left to install.

When it finishes, it tells you what was installed, what failed and why, whether Windows is activated, and whether
any device has a driver problem. It can then launch a set of hardware stress tests and set them up for you.

It is a single statically linked `.exe` that runs from a USB stick, with no .NET, Python, Qt or Electron to install.

> [!NOTE]
> The interface is in European Portuguese. The button names below are given as they appear on screen.

## Features

- **Unattended updates:** installs everything through the Windows Update Agent API and resumes after each reboot.
- **Three modes:** everything, Windows only, or drivers only.
- **Update filter:** blocks problematic updates, including their future versions.
- **Self-repair:** resets the Windows Update components when an update keeps failing, then tries again.
- **PC health check:** Windows activation and devices with errors in Device Manager.
- **Full report:** every update with its result, which you can save as a text file.
- **Test bench:** opens the stress-test tools and replays a recorded macro to configure and start them.
- **Finishing touches:** sets the highest screen resolution and copies the matching AMD, NVIDIA or Lenovo installer
  to the Desktop, if you bundled it.

## Screenshots

The screenshots are rendered by the application itself, using sample data.

| Downloading updates | All done |
|:---:|:---:|
| <img src="docs/images/downloading.png" alt="Download progress with live counters"> | <img src="docs/images/done.png" alt="Final screen with the installed count and total time"> |
| **Finished, with problems found** | **Error, with retry** |
| <img src="docs/images/done-problems.png" alt="Final screen showing an inactive licence and devices with errors"> | <img src="docs/images/error.png" alt="Error screen with the cause and a retry button"> |
| **Update filter** | **Report** |
| <img src="docs/images/filter.png" alt="Filter listing updates to install or block"> | <img src="docs/images/report.png" alt="Report with the PC state and the result of each update"> |

## How it works

### Updating

1. Asks for administrator rights and checks the Internet connection.
2. Creates a scheduled task, so it can continue after a restart.
3. Searches for, downloads and installs the updates, including Microsoft Defender definitions where the mode covers them.
4. Restarts when required and repeats, up to a limit of 5 reboots so it never gets stuck in a loop.
5. Shows the final screen with the number of updates installed and the total time, reboots included.

| Mode | What it installs |
|---|---|
| **Atualizar tudo** (update everything) | Windows, drivers and antivirus |
| **Só Windows** (Windows only) | Windows, Office, .NET and Defender; never a driver |
| **Só drivers** (drivers only) | Drivers for every device; never a Windows update |

Each mode limits the search itself, and every update is checked again before it is installed. Updates are counted
once per session, even if they show up again in later searches or after a reboot.

### Blocking updates

The **Filtro de updates** screen lists the pending updates, each with an install/block switch. Blocking works by
*family*: KB numbers, dates and version numbers are ignored, so next month's release of a blocked update stays
blocked too. The list is saved in `helpers\update_filter.txt` and can travel between PCs.

### When something goes wrong

- If an update fails twice, or two update cycles fail in a row, the tool repairs Windows Update once: it stops the
  services, sets aside the download cache and `catroot2`, clears the transfer queue and starts the services again.
- If the whole run fails, the application reopens itself and retries once. Only a second failure shows the error screen.
- The full log is kept in `%TEMP%\WinAutoUpdater\updater.log`.

### Health check and report

The final screen shows whether Windows is activated and whether any device has the Device Manager "yellow triangle",
with the problem explained in plain language. The **Relatório** button opens the full report: PC state, every update
with its result and reason, any Windows Update repair, the final configuration and the test bench.
**Guardar em ficheiro** saves it to the Desktop.

### Test bench and MacroHelper

The bench opens FurMark, Prime95, CrystalDiskMark, powerMAX and MemTest. **MacroHelper**, a companion tool written in
Python, records the clicks needed to set them up once and replays them on other PCs. It waits for each window to be
ready and uses window-relative coordinates, so the same macro adapts to faster and slower machines.

The bench can also start automatically when the updates finish. See [`py_src/README.md`](py_src/README.md)
(in Portuguese) for details.

> [!IMPORTANT]
> The test tools and vendor installers are third-party software and are not included in this repository.

## Getting started

**Requirements:** Windows 10 or 11 (x64), administrator rights and an Internet connection.

1. [Build](#building) `SingleUpdate.exe` and copy it to the Desktop of the target PC.
2. For the test bench, put a `helpers` folder next to it. Updating works without the tools.
3. Run the application, accept the administrator prompt and choose a mode.

```text
Desktop\
├── SingleUpdate.exe
└── helpers\
    ├── MacroHelper.exe
    ├── macro.json            recorded macro
    ├── stress.ini            test bench settings (created automatically)
    ├── update_filter.txt     blocked updates
    └── programas de teste\   test tools and vendor installers
```

> [!WARNING]
> The PC can restart without asking while updates are running, so save your work first. **Desinstalar** (uninstall)
> removes the scheduled task, the temporary data, the whole `helpers` folder and the executable itself.

## Building

### On Linux (cross-compiling)

On Arch Linux:

```bash
sudo pacman -S cmake mingw-w64-gcc
git clone https://github.com/Edgar-GIT/Win-Auto-Updater.git
cd Win-Auto-Updater
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-toolchain.cmake
cmake --build build -j
```

### On Windows

Install [MSYS2](https://www.msys2.org/) and open an **MSYS2 UCRT64** terminal:

```bash
pacman -S git mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-ninja
git clone https://github.com/Edgar-GIT/Win-Auto-Updater.git
cd Win-Auto-Updater
cmake -S . -B build -G Ninja
cmake --build build
```

Both produce `build/SingleUpdate.exe`. MacroHelper is built separately, with `py_src/build_exe.bat` on Windows or
`py_src/build_exe_wine.sh` on Linux through Wine.

## Under the hood

| Area | Technology |
|---|---|
| Interface | Win32 and GDI+, drawn from scratch, per-monitor DPI aware, from 800×600 to 4K |
| Updates | Windows Update Agent API (COM) |
| Resume after reboot | Task Scheduler API |
| Activation check | WMI (`SoftwareLicensingProduct`) |
| Device check | SetupAPI and Configuration Manager |
| MacroHelper | Python, Tkinter, pywin32, pywinauto, pynput and PyAutoGUI |

```text
src/, include/   application source
resources/       icon, manifest and resource script
cmake/           MinGW-w64 toolchain file
py_src/          MacroHelper
native_tests/    experimental built-in tests, not available in the interface yet
docs/images/     screenshots
```

To render every screen to PNG, configure with `-DSU_UI_SNAPSHOT=ON` and run `SingleUpdate.exe --ui-snapshot <folder>`.

## License

Released under the [MIT License](LICENSE). Made by [Edgar-GIT](https://github.com/Edgar-GIT).
