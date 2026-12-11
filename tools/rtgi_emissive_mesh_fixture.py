#!/usr/bin/env python3
"""CPU-only, readonly-source two-node emissive event fixtures (not GPU evidence).

The matching MGIP_EMISSIVE_MESH_SCRIPT=60,140 editor hook translates only node1
by +2mX, then zeros material1 emission. Never substitute MGIP_LIGHT_SCRIPT.
All generated inputs must live under /tmp, not the asset/reference directories.
"""
from __future__ import annotations

import argparse
import base64
import copy
import hashlib
import json
from pathlib import Path
import struct
import sys

FILENAME = "emissive_mesh_room.gltf"
STATES = ("A", "B", "off", "B-baked")


def fixtures(source: Path) -> tuple[dict, dict]:
    """Preserve original winding/indices/materials; split room and panel nodes."""
    root = json.loads(source.read_text())
    if (len(root.get("meshes", [])) != 1 or len(root["meshes"][0]["primitives"]) != 2
            or len(root.get("materials", [])) != 2 or root.get("nodes") != [{"mesh": 0, "name": "EmitRoom"}]):
        raise ValueError("expected the unmodified single-node/two-material emitter room")
    wall, panel = copy.deepcopy(root["meshes"][0]["primitives"])
    if wall["material"] != 0 or panel["material"] != 1:
        raise ValueError("expected room material0 and panel material1")
    root["meshes"] = [{"name": "RoomSurface", "primitives": [wall]},
                      {"name": "MovableEmissivePanel", "primitives": [panel]}]
    root["nodes"] = [{"name": "RoomSurface", "mesh": 0}, {"name": "MovableEmissivePanel", "mesh": 1}]
    root["scenes"][0]["nodes"] = [0, 1]
    if len(root["buffers"]) != 1 or not root["buffers"][0]["uri"].startswith("data:application/octet-stream;base64,"):
        raise ValueError("fixture requires the existing embedded buffer")
    raw = base64.b64decode(root["buffers"][0]["uri"].split(",", 1)[1], validate=True)
    a = root["accessors"][panel["attributes"]["POSITION"]]
    view = root["bufferViews"][a["bufferView"]]
    if a["componentType"] != 5126 or a["type"] != "VEC3" or "byteStride" in view:
        raise ValueError("expected packed float32 positions")
    offset = view.get("byteOffset", 0) + a.get("byteOffset", 0)
    positions = list(struct.iter_unpack("<3f", raw[offset:offset + a["count"] * 12]))
    ia = root["accessors"][panel["indices"]]
    iv = root["bufferViews"][ia["bufferView"]]
    fmt = {5123: "H", 5125: "I"}[ia["componentType"]]
    indices = struct.unpack_from("<" + str(ia["count"]) + fmt, raw, iv.get("byteOffset", 0) + ia.get("byteOffset", 0))
    if len(indices) != 384 or max(indices) >= len(positions):
        raise ValueError("expected the original 128-triangle panel")
    # A fresh position stream ONLY for the emitter primitive, never the room's shared stream.
    translated_bytes = b"".join(struct.pack("<3f", p[0] + 2.0, p[1], p[2]) for p in positions)
    translated = list(struct.iter_unpack("<3f", translated_bytes))
    bounds = lambda pts: [[min(p[k] for p in pts) for k in range(3)], [max(p[k] for p in pts) for k in range(3)]]
    outputs = {}
    for state in STATES:
        m = copy.deepcopy(root)
        if state in ("B", "off"):
            m["nodes"][1]["translation"] = [2.0, 0.0, 0.0]
        if state == "off":
            m["materials"][1]["emissiveFactor"] = [0.0, 0.0, 0.0]
        if state == "B-baked":
            new_offset = (len(raw) + 3) & ~3
            blob = raw + b"\0" * (new_offset - len(raw)) + translated_bytes
            vi = len(m["bufferViews"])
            m["bufferViews"].append({"buffer": 0, "byteOffset": new_offset, "byteLength": len(translated_bytes), "target": 34962})
            ai = len(m["accessors"])
            mn, mx = bounds(translated)
            m["accessors"].append({"bufferView": vi, "componentType": 5126, "count": len(translated), "type": "VEC3", "min": mn, "max": mx})
            m["meshes"][1]["primitives"][0]["attributes"]["POSITION"] = ai
            m["buffers"][0] = {"byteLength": len(blob), "uri": "data:application/octet-stream;base64," + base64.b64encode(blob).decode()}
        outputs[state] = m
    used = sorted(set(indices))
    return outputs, {"scope": "CPU input/world-equivalence only; not Metal/runtime evidence",
                     "panel_triangles": 128, "panel_A_bounds": bounds([positions[i] for i in used]),
                     "panel_B_world_bounds": bounds([translated[i] for i in used]),
                     "room_node_unchanged": True,
                     "B_node_and_B_baked_float32_world_positions_equal": all(
                         struct.pack("<3f", positions[i][0] + 2.0, positions[i][1], positions[i][2]) == struct.pack("<3f", *translated[i]) for i in used)}


def generate(source: Path, out: Path) -> dict:
    out = out.resolve()
    tmp = Path("/tmp").resolve()
    if tmp not in out.parents:
        raise ValueError("generated fixture evidence must be a fresh directory under /tmp")
    scenes, audit = fixtures(source)
    out.mkdir(parents=True, exist_ok=False)
    sha = lambda p: hashlib.sha256(p.read_bytes()).hexdigest()
    manifest = {"status": "CPU_FIXTURE_ONLY", "source": str(source.resolve()), "source_sha256": sha(source), "audit": audit, "variants": {}}
    (out / "run.txt").write_text("CPU-only fixture generation; no backend execution or canonical-reference writes.\n" + " ".join(sys.argv) + "\n")
    (out / "captures.txt").write_text("No captures. Intended camera(8,6.2,-5.2),yaw168,pitch-5,1920x1080; PT512spp/32block/8vertices.\nA/B/off controls each require an independent actual app. Compare B with B-baked before treating PT as physical truth.\n")
    (out / "metrics.json").write_text(json.dumps(manifest, indent=2) + "\n")
    for state, scene in scenes.items():
        d = out / state
        d.mkdir()
        p = d / FILENAME
        p.write_text(json.dumps(scene, indent=2) + "\n")
        manifest["variants"][state] = {"path": str(p), "sha256": sha(p), "expected_emitter_instances": 0 if state == "off" else 1}
    (out / "metrics.json").write_text(json.dumps(manifest, indent=2) + "\n")
    return manifest


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=Path(__file__).resolve().parents[1] / "tests/assets/emitter_room/emitter_room.gltf")
    parser.add_argument("--out", type=Path, required=True, help="fresh nonexistent /tmp directory")
    args = parser.parse_args()
    try:
        print(json.dumps(generate(args.source, args.out), indent=2))
        return 0
    except (ValueError, FileExistsError, KeyError) as exc:
        print(str(exc), file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
