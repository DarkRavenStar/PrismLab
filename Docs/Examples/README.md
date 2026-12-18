# PrismLab Examples

Self-contained MaterialX 1.39 OpenPBR material graphs ready to open in the editor (`File > Import MaterialX...`) or compile on the command line (`prismlab_cli --import-mtlx`).
Pair them with the bundled CC0 1.0 showcase assets in `Assets/` (`studio.exr`, `ClearCoatCarPaint.glb`, `ToyCar.glb`, `FlightHelmet_1k.glb`).

| Example | What it demonstrates |
|---|---|
| [01_brushed_copper.mtlx](../../Examples/01_brushed_copper.mtlx) | Procedural UV checkerboard blended with metallic copper base colour |
| [02_clearcoat_carpaint.mtlx](../../Examples/02_clearcoat_carpaint.mtlx) | Metallic blue automotive paint (`base_metalness = 0.85`, low roughness) |
| [03_emissive_energy_core.mtlx](../../Examples/03_emissive_energy_core.mtlx) | High-luminance HDR emissive surface for tone mapping and bloom testing |
| [04_matte_ceramic.mtlx](../../Examples/04_matte_ceramic.mtlx) | Dielectric ceramic with IOR 1.52 and soft specular roughness |
| [05_procedural_anodized_metal.mtlx](../../Examples/05_procedural_anodized_metal.mtlx) | Multi-node UV-scaled blend driving anodized metallic contrast |

## Quick try

Compile any example to HLSL on the command line (replace `<preset>` with the preset you built, for example `msvc`; see [BUILDING.md](../BUILDING.md#what-a-build-produces)):

```sh
./build/<preset>/bin/Release/prismlab_cli --import-mtlx Examples/02_clearcoat_carpaint.mtlx --hlsl out.hlsl
```

Or launch the editor and import from **File > Import MaterialX...**:

```sh
./build/<preset>/bin/Release/prismlab_editor --scene pbr
```
