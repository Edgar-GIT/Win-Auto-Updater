# Single Update

Native Windows auto-updater written in C++20.  
Built with MinGW-w64 and CMake (no .NET, Python, Qt, or Electron).

**Author:** [Edgar-GIT](https://github.com/Edgar-GIT)  
**Repository:** [Win-Auto-Updater](https://github.com/Edgar-GIT/Win-Auto-Updater)

---

## What it does

1. Requests administrator privileges  
2. Checks Internet connectivity  
3. Creates a scheduled task to resume after reboot  
4. Searches, downloads, and installs Windows Updates (including drivers and
   Microsoft Defender updates — definitions fall back to `MpCmdRun -SignatureUpdate`)  
5. Reboots automatically when required and continues until the system is up to date  
6. Asks Windows' own update orchestrator for a scan (`UsoClient StartInteractiveScan`,
   then `IAutomaticUpdates::DetectNow`), so **Settings → Windows Update** shows today's
   check instead of "last checked months ago"  
7. Shows the final screen with a session counter — updates installed successfully and
   the total time, reboots included. Each update is counted once by its Windows Update
   id, although every search (and every reboot) lists the pending ones again; the
   ledger is `%TEMP%\WinAutoUpdater\update_ledger.txt`, the start time is in `state.json`

Windows Update repair: when the same update fails twice in a session (or two update
cycles fail in a row), the tool repairs Windows Update once — stops `wuauserv`, `bits` and
`cryptsvc`, sets aside `SoftwareDistribution\Download` and `catroot2` (renamed to `.bak`;
the update history is kept), clears the BITS queue, starts the services and tries again.

PC state (final screen and report): Windows activation (WMI `SoftwareLicensingProduct`,
the same source as `slmgr /dli`) and every present device that Device Manager flags with
a problem — the yellow triangle — with its problem code in plain Portuguese
(`CM_Get_DevNode_Status`). Disabled devices are listed separately, not as errors.

**Relatório** (home and final screen) opens a scrollable report: PC state, the last update
session (every update with installed / failed / skipped and why, number of attempts),
the Windows Update repair, the final configuration and the test bench. "Guardar em
ficheiro" writes `Relatorio_<PC>_<date>.txt` (UTF-8) to the Desktop. Data:
`%TEMP%\WinAutoUpdater\update_ledger.txt` and `last_session.txt`.

Update modes:

| Button | Windows Update search | Notes |
|---|---|---|
| **Atualizar tudo** | everything (`IsInstalled=0 and IsHidden=0`) | |
| **Só Windows** | `Type='Software'` only — Windows, Office, .NET, Defender | also sets the `ExcludeWUDriversInQualityUpdate` policy, so Windows itself does not add drivers |
| **Só drivers** | `Type='Driver'` only — every device, after `pnputil /scan-devices` | never installs a Windows update; the Settings page is not refreshed in this mode, because that scan would make Windows start its own updates |

The update filter (`helpers\update_filter.txt`) applies to all three modes and matches by
family: KB numbers, `YYYY-MM` dates and version/build numbers (`(26100.3194)`, `v5.130`,
`31.0.101.5590`, `Version 131`) are ignored, so blocking an update also blocks its later
releases. Every update is also checked one by one (`IUpdate::get_Type`), so a mode can never install
the other kind. "Atualizar tudo" and "Só drivers" remove the driver-exclusion policy a
previous "Só Windows" run may have left. In every mode the tool still sets the highest
resolution and copies the AMD/NVIDIA (and Lenovo) installers to the Desktop at the end.

If an update run fails, the tool closes and reopens itself once
(`--wait-pid/--auto-retry/--retried`) and retries; only a second failure shows
the error screen (with a manual **Tentar novamente** button). The full log is
appended to `%TEMP%\WinAutoUpdater\updater.log`.

### Interface

Single GDI+ surface (`src/ui.cpp`, no child controls): flat dark theme in the style of
Windows 11 (neutral surfaces, one accent colour), per-monitor
DPI aware, resizable. The layout is authored at 940×580 and scaled to the window,
and the window is fitted to the monitor work area at startup and whenever the
display mode changes — it works from 800×600 up to 4K at any Windows scaling.

Developer aid: configure with `-DSU_UI_SNAPSHOT=ON` and run
`SingleUpdate.exe --ui-snapshot <dir>` to render every screen to PNG.

---

## Requirements

### Run

- Windows 10 / 11 (x64)
- Administrator privileges
- Internet connection

### Build on Arch Linux

```bash
sudo pacman -S cmake mingw-w64-gcc
```

### Build on Windows

Install [MSYS2](https://www.msys2.org/), then in an **MSYS2 UCRT64** terminal:

```bash
pacman -S mingw-w64-ucrt-x86_64-cmake mingw-w64-ucrt-x86_64-gcc make git
```

---

## Build on Arch Linux (cross-compile)

1. Clone the repository:

```bash
git clone https://github.com/Edgar-GIT/Win-Auto-Updater.git
cd Win-Auto-Updater
```

2. Configure CMake with the MinGW toolchain:

```bash
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-toolchain.cmake
```

3. Compile:

```bash
cmake --build build -j
```

4. Output:

```text
build/SingleUpdate.exe
```

---

## Build on Windows

1. Open an **MSYS2 UCRT64** terminal.

2. Clone the repository:

```bash
git clone https://github.com/Edgar-GIT/Win-Auto-Updater.git
cd Win-Auto-Updater
```

3. Configure CMake (native MinGW, no toolchain file):

```bash
cmake -S . -B build -G "MinGW Makefiles"
```

4. Compile:

```bash
cmake --build build -j
```

5. Output:

```text
build/SingleUpdate.exe
```

---

## Run (step by step)

1. Copy `SingleUpdate.exe` to the Windows machine (if you built on Linux).
2. Right-click the file and choose **Run as administrator**  
   (or double-click — the app will request elevation).
3. Wait while it searches, downloads, and installs updates.
4. If a reboot is needed, the PC restarts and the app continues automatically.
5. When finished, click **OK** on the final window.  
   The scheduled task is removed and the executable deletes itself.

---

## Stress macros (MacroHelper)

GUI recording / replay for the hardware bench lives in `py_src/` (Python).  
`build/MacroHelper.exe` can be cross-built from Linux with Wine + Windows Python
(`py_src/build_exe_wine.sh`) or natively on Windows (`py_src/build_exe.bat`).

Deploy on the USB stick: `SingleUpdate.exe` + `MacroHelper.exe` (+ `macro.json`
after recording). The folder `Desktop\programas de teste\` must exist on the PC.

Buttons: **Open test tools** (launch only, MemTest on top) · **Run stress tests**
(launch + replay macro) · **Record macro**. Details: [`py_src/README.md`](py_src/README.md).

After the macro has finished, a watcher keeps **powerMAX's GPU test window** above the
other tools (up to 90 minutes from launch). During the replay it only observes, so the
window never covers tools the macro still has to click, and "Open test tools" without a
macro never raises it. The powerMAX window that appears after its main UI is made
"always on top", and any FurMark / Prime95 / CrystalDiskMark / MemTest window that gets
above it loses its own "always on top" flag. (A tool running in exclusive full screen
cannot be covered by any window.)

`stress.ini`: `MacroEngine=python` (default), `MacroFile=macro.json`, `UseMacro=1`.  
`MacroGapMs=0` (default) lets MacroHelper pace the clicks from a quick CPU probe
(≈0.7 s on a fast PC … 2 s on a very slow one) plus an active wait for each target
window; set e.g. `MacroGapMs=1000` to force a fixed gap.  
Set `MacroEngine=cpp` for the legacy in-process recorder (`macro.txt`).

---

## Native tests (beta, not wired to the UI)

The app's own tests — RAM, CPU burner, disk benchmark with data verification, a
Direct3D 11 GPU burner, a battery read-out and an always-on-top monitor bar — live in
[`native_tests/`](native_tests/README.md). Until they are validated on real PCs they have
no buttons in the updater; they are still in the executable and can be started by hand
with `SingleUpdate.exe --native-tests --auto` or `--native-tests --manual`.

---

## License

See [LICENSE](LICENSE).
