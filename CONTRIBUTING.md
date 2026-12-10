# Contributing

Thank you for helping! Issues and pull requests are welcome in **English or Turkish**.

## Ground rules

- **No game data.** Never commit disc images, files extracted from the disc, or
  `generated_recomp/` (the game's code translated to C++). They stay on your machine; `.gitignore`
  already excludes them.
- **Never share a build that contains the AOT code.** Builds for others are made with
  `-DVSPORT_LINK_AOT=OFF` (the game code then runs on the interpreter).
- **No invented cheat or RAM addresses.** Addresses used in the code must be measured (RAM diff,
  write watch, disassembly) and the method written down in a comment.
- **The game must not change.** Enhancements work on the host side (upscaled picture, camera
  struct writes behind a setting, …). With every option off, the emulation stays the same as the
  original, byte for byte where tests check it.

## Building

```powershell
./build.ps1                      # Windows, with AOT when generated_recomp/ exists
```

```powershell
cmake -S . -B build/noaot -G Ninja -DCMAKE_BUILD_TYPE=Release -DVSPORT_LINK_AOT=OFF
cmake --build build/noaot        # Windows, interpreter only (what releases ship)
```

Linux and Android: see the README.

## Tests

```powershell
./build/noaot/vsport_tests.exe       # core: CPU, GTE, GPU, SPU, save states, free camera, …
./build/noaot/vsport_gpu_tests.exe   # graphics card renderer vs processor renderer (WARP, no GPU needed)
```

Both must pass before a pull request. Never open visible windows in automated tests: use
`--hidden --no-throttle --window-dump FILE N`.

**Picture changes:** `tools/visual_check.ps1` takes 11 screens (field, menus, map, camera turn,
battle, load screen, cutscenes) in 4:3 and 16:9 from your own save states and compares them with
reference pictures. Runs are deterministic, so on an unchanged build every screen matches exactly.

```powershell
$env:VS_DISC = "D:\games\Vagrant Story (Europe).cue"   # your European disc
$env:VS_SBI = "D:\games\Vagrant Story (Europe).sbi"
$env:VS_STATES = "D:\vs_states"   # s3 field, m2 equipment menu, bm battle mode, s2 load screen, s1 / n1 cutscenes (.vss)
./tools/visual_check.ps1 -Record   # before your change: reference pictures in build/visual_refs
./tools/visual_check.ps1           # after it: changed pixels in red in build/visual_check
```

The states hold game memory, so they stay on your computer like the disc.

## Code style

- C++20, the existing formatting (4 spaces, braces on the same line).
- **Comments, logs, console output and tests are English.**
- **Player-facing text is bilingual**: write it at the call site as
  `vsport::txt("English", "Türkçe")` (see `include/vsport/i18n.hpp`). If you do not speak Turkish,
  write the English text in both halves and say so in the pull request; it will be translated.
  The SDL host's on-screen font is ASCII only, so its Turkish halves use no Turkish letters.
- File and folder names the player sees (`VagrantStory_kart1.mcr`, `dokular`, …) stay as they are,
  so existing setups keep working.
- Temporary debug output: gate it behind an environment variable, mark it `TEMP-TRACE`, and remove
  it before the pull request.

## Reporting a bug

Please include:
- the release (`v0.4.0` …) and your system (Windows / Linux / Steam Deck / Android, graphics card),
- the disc release (European SLES-02754, US SLUS-01040, Japanese),
- `VagrantStory.log` from the game folder,
- if you can, a save state (**F5**, `VagrantStory_durumN.vss`) taken right where it happens, and a
  screenshot.
