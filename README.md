# RE Engine FSR 2 -> OptiScaler Bridge (RE2, RE3, RE4, RE7, Village & DMC5)

## Universal ASI installation

OptiClick can install the universal bridge automatically through its plugin
installer. For manual installation, extract the two files from
`REUpscalerBridge.zip` directly into `<game>/OptiScaler/plugins/`.

The ZIP contains `REUpscalerBridge.asi` and `ffx_fsr2_api_x64.dll` at its root.

Install stock OptiScaler V10 using its normal early ASI loading. Do not rename
the ASI with a `-LoadLate` suffix. Enable the FSR2 input in OptiScaler and set
`OverlayMenu=true`. If using frame generation, retain the existing
`FGInput=Upscaler` setting. Select the desired upscaler in OptiScaler.
REFramework can remain installed for other mods.

| Game | In-game trigger |
| --- | --- |
| RE2, RE3, RE7, RE8 | FSR 1.0 on, DX12 |
| RE4 | FSR 2 on, DX12 |
| DMC5 | DX12 and Image Quality below 100% |

For an upgrade, close the game and identify the old bridge by its
`re[game]_fsr2_bridge.dll` or `dmc5_fsr2_bridge.dll` in the game root or
`reframework/plugins`, and the old root `ffx_fsr2_api_x64.dll`. Remove only
files confirmed to belong to the old bridge. A standalone `version.dll` may
belong to another mod, so verify its origin before removing it. Keep
`dinput8.dll`, unrelated `version.dll` files and other mods. Also check for
RE4DLSS before installing. The universal bridge skips confirmed conflicts.

For diagnostics, create `<game>_fsr2_bridge_log_enable.txt` beside the
executable, using `re2`, `re3`, `re4`, `re7`, `re8` or `dmc5` as
`<game>`. Alternatively set `<GAME>_FSR2_BRIDGE_LOG=1`. Logs are written
beside the executable. In RE4, look for device observation, all four compute
pipeline recognitions, the sibling shim path and a successful dispatch.

To remove the universal bridge, close the game and delete the two files listed
above. Keep OptiScaler and REFramework if you still use them. The legacy
installation instructions below apply to the original per-game builds.

