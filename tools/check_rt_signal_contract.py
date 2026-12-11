#!/usr/bin/env python3
"""Device-free source guards for T003's diagnostic units/ABI (not GPU correctness evidence).

Runtime unit, extent, validity-mask and readback checks are recorded separately in feature 003 verification.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import re


def compact(text: str) -> str:
    text = re.sub(r"/\*.*?\*/|//[^\n]*", "", text, flags=re.S)
    return re.sub(r"\s+", "", text)


def check(root: Path) -> list[tuple[str, bool]]:
    debug_text = (root / "shaders/pt_debug_quad.slang").read_text(encoding="utf-8")
    light_text = (root / "shaders/shader.light.slang").read_text(encoding="utf-8")
    lane = compact(debug_text.split("else if (mode == 24u)", 1)[1].split(
        "else if (mode >= SHARC_PAIR_MODE_FIRST", 1)[0])
    hdr = compact(light_text.split("float4 fragmentHdrMain", 1)[1].split(
        "float4 fragmentSkyboxMain", 1)[0])
    wanted = {"sceneDepth": 1, "gbuffer0": 2, "gbuffer1": 3, "rtgiResolved": 4,
              "rtReflResolved": 5, "rtDirectDiff": 6, "velocityTex": 7,
              "rtDirectSpec": 8, "sceneHdrColor": 9, "rtgiRaw": 13, "rtReflRaw": 14}
    bindings = {name: int(binding) for binding, name in re.findall(
        r"\[\[vk::binding\((\d+),\s*0\)\]\]\s*Texture2D<[^>]+>\s+(\w+)", debug_text)}
    return [
        ("diagnostic_binding_ABI", all(bindings.get(k) == v for k, v in wanted.items())),
        ("mode24_diffuse_E_to_material_Lo",
         "kD*irradiance*baseColor*(1.0/3.14159265359)*saturate(packed.a)" in lane
         and "kD=(1.0-fresnel)*(1.0-metallic)" in lane
         and "clamp(base.a,0.045,1.0)" in lane),
        ("mode24_traced_specular_unit_weight_and_mask",
         "dot(max(reflection.rgb,float3(0.0)),lumaWeights)" in lane
         and "reflection.a<0.0" in lane and "depth>0.0001" in lane
         and "(activeSignals&3u)!=3u" in lane),
        ("prequant_readback_scope",
         "termView==9||termView==12" in hdr and "termView==10||termView==13" in hdr
         and "if(termView>=11&&termView<=13){returnfloat4(max(hdrColor,0.0),shadowSignal);}" in hdr
         and hdr.index("termView>=11") < hdr.index("hdrStabilityLevels=32.0")),
        ("default_and_legacy_quantization_preserved",
         "hdrStabilityLevels=32.0" in hdr
         and "floor(log2(quantizableHdrColor)*hdrStabilityLevels+0.375)/hdrStabilityLevels" in hdr
         and "ptDebugToneMap" in debug_text and "toneMapACES" in light_text),
    ]


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    args = parser.parse_args()
    try:
        results = check(args.root)
    except (OSError, IndexError, ValueError) as error:
        print(f"FAIL: unavailable diagnostic contract source: {error}")
        return 1
    for name, ok in results:
        print(f"{'PASS' if ok else 'FAIL'} [{name}]")
    passed = sum(ok for _, ok in results)
    print(f"source diagnostic contracts: {passed}/{len(results)} (GPU checks are separate)")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
