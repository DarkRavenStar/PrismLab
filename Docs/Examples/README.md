# PrismLab examples

This page is for anyone who wants a ready material to open in the editor or compile from the command line.
The five files are in [Examples/](../../Examples).
They are self-contained MaterialX 1.39 OpenPBR material graphs.
Pair them with the bundled CC0 1.0 showcase assets in `Assets/` (`Studio.exr`, `ClearCoatCarPaint.glb`, `ToyCar.glb`, `FlightHelmet_1k.glb`).

## The examples

- [01_BrushedCopper.mtlx](../../Examples/01_BrushedCopper.mtlx):
  a procedural UV checkerboard blended with a metallic copper base colour.
- [02_GlossyCarPaint.mtlx](../../Examples/02_GlossyCarPaint.mtlx): metallic blue automotive paint (`base_metalness = 0.85`, low roughness).
- [03_EmissiveEnergyCore.mtlx](../../Examples/03_EmissiveEnergyCore.mtlx):
  a high-luminance HDR emissive surface for tone mapping and bloom testing.
- [04_MatteCeramic.mtlx](../../Examples/04_MatteCeramic.mtlx):
  a dielectric ceramic with IOR 1.52 and soft specular roughness.
- [05_ProceduralAnodizedMetal.mtlx](../../Examples/05_ProceduralAnodizedMetal.mtlx):
  a multi-node UV-scaled blend driving anodized metallic contrast.

## Open one in the editor

1. Build the editor and start it ([BUILDING.md](../BUILDING.md) and [RUNNING.md](../RUNNING.md)):

   ```sh
   ./Build/<PresetFolder>/Bin/<configuration>/PrismLabEditor --scene pbr
   ```

2. Choose **File > Import MaterialX...** and pick an example.

## Compile one on the command line

Replace `<PresetFolder>` with the build folder of your preset (for example `MSVC`) and `<configuration>` with its configuration (for example `Release`; the single-config presets build `Debug`):

```sh
./Build/<PresetFolder>/Bin/<configuration>/PrismLabCLI --import-mtlx Examples/02_GlossyCarPaint.mtlx --hlsl out.hlsl
```

This writes the compiled HLSL to `out.hlsl`.