The MIT notices for this project and Microsoft Detours are embedded in the
universal binaries. See [LICENSE](LICENSE) and the
[Detours license](https://github.com/microsoft/Detours/blob/main/LICENSE.md).

Bring **native DLSS, XeSS, FSR 3/4, and Frame Generation** to **Resident Evil 2 Remake**, **Resident Evil 3 Remake**, **Resident Evil 4 Remake**, **Resident Evil 7 Biohazard (DX12)**, **Resident Evil Village (RE8)**, and **Devil May Cry 5 (DX12)** using **official, unmodified [OptiScaler](https://github.com/optiscaler/OptiScaler)** — with a **razor-sharp HUD**, **Linear HDR pre-tonemapping upscaling**, and **virtually zero CPU overhead**.

## Highlights
- **Crisp, untouched HUD/UI:** Upscales *before* ToneMapping and HUD rendering, so menus, subtitles, and post-processing effects render at native display resolution.
- **Automatic texture Mipmap LOD Bias:** Automatically applies the exact $\log_2(\text{renderWidth}/\text{displayWidth})$ mipmap LOD bias to 3D scene texture samplers in RE2, RE3, RE7, RE8, and DMC5 (RE4 already calculates it natively for FSR 2), keeping textures sharp at any resolution without manual `MipmapBiasOverride` tuning in OptiScaler.
- **Near-native performance:** Hooks directly into RE Engine's render pipeline with virtually zero CPU overhead compared to the unmodded game.
- **Works with official OptiScaler:** No custom OptiScaler fork required — drop in official `v0.9.5-final` or `v10 Nightly` (including FSR, XeSS, and DLSS Frame Generation).
- **Flexible installation:** Works **standalone** (no REFramework needed), as a **REFramework plugin**, or **standalone side-by-side with REFramework**.

---

## Supported Games
| Game | In-Game Trigger | Pipeline Point | Status |
|---|---|---|---|
| **Resident Evil 4 Remake** (DX12) | **FSR 2** ON (Quality / Balanced / Performance / Ultra Perf.) | Native FSR 2 pass (Pre-ToneMapping Linear HDR) | Verified |
| **Resident Evil 2 Remake** (DX12) | **FSR 1.0** ON (Ultra Quality / Quality / Balanced / Performance) | Native dormant DLSS pass (Pre-ToneMapping Linear HDR) + auto MipLODBias | Verified |
| **Resident Evil 3 Remake** (DX12) | **FSR 1.0** ON (Ultra Quality / Quality / Balanced / Performance) | Native dormant DLSS pass (Pre-ToneMapping Linear HDR) + auto MipLODBias | Verified |
| **Resident Evil 7 Biohazard** (DX12) | **FSR 1.0** ON (Ultra Quality / Quality / Balanced / Performance) | Native dormant DLSS pass (Pre-ToneMapping Linear HDR) + auto MipLODBias | Verified |
| **Resident Evil Village (RE8)** (DX12) | **FSR 1.0** ON (Ultra Quality / Quality / Balanced / Performance) | Native FSR 1.0 pass replaced directly (Pre-ToneMapping Linear HDR) + auto MipLODBias | Verified |
| **Devil May Cry 5** (DX12) | **Image Quality** `< 100%` (Ultra Perf. / Perf. / Balanced / Quality / Ultra Quality) | Pre-Bloom & Pre-ToneMapping Linear HDR + native-res Bloom/ToneMapping + auto MipLODBias | Verified |

---

## Requirements
- **Resident Evil 4 Remake**, **Resident Evil 2 Remake**, **Resident Evil 3 Remake**, **Resident Evil 7 Biohazard**, **Resident Evil Village**, or **Devil May Cry 5** (Steam, DirectX 12).
- **Official [OptiScaler](https://github.com/optiscaler/OptiScaler/releases)** (`v0.9.5-final` recommended for best FPS, or [`v10 Nightly`](https://github.com/optiscaler/OptiScaler-nightly/releases) for DLSS Frame Generation).
- **DLSS DLL (`nvngx_dlss.dll`):** OptiScaler does **not** bundle NVIDIA's DLSS DLL. To use DLSS, download `nvngx_dlss.dll` (e.g., from TechPowerUp or another DLSS game) and place it next to `re4.exe` / `re2.exe` / `re3.exe` / `re7.exe` / `re8.exe` / `DevilMayCry5.exe`.  
  *(For DLSS Frame Generation on OptiScaler v10 Nightly, also run `OptiScaler/Streamlined_fetcher_windows.bat` and place `nvngx_dlssg.dll` next to the game executable.)*

---

## Maintainer releases

In GitHub Actions, open **Build Release x64** → **Run workflow**, select
**main**, enter a new tag such as `v1.0.0`, and select **Run workflow**.
The workflow builds and tests the selected commit and publishes the validated
universal ZIP after success. Pushes and pull requests only build and test.

## Upstream-only legacy installation instructions

The per-game packages described below refer to upstream releases. This
repository publishes the universal ZIP described above.

## Installation — Resident Evil 4 Remake

### Option A — Standalone (Easiest — works with or without REFramework)
1. Install official **OptiScaler** into your RE4 folder as **`dxgi.dll`** and set **`OverlayMenu=true`** in `OptiScaler.ini` *(plus `Dx12Upscaler=dlss` if you want DLSS)*.
   > **Important:** **`OverlayMenu=true` is required for RE4!** Official OptiScaler has a built-in `OldOverlayMenu` quirk for `re4.exe` that treats `OverlayMenu=auto` as `false` and tries to draw the old menu onto RE4's upscaler output texture, causing `DXGI_ERROR_DEVICE_HUNG`.
2. Download **`RE4-FSR2-OptiScaler-Bridge-Standalone.zip`** from Releases and extract all 3 files next to `re4.exe`:
   - `ffx_fsr2_api_x64.dll`
   - `re4_fsr2_bridge.dll`
   - `version.dll`
3. Launch the game and turn **FSR 2** ON in RE4's Graphics settings. Press **Insert** to open the OptiScaler menu.

### Option B — REFramework Plugin
1. Install official **OptiScaler** (`dxgi.dll`) with **`OverlayMenu=true`** in `OptiScaler.ini`, and a current **REFramework Nightly** (`dinput8.dll`) into your RE4 folder.
2. Download **`RE4-FSR2-OptiScaler-Bridge-REFramework.zip`** from Releases and extract it into the RE4 root folder:
   - `ffx_fsr2_api_x64.dll` -> RE4 root folder
   - `reframework\plugins\re4_fsr2_bridge.dll` -> REFramework plugins folder
3. Launch the game and turn **FSR 2** ON in RE4's Graphics settings.

---

## Installation — Resident Evil 2, Resident Evil 3, Resident Evil 7 & Resident Evil Village (DX12)

### Option A — Standalone (Recommended)
1. Install official **OptiScaler** into your game folder as **`dxgi.dll`** and configure `OptiScaler.ini`:
   - `OverlayMenu=true`
   - `Dx12Upscaler=dlss` *(or `xess` / `fsr31`)*
   - **`ManualInputPolling=true`** *(under `[Hotfix]` — required on OptiScaler `v0.9.5-final` so `Insert` opens the menu; not needed on `v10 Nightly`)*
   - Leave `MipmapBiasOverride=auto` and `MipmapBiasOverrideAll=auto` *(the bridge automatically applies the exact $\log_2(\text{renderWidth}/\text{displayWidth})$ mipmap LOD bias to 3D scene samplers only)*.
2. Download the Standalone zip for your game from Releases and extract all 3 files next to `re2.exe`, `re3.exe`, `re7.exe`, or `re8.exe`:
   - **RE2 (`RE2-FSR2-OptiScaler-Bridge-Standalone.zip`):** `ffx_fsr2_api_x64.dll`, `re2_fsr2_bridge.dll`, `version.dll`
   - **RE3 (`RE3-FSR2-OptiScaler-Bridge-Standalone.zip`):** `ffx_fsr2_api_x64.dll`, `re3_fsr2_bridge.dll`, `version.dll`
   - **RE7 (`RE7-FSR2-OptiScaler-Bridge-Standalone.zip`):** `ffx_fsr2_api_x64.dll`, `re7_fsr2_bridge.dll`, `version.dll`
   - **RE8 (`RE8-FSR2-OptiScaler-Bridge-Standalone.zip`):** `ffx_fsr2_api_x64.dll`, `re8_fsr2_bridge.dll`, `version.dll`
3. Launch the game and turn **FSR 1.0** ON in Graphics settings (Quality, Balanced, Performance, or Ultra Quality). Press **Insert** to open the OptiScaler menu.

### Option B — REFramework Plugin
1. Install official **OptiScaler** (`dxgi.dll`) with the `OptiScaler.ini` settings above, plus **REFramework Nightly** (`dinput8.dll`) in your game folder.
2. Download the REFramework zip for your game (`RE2` / `RE3` / `RE7` / `RE8`) from Releases and extract it into the game root folder:
   - `ffx_fsr2_api_x64.dll` -> game root folder
   - `reframework\plugins\re2_fsr2_bridge.dll` (or `re3` / `re7` / `re8`) -> REFramework plugins folder
3. Launch the game and turn **FSR 1.0** ON in Graphics settings.

> **Tip:** Both REFramework and OptiScaler use the `Insert` key by default. You can rebind either menu key in their settings.

---

## Installation — Devil May Cry 5 (DX12)

### Option A — Standalone (Recommended)
1. Make sure DMC5 is running in **DirectX 12** (`TargetPlatform=DirectX12` in `dmc5config.ini`).
2. Install official **OptiScaler** into your DMC5 folder as **`dxgi.dll`** and configure `OptiScaler.ini`:
   - `OverlayMenu=true`
   - `Dx12Upscaler=dlss` *(or `xess` / `fsr31`)*
   - Leave `MipmapBiasOverride=auto` and `MipmapBiasOverrideAll=auto` *(the bridge automatically applies the exact $\log_2(\text{renderWidth}/\text{displayWidth})$ mipmap LOD bias to 3D scene samplers only)*.
3. Download **`DMC5-FSR2-OptiScaler-Bridge-Standalone.zip`** from Releases and extract all 3 files next to `DevilMayCry5.exe`:
   - `ffx_fsr2_api_x64.dll`
   - `dmc5_fsr2_bridge.dll`
   - `version.dll`
4. Launch the game and set **Image Quality** in Graphics settings to one of the localized upscaler presets (all 12 game languages supported):
   | Original Slot | Menu Label | Internal Scale | Example @ 1080p | Auto MipLODBias |
   |---|---|---|---|---|
   | `50%` | **Ultra Performance** | `33.3%` (`1/3.0`) | `640×360` | `-1.585` |
   | `60%` | **Performance** | `50.0%` (`1/2.0`) | `960×540` | `-1.000` |
   | `70%` | **Balanced** | `58.8%` (`1/1.7`) | `1129×635` | `-0.766` |
   | `80%` | **Quality** | `66.7%` (`1/1.5`) | `1280×720` | `-0.585` |
   | `90%` | **Ultra Quality** | `76.9%` (`1/1.3`) | `1476×830` | `-0.379` |
   | `100%`+ | `100%`..`200%` | Native / Supersampling (upscaler off) | `1920×1080`+ | `0.000` |
   *(Optional: create `dmc5_fsr2_bridge.ini` with `[Scaling] ImageQualityPercent=33..99` to use any custom percentage.)*

### Option B — REFramework Plugin
1. Install official **OptiScaler** (`dxgi.dll`) with the `OptiScaler.ini` settings above, plus **REFramework Nightly** (`dinput8.dll`) in your DMC5 folder.
2. Download **`DMC5-FSR2-OptiScaler-Bridge-REFramework.zip`** from Releases and extract it into the DMC5 root folder:
   - `ffx_fsr2_api_x64.dll` -> DMC5 root folder
   - `reframework\plugins\dmc5_fsr2_bridge.dll` -> REFramework plugins folder
3. Launch the game and select any upscaler preset under **Image Quality** in Graphics settings.

---

## Tested Setups
- **RE4 Remake:** Standalone + OptiScaler `v0.9.5-final` (DLSS) & `v10 Nightly` (DLSS + DLSS FG), REFramework plugin, and Standalone side-by-side with REFramework.
- **RE2 Remake (DX12):** Standalone + OptiScaler `v0.9.5-final` (DLSS + FSR/XeSS FG) & `v10 Nightly` (DLSS + DLSS FG).
- **RE3 Remake (DX12):** Standalone + OptiScaler `v0.9.5-final` (DLSS) & `v10 Nightly` (DLSS + DLSS FG).
- **RE7 Biohazard (DX12):** Standalone + OptiScaler `v0.9.5-final` (DLSS) & `v10 Nightly` (DLSS + DLSS FG).
- **RE Village (RE8, DX12):** Standalone + OptiScaler `v0.9.5-final` (DLSS) & `v10 Nightly` (DLSS + DLSS FG).
- **Devil May Cry 5 (DX12):** Standalone + OptiScaler `v10 Nightly` (DLSS Preset K/L + DLSS FG, FSR 3.1, XeSS).

---

## Troubleshooting & Logging
Logging is **disabled by default** so it never affects FPS.  
To generate a diagnostic log in the game folder:
- **RE4:** Create an empty file named **`re4_fsr2_bridge_log_enable.txt`** next to `re4.exe` (or set `RE4_FSR2_BRIDGE_LOG=1`).
- **RE2:** Create an empty file named **`re2_fsr2_bridge_log_enable.txt`** next to `re2.exe` (or set `RE2_FSR2_BRIDGE_LOG=1`).
- **RE3:** Create an empty file named **`re3_fsr2_bridge_log_enable.txt`** next to `re3.exe` (or set `RE3_FSR2_BRIDGE_LOG=1`).
- **RE7:** Create an empty file named **`re7_fsr2_bridge_log_enable.txt`** next to `re7.exe` (or set `RE7_FSR2_BRIDGE_LOG=1`).
- **RE8:** Create an empty file named **`re8_fsr2_bridge_log_enable.txt`** next to `re8.exe` (or set `RE8_FSR2_BRIDGE_LOG=1`).
- **DMC5:** Create an empty file named **`dmc5_fsr2_bridge_log_enable.txt`** next to `DevilMayCry5.exe` (or set `DMC5_FSR2_BRIDGE_LOG=1`).

---

<details>
<summary><b>How it works & Technical Docs</b></summary>

All supported games compile their upscaling pipelines directly into the game executable with no external FSR 2 DLL, so official OptiScaler cannot detect them on its own.

- **RE4 Remake** already has a native FSR 2 pass; the bridge hooks it directly and forwards its live D3D12 textures and camera parameters to official OptiScaler via `ffx_fsr2_api_x64.dll`.
- **RE2, RE3 & RE7 (DX12 Next-Gen)** only expose FSR 1.0 in the menu, but retain a dormant pre-ToneMapping Linear HDR DLSS path in the engine. All three share a common `re_dx12` bridge core (`GameProfile`) that activates that Linear HDR path, converts and unjitters the velocity buffer on the GPU (`R16G16B16A16_SNORM -> R16G16_FLOAT`), expands camera jitter to the full `[-0.5, +0.5]` pixel Halton(2, 3) range, fixes two dormant engine bugs, applies automatic $\log_2(\text{rw}/\text{dw})$ texture MipLODBias to 3D scene samplers, and exposes standard FSR 2 inputs to official OptiScaler.
- **RE Village (RE8)** already places its native FSR 1.0 pass (EASU + RCAS) before ToneMapping in Linear HDR (`R11G11B10_FLOAT`). The bridge hooks the EASU/RCAS setup functions, disables native TAA, expands camera jitter to `[-0.5, +0.5]` pixels, unjitters velocity on the GPU, skips the native EASU/RCAS dispatches on `ID3D12GraphicsCommandList::Dispatch`, applies automatic $\log_2(\text{rw}/\text{dw})$ texture MipLODBias to 3D scene samplers, and evaluates official OptiScaler directly into the Linear HDR output texture.
- **Devil May Cry 5 (DX12)** has no native FSR/DLSS pass and runs Bloom, ToneMapping (with Lens Distortion), and FXAA at internal resolution before a final bilinear `CopyImageWithDepth` upscale. The bridge disables native TAA and post-ToneMapping FXAA, expands camera jitter to `[-0.5, +0.5]` pixels, converts and unjitters `.yz` velocity channels on the GPU via hardware SRV swizzle, defers both `BloomComposite` and `ToneMapping` to run at native display resolution *after* OptiScaler (preserving 100% of Lens Distortion, Chromatic Aberration, Film Grain, and Color Grading), feeds temporally stabilized clean HDR into `BloomExtract` to eliminate bloom flicker, applies automatic $\log_2(\text{rw}/\text{dw})$ texture MipLODBias to 3D scene samplers, and maps/localizes the `50%..90%` Image Quality slots to standard upscaler presets across all 12 game languages.

For full technical walkthroughs, see:
- [RE4 Architecture & How It Works](docs/ARCHITECTURE.md)
- [RE4 Engine Internals Reference](docs/RE4_INTERNALS.md)
- [RE2 / RE3 / RE7 Architecture & Technical Guide](docs/RE2_ARCHITECTURE.md)
- [RE2 / RE3 / RE7 Engine Internals Reference](docs/RE2_RE3_INTERNALS.md)
- [RE Village (RE8) Engine Internals Reference](docs/RE8_INTERNALS.md)
- [Devil May Cry 5 Engine Internals Reference](docs/DMC5_INTERNALS.md)

</details>

---

## Building from Source (Windows x64 / MSVC)
Microsoft Detours is downloaded automatically by CMake via `FetchContent`:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

## License
[MIT](LICENSE) — uses [Microsoft Detours](https://github.com/microsoft/Detours) (MIT License).
