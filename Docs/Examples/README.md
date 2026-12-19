# PrismLab examples

This page is for anyone who wants a ready material to open in the editor or compile from the command line.
The five files are in [Examples/](../../Examples).
They are self-contained MaterialX 1.39 OpenPBR material graphs.
Pair them with the bundled CC0 1.0 showcase assets in `Assets/` (`studio.exr`, `ClearCoatCarPaint.glb`, `ToyCar.glb`, `FlightHelmet_1k.glb`).

## The examples

- [01_brushed_copper.mtlx](../../Examples/01_brushed_copper.mtlx):
  a procedural UV checkerboard blended with a metallic copper base colour.
- [02_clearcoat_carpaint.mtlx](../../Examples/02_clearcoat_carpaint.mtlx): metallic blue automotive paint (`base_metalness = 0.85`, low roughness).
- [03_emissive_energy_core.mtlx](../../Examples/03_emissive_energy_core.mtlx):
  a high-luminance HDR emissive surface for tone mapping and bloom testing.
- [04_matte_ceramic.mtlx](../../Examples/04_matte_ceramic.mtlx):
  a dielectric ceramic with IOR 1.52 and soft specular roughness.
- [05_procedural_anodized_metal.mtlx](../../Examples/05_procedural_anodized_metal.mtlx):
  a multi-node UV-scaled blend driving anodized metallic contrast.

## Open one in the editor

1. Build the editor and start it ([BUILDING.md](../BUILDING.md) and [RUNNING.md](../RUNNING.md)):

   ```sh
   ./build/<preset>/bin/<configuration>/prismlab_editor --scene pbr
   ```

2. Choose **File > Import MaterialX...** and pick an example.

## Compile one on the command line

Replace `<preset>` with the preset you built (for example `msvc`) and `<configuration>` with its configuration (for example `Release`; the single-config presets build `Debug`):

```sh
./build/<preset>/bin/<configuration>/prismlab_cli --import-mtlx Examples/02_clearcoat_carpaint.mtlx --hlsl out.hlsl
```

This writes the compiled HLSL to `out.hlsl`.
