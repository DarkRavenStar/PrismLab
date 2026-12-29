# Tools/SheenAlbedoTable.py
# Prints the directional albedo table of the KHR_materials_sheen lobe that Source/Render/Shaders/PBRLighting.hlsli embeds
# (SHEEN_ALBEDO), and checks that the shader's copy matches.
"""Usage:
  python -I Tools/SheenAlbedoTable.py           print the table as HLSL (paste it over SHEEN_ALBEDO)
  python -I Tools/SheenAlbedoTable.py --check   exit 1 when PBRLighting.hlsli holds other values (rounded to 4 decimals)

The sheen lobe is the one of the KHR_materials_sheen specification and the Khronos glTF sample viewer: the "Charlie"
distribution (Estevez and Kulla, "Production Friendly Microfacet Sheen BRDF", Sony Imageworks 2017) with the visibility of
their Lambda fit, f = sheenColor * D(h) * V(l, v). Its directional albedo

    E(cos theta_v, r) = integral over the hemisphere of D(h) V(l, v) (n . l) dl          (sheen colour 1)

is the share of the light the sheen layer reflects, which the shader uses twice: the layers below get
(1 - max(sheenColor) * E) of the light (albedo scaling, energy conservation), and the image based sheen is the environment
times sheenColor * E. The table has SIZE x SIZE entries: row = sheen roughness r, column = cos theta_v, both 0..1 in equal
steps; the shader interpolates bilinearly. Takes about a minute (a 2D midpoint sum per entry, pure Python).
"""

import math
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SHADER = ROOT / "Source" / "Render" / "Shaders" / "PBRLighting.hlsli"
SIZE = 16  # entries per axis; matches SHEEN_ALBEDO_SIZE in the shader
THETA_STEPS = 192  # midpoint steps of the light's polar angle
PHI_STEPS = 96  # midpoint steps of its azimuth over [0, pi] (the lobe is symmetric in phi)
MIN_ROUGHNESS = 0.07  # the shader clamps the sheen roughness to this (alpha >= 0.0049): below it the lobe is a spike
MIN_COSINE = 1e-3  # cos theta_v of the first column (grazing view), as the shader clamps it


def lerp(a, b, t):
    return a + (b - a) * t


def lambda_helper(x, alpha):
    t = (1.0 - alpha) * (1.0 - alpha)
    a, b, c = lerp(21.5473, 25.3245, t), lerp(3.82987, 3.32435, t), lerp(0.19823, 0.16801, t)
    d, e = lerp(-1.97760, -1.27393, t), lerp(-4.32054, -4.85967, t)

    return a / (1.0 + b * x**c) + d * x + e


def lambda_sheen(cosine, alpha):
    if cosine < 0.5:
        return math.exp(lambda_helper(cosine, alpha))

    return math.exp(2.0 * lambda_helper(0.5, alpha) - lambda_helper(1.0 - cosine, alpha))


def albedo(cos_view, roughness):
    """E(cos theta_v, r): a midpoint sum over the light's hemisphere (pure Python: Tools run with `python -I`)."""

    alpha = max(roughness, MIN_ROUGHNESS) ** 2
    sin_view = math.sqrt(max(0.0, 1.0 - cos_view * cos_view))
    lambda_view = lambda_sheen(cos_view, alpha)
    theta_step = 0.5 * math.pi / THETA_STEPS
    phi_step = math.pi / PHI_STEPS
    cos_phis = [math.cos((j + 0.5) * phi_step) for j in range(PHI_STEPS)]
    total = 0.0

    for i in range(THETA_STEPS):
        theta = (i + 0.5) * theta_step
        cos_light, sin_light = math.cos(theta), math.sin(theta)
        visibility = 1.0 / ((1.0 + lambda_view + lambda_sheen(cos_light, alpha)) * (4.0 * cos_view * cos_light))
        weight = min(visibility, 1.0) * cos_light * sin_light

        for cos_phi in cos_phis:
            # h = normalize(l + v); only its z and length matter
            hx, hz = sin_light * cos_phi + sin_view, cos_light + cos_view
            hy_squared = (sin_light * sin_light) * (1.0 - cos_phi * cos_phi)
            length_squared = hx * hx + hy_squared + hz * hz
            sin_half_squared = max(1.0 - hz * hz / length_squared, 0.0)
            distribution = (2.0 + 1.0 / alpha) * sin_half_squared ** (0.5 / alpha) / (2.0 * math.pi)
            total += distribution * weight

    return 2.0 * total * theta_step * phi_step  # x 2: phi over [pi, 2 pi] mirrors [0, pi]


def table():
    rows = []

    for row in range(SIZE):
        roughness = row / (SIZE - 1)
        # at most 1: at grazing view the clamped visibility of the fit overshoots, and a layer reflects at most all the light
        rows.append([min(albedo(max(column / (SIZE - 1), MIN_COSINE), roughness), 1.0) for column in range(SIZE)])

    return rows


def as_hlsl(rows):
    lines = [f"static const float SHEEN_ALBEDO[{SIZE * SIZE}] =", "{"]

    for row, values in enumerate(rows):
        lines.append("\t" + ", ".join(f"{v:.4f}" for v in values) + f",  // r = {row / (SIZE - 1):.3f}")

    lines.append("};")

    return "\n".join(lines)


def shader_values():
    text = SHADER.read_text(encoding="utf-8")
    match = re.search(r"static const float SHEEN_ALBEDO\[\d+\] =\s*\{(.*?)\};", text, re.S)

    if match is None:
        return None

    body = re.sub(r"//[^\n]*", "", match.group(1))

    return [float(v) for v in body.replace("\n", " ").split(",") if v.strip()]


def main():
    rows = table()

    if sys.argv[1:] == ["--check"]:
        expected = [round(v, 4) for values in rows for v in values]
        found = shader_values()

        if found is None or len(found) != len(expected):
            print(f"{SHADER}: no SHEEN_ALBEDO table of {SIZE * SIZE} values")

            return 1

        worst = max(abs(a - b) for a, b in zip(found, expected))
        print(f"SHEEN_ALBEDO: {len(found)} values, largest difference {worst:.5f}")

        return 0 if worst <= 1e-4 else 1

    print(as_hlsl(rows))

    return 0


if __name__ == "__main__":
    sys.exit(main())
