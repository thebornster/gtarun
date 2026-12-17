# Third-party notices

## Code

| Component | How it is used | Licence |
|---|---|---|
| [DXVK](https://github.com/doitsujin/dxvk), via the [generalsx-project macOS fork](https://github.com/generalsx-project/dxvk) | Git submodule in `third_party/dxvk`; built separately and loaded at run time | zlib/libpng (see `third_party/dxvk/LICENSE`) |
| [SDL3](https://github.com/libsdl-org/SDL) | Linked; Homebrew build or an optional local build | zlib |
| [LLVM](https://llvm.org) | Linked; JIT and code generation | Apache 2.0 with LLVM exceptions |
| [Zydis](https://github.com/zyantific/zydis) and [Zycore](https://github.com/zyantific/zycore-c) | Linked; x86 decoding | MIT |
| [Unicorn](https://www.unicorn-engine.org) | Linked; fallback interpreter and verification | GPL-2.0 |
| [MoltenVK](https://github.com/KhronosGroup/MoltenVK) and the [Vulkan loader](https://github.com/KhronosGroup/Vulkan-Loader) | Loaded at run time | Apache 2.0 |

None of these are vendored in this repository. Unicorn is GPL-2.0: anyone distributing a built `gtarun` binary must meet the GPL's terms.

## Data used by `tools/tehran/`

The scripts read data that is not included in this repository:

- **Map data © [OpenStreetMap](https://www.openstreetmap.org/copyright) contributors**, available under the [Open Database License (ODbL)](https://opendatacommons.org/licenses/odbl/). Anything generated from it must keep this attribution, and if you share a derived database it must stay under the ODbL.
- **Elevation data** from the [Open-Meteo](https://open-meteo.com) elevation API, licensed [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/). It is based on the [Copernicus DEM](https://spacedata.copernicus.eu/collections/copernicus-digital-elevation-model) (© DLR e.V. 2010–2014 and © Airbus Defence and Space GmbH 2014–2018, provided under COPERNICUS by the European Union and ESA).
- **Satellite imagery** from Esri World Imagery and Esri Wayback, used locally for reference. It is not included, and its terms do not allow redistributing it.

## Game

Grand Theft Auto: San Andreas is © Rockstar Games / Take-Two Interactive. No part of the game is included.
