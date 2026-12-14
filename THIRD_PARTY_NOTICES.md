# Third-Party Open-Source Notices

PLyx (`org.plyx.runtime`) combines original first-party host/platform code (licensed under [MIT](LICENSE)) with the following upstream open-source projects. Release binaries that include GPL/LGPL components provide full build recipes and patches in this repository so corresponding source code can be reproduced directly from the pinned upstream commits below.

| Component | Upstream Repository | Pinned Commit | License | PLyx Patches / Build Recipe |
|---|---|---|---|---|
| **Mesa Turnip** (`libvulkan_freedreno.so`) | <https://gitlab.freedesktop.org/mesa/mesa> | `34f66dd` | MIT (with Apache-2.0 / SGI-B-2.0 portions) | `runtime/turnip/patches/` & `runtime/turnip/` |
| **xrizer** (`vrclient.so`) | <https://github.com/Supreeeme/xrizer> | `a6c27cc` | GPL-3.0-only | `runtime/openvr/patches/` & `runtime/openvr/` |
| **gbe_fork** (`libsteam_api.so`) | <https://github.com/Detanup01/gbe_fork> | `e7d3b8e` | LGPL-3.0-only | `runtime/steam/` |
| **Khronos OpenXR-SDK** (`libopenxr_loader.so`) | <https://github.com/KhronosGroup/OpenXR-SDK> | `24a1f2b` | Apache-2.0 | `android/` |

## Corresponding Source & Copyleft Compliance

- **xrizer (GPL-3.0)** and **gbe_fork (LGPL-3.0)**: Both are built from their public upstream Git repositories at the exact commits listed above, with all PLyx modifications stored as plain-text patches and build scripts in `runtime/openvr/` and `runtime/steam/`. See [docs/BUILDING.md](docs/BUILDING.md) for full reproduction instructions.
- **No Proprietary Game Assets**: Neither this repository nor any PLyx release APK contains any Valve game assets, binaries, textures, audio, or copyrighted logos. Users must supply their own legal Steam ARM64 *Half-Life: Alyx* depots (AppID `546560`).

## Trademark & Non-Affiliation Notice

PLyx is an independent, community-developed open-source project and is **not affiliated with, endorsed by, or sponsored by Valve Corporation or PICO / ByteDance**. *Half-Life: Alyx*, *Source 2*, and *Steam* are trademarks or registered trademarks of Valve Corporation. *PICO* and *PICO Space Pro* are trademarks of their respective owners.
