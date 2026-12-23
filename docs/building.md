# Building

## Requirements

- Windows 10/11 x64
- Visual Studio Build Tools 2022 or later with **Desktop development with C++**
- CMake 3.24 or newer
- Ninja 1.13.2, provisioned by the repository
- Python 3.11 or newer
- An x64 CPU with SSE4.1; AVX and AVX2 paths are selected at runtime
- Your own supported Killzone disc image

The supported executable builds are NTSC-U `SCUS-97402`, PAL `SCES-52893` (English, Russian, and Greek), and PAL
`SCES-52004` (English, French, German, Spanish, Italian, and Dutch). The repository does not contain game code or data.

## Clone and provision

1. Clone with submodules:

   ```powershell
   git clone --recursive https://github.com/Tzeentchnet/KillzoneRecomp-Extended
   Set-Location .\KillzoneRecomp-Extended
   ```

2. Provision the exact inputs recorded in
   [`config/dependencies.lock.json`](../config/dependencies.lock.json):

   - The separate [Tzeentchnet/pcsx2](https://github.com/Tzeentchnet/pcsx2) checkout under `ext\pcsx2`, at the exact
     revision recorded in [`config/dependencies.lock.json`](../config/dependencies.lock.json). The companion branch
     builds on PCSX2 baseline `d3e6982a3e36647d642bcd805d3ca5b442d0975c` and contains the presentation,
     observation, renderer-timing, and selected upstream VU correctness changes used by the port. This checkout is
     not the PS2Recomp submodule. Do not substitute upstream PCSX2:

     ```powershell
     $lock = Get-Content .\config\dependencies.lock.json -Raw | ConvertFrom-Json
     $pcsx2 = $lock.dependencies | Where-Object id -eq 'pcsx2'
     git clone --branch feature/kzgs-upscaler-foundation $pcsx2.source_url .\ext\pcsx2
     git -C .\ext\pcsx2 checkout --detach $pcsx2.revision
     ```

   - The locked SDL3 VC development archive and SDL3 source archive. The strict check in step 3 requires both, and it
     requires the downloaded archives to stay in place next to the extracted directories:

     ```powershell
     New-Item -ItemType Directory -Force .\ext\sdl3 | Out-Null
     $sdl = 'https://github.com/libsdl-org/SDL/releases/download/release-3.4.16'
     Invoke-WebRequest "$sdl/SDL3-devel-3.4.16-VC.zip" -OutFile .\ext\sdl3\SDL3-devel-3.4.16-VC.zip
     Invoke-WebRequest "$sdl/SDL3-3.4.16.tar.gz" -OutFile .\ext\sdl3\SDL3-3.4.16.tar.gz

     # Both archives contain a folder named SDL3-3.4.16, so extract and rename the source first.
     & "$env:SystemRoot\System32\tar.exe" -xf .\ext\sdl3\SDL3-3.4.16.tar.gz -C .\ext\sdl3
     Rename-Item .\ext\sdl3\SDL3-3.4.16 SDL3-3.4.16-source
     & "$env:SystemRoot\System32\tar.exe" -xf .\ext\sdl3\SDL3-devel-3.4.16-VC.zip -C .\ext\sdl3
     ```

   - The locked PCSX2 Windows dependency archive, kept as `ext\kzgs\deps\pcsx2-windows-dependencies.7z` and extracted
     to `ext\kzgs\deps\deps`:

     ```powershell
     $lock = Get-Content .\config\dependencies.lock.json -Raw | ConvertFrom-Json
     $bundle = $lock.dependencies | Where-Object id -eq 'pcsx2-windows-dependencies'
     New-Item -ItemType Directory -Force .\ext\kzgs\deps | Out-Null
     Invoke-WebRequest $bundle.source_url -Headers @{ Accept = 'application/octet-stream' } `
       -OutFile .\ext\kzgs\deps\pcsx2-windows-dependencies.7z
     & "$env:SystemRoot\System32\tar.exe" -xf .\ext\kzgs\deps\pcsx2-windows-dependencies.7z -C .\ext\kzgs\deps
     ```

     PCSX2 publishes this bundle on a rolling release and deletes the previous archive when it updates. If the download
     returns 404, the locked archive has been replaced: the lock must be moved to the new asset and the renderer
     retested. Do not substitute a different archive locally; the strict check rejects it.
   - FidelityFX SDK `v2.4.0`, the locked AMD shader toolchain, generated Vulkan shader headers, and miniz `3.1.2`
     provisioned for the source-built FSR 3 provider:

     ```powershell
     .\tools\scripts\provision_fidelityfx.ps1
     ```

3. Verify the dependency set:

   ```powershell
   python .\tools\scripts\verify_deps.py --strict
   ```

4. Extract `SCUS_974.02` from your own disc to a private location and set `KZ_GAME_ELF`:

   ```powershell
   $env:KZ_GAME_ELF = 'D:\private\SCUS_974.02'
   ```

5. Build PS2Recomp and provision the locked analysis/build tools:

   ```powershell
   .\tools\scripts\build_ps2recomp.bat
   .\tools\scripts\provision_analysis_tools.ps1
   .\tools\scripts\provision_ninja.ps1
   ```

6. Generate the private C++ tree:

   ```powershell
   python .\tools\scripts\regen.py --elf $env:KZ_GAME_ELF
   ```

   For a combined executable, generate the US tree first. To add `SCES-52893`, point `KZ_GAME_ELF` at `SCES_528.93`
   and run:

   ```powershell
   python .\tools\scripts\regen.py --pal --elf $env:KZ_GAME_ELF
   ```

   To add the six-language `SCES-52004` release, point `KZ_GAME_ELF` at `SCES_520.04` and run:

   ```powershell
   python .\tools\scripts\regen.py --eu --elf $env:KZ_GAME_ELF
   ```

   Missing `generated_pal\` or `generated_eu\` directories disable only their matching PAL executable.

7. Configure and build:

   ```powershell
   .\tools\scripts\cmake_preset.ps1 -Preset win-msvc-rel
   .\tools\scripts\cmake_preset.ps1 -Preset win-msvc-rel -Action build
   ```

   The executable is written to `build\win-msvc-rel\killzone.exe`.

8. Run `launch_launcher.bat`, choose the supported disc image, and configure the port. The launcher clears inherited
   automation variables before starting.

9. Optional: create a player folder under `dist\Killzone`:

   ```powershell
   .\tools\scripts\package.ps1
   ```

## Visual Studio Code

Open the repository root with `code .` and install the recommended CMake Tools, C/C++, and PowerShell extensions.
**Terminal > Run Build Task** invokes the default MSVC workflow. The `Killzone: Configure ...` and
`Killzone: Build ...` tasks use `tools\scripts\cmake_preset.ps1`, which locates CMake, loads the x64 Build Tools
environment, provisions the locked Ninja version, and invokes the checked preset.

The clang-cl task discovers LLVM from `KZ_LLVM_BIN` or prompts for its `bin` directory.

## Checked presets

From an x64 Build Tools shell, the wrapper commands are equivalent to:

```powershell
cmake --preset win-msvc-rel
cmake --build --preset win-msvc-rel

$env:KZ_LLVM_BIN = 'C:\Program Files\LLVM\bin'
cmake --preset win-clang-rel
cmake --build --preset win-clang-rel
```

Experimental local SDK adapters are independent, default-OFF targets. SDKs are neither downloaded nor discovered,
vendored, installed, or staged by these builds:

| Vendor | Enable target | Explicit SDK root | Declared SDK release |
|---|---|---|---|
| DLSS | `KZGS_BUILD_DLSS_PROVIDER=ON` | `KZGS_DLSS_SDK_DIR` | `KZGS_DLSS_SDK_VERSION` |
| XeSS | `KZGS_BUILD_XESS_PROVIDER=ON` | `KZGS_XESS_SDK_DIR` | `KZGS_XESS_SDK_VERSION` |

When enabled, both root and release are required; when disabled, their values are ignored. The release is a
developer declaration, not authentication. Each target must be built explicitly and is excluded from ordinary
builds and packages. [Local Vulkan vendor SDK adapters](vendor-upscalers.md) documents exact SDK layouts, configure
and build commands, license terms, and the lack of real SDK/GPU qualification. Neither target enables temporal
reconstruction.

Configuration verifies locked dependencies, the compiler, Ninja, and the private generated source tree before
dependency population. Useful environment overrides are:

| Variable | Purpose |
|---|---|
| `KZ_ROOT` | Repository root |
| `KZ_BUILD_ROOT` | Build output root |
| `KZ_VCVARS64` | Explicit `vcvars64.bat` |
| `KZ_CMAKE` | Explicit `cmake.exe` |
| `KZ_NINJA` | Explicit Ninja 1.13.2 executable |
| `KZ_LLVM_BIN` | LLVM `bin` directory |
| `KZ_GENERATED_DIR` | Private generated source directory |

Scripts that consume private inputs never search for them. Pass `-Iso` / `-Elf` or set `KZ_ISO` / `KZ_GAME_ELF`.

## Edit-build loop

Configure once with `-DKZ_DEV_LINK=ON` to disable identical-COMDAT folding and shorten development relinks:

```powershell
.\tools\scripts\vsenv.bat cmake --preset win-msvc-rel -DKZ_DEV_LINK=ON
```

Editing `src\` recompiles `kz_port` and relinks. Editing headers included by generated code, or changing the generated
function set, rebuilds the generated unity batches. Disable `KZ_DEV_LINK` for release builds.

The older `tools\scripts\build.bat RelWithDebInfo` workflow remains available but the checked presets are preferred.

## Generated-code provenance

Generated game code, the source executable, function maps, and regeneration logs remain private and ignored. The
committed `config\generated-manifest.json` contains only protected-content-safe hashes, counts, bounds, and hook
signatures.

After regeneration, run:

```powershell
python .\tools\scripts\verify_resume_table.py .\generated
python .\tools\scripts\inventory_generated.py --check
```

The inventory gate verifies that fixed guest hook addresses remain executable, dispatchable, signature-matched, and
uniquely resolvable. At the `ccd5adc` validation baseline it reported 35 pre-existing legacy hook-name failures,
also reproduced on the clean pre-upscaler baseline; it was **not a passing gate**. See the
[recorded validation](testing.md#upscaler-validation-baseline-2026-11-10).

## Deferred platform work

`macos-arm64` is an experimental Phase 0 preset for the renderer-free host boundary and portable VU interpreter. It
does not build the game or renderer and is not an active release target:

```sh
cmake --preset macos-arm64
cmake --build --preset macos-arm64
ctest --preset macos-arm64 --output-on-failure -R '^kzvu_interpreter_'
ctest --preset macos-arm64 --output-on-failure -R '^kz_host_(window|audio)_smoke$'
```

Windows cross-checks do not substitute for native AppleClang and CoreAudio acceptance.
