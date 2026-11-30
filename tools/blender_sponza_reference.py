#!/usr/bin/env python3
"""Render the Sponza reference view in Blender Cycles with the SAME lighting as the MGIF renderer.

Why this exists (feature 001-hybrid-rt-gi, task T038, pulled ahead of Phase 2):
every success criterion that talks about "matches the offline reference" (SC-001, SC-002, SC-003,
SC-010) is unverifiable unless the reference is reproducible AND lit identically. A screenshot from
someone's Blender session is neither: camera, exposure and light intensity are unknown, so any metric
difference could be camera- or lighting-induced rather than a GI defect.

The illumination contract below is read from the engine defaults, not guessed:

    render/RenderTypes.h:51   sun direction  normalize(-0.45, -0.8, -0.25)   (light travel direction)
    render/RenderTypes.h:53   sun colour     (1.0, 0.95, 0.85) * 3.0
    render/RenderDevice.cpp:98 world HDRI     resources/environment/lilienstein_4k.exr
    render/Camera.h:49        vertical FOV   45.0 degrees
    render/RenderTypes.h:96   post exposure   1.0
    app/MinimalLatestApp.h    camera pose     pos=(8.0, 6.2, -5.2), yaw=168, pitch=-5

Usage (headless):
    /Applications/Blender.app/Contents/MacOS/Blender -b -P tools/blender_sponza_reference.py -- \
        --out /tmp/rt_ref/sponza_cloister --samples 256

Outputs: <out>.exr (linear, Standard view transform - the image that is actually compared) and
<out>.png (same data through the same display transform, for eyeballing only).
"""
from __future__ import annotations

import argparse
import hashlib
import json
import math
import sys
from pathlib import Path

import bpy


def parse_args() -> argparse.Namespace:
    argv = sys.argv
    argv = argv[argv.index("--") + 1 :] if "--" in argv else []
    ap = argparse.ArgumentParser()
    ap.add_argument("--scene", default="resources/GLTF_Sponza/sponza.gltf")
    ap.add_argument("--hdri", default="resources/environment/lilienstein_4k.exr")
    ap.add_argument("--out", default="/tmp/rt_ref/sponza_cloister")
    ap.add_argument("--samples", type=int, default=256)
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--device", default="GPU", choices=["GPU", "CPU"])
    # Bounce depth is the variable that separates "our GI is wrong" from "our GI is shallower than
    # the reference". The engine traces 1..4 path vertices, so the reference must be rendered at the
    # same depth for an apples-to-apples comparison as well as at a converged depth as ground truth.
    ap.add_argument("--diffuse-bounces", type=int, default=8)
    ap.add_argument("--total-bounces", type=int, default=12)
    # illumination contract
    ap.add_argument("--sun-dir", nargs=3, type=float, default=[-0.45, -0.8, -0.25])
    ap.add_argument("--sun-color", nargs=3, type=float, default=[1.0, 0.95, 0.85])
    ap.add_argument("--sun-strength", type=float, default=3.0)
    # HDRI strength. 0 isolates the sun so the reference and the engine can be compared with the
    # image-based lighting removed from both sides (engine side: --no-ibl).
    ap.add_argument("--hdri-strength", type=float, default=1.0)
    ap.add_argument("--cam-pos", nargs=3, type=float, default=[8.0, 6.2, -5.2])
    ap.add_argument("--cam-yaw", type=float, default=168.0)
    ap.add_argument("--cam-pitch", type=float, default=-5.0)
    ap.add_argument("--fov-y", type=float, default=45.0)
    return ap.parse_args(argv)


def to_blender(v):
    """glTF/engine (Y-up) -> Blender (Z-up) mapping used by Blender's glTF importer.

    The importer rotates the scene by +90 deg about X, i.e. Blender_X = gltf_X,
    Blender_Y = -gltf_Z, Blender_Z = gltf_Y. Positions and directions must be converted the same way
    or the camera ends up looking at empty sky while the geometry sits in another orientation
    (this was the first calibration failure: correlation with the engine frame was -0.035).
    """
    return (v[0], -v[2], v[1])


def clear_scene() -> None:
    bpy.ops.wm.read_factory_settings(use_empty=True)


def import_scene(path: Path) -> None:
    bpy.ops.import_scene.gltf(filepath=str(path))


def set_camera(a: argparse.Namespace) -> None:
    cam_data = bpy.data.cameras.new("MGIFCamera")
    cam_data.sensor_fit = "VERTICAL"          # makes angle_y exactly the vertical FOV
    cam_data.angle_y = math.radians(a.fov_y)
    cam_data.clip_start = 0.1                 # render/Camera.h:51
    cam_data.clip_end = 100.0                 # render/Camera.h:52
    cam = bpy.data.objects.new("MGIFCamera", cam_data)
    bpy.context.collection.objects.link(cam)
    cam.location = to_blender(a.cam_pos)

    # Engine convention, verbatim from render/Camera.cpp updateVectors():
    #   front.x = cos(yaw)*cos(pitch)
    #   front.y = sin(pitch)
    #   front.z = sin(yaw)*cos(pitch)
    #   right   = normalize(cross(front, +Y));  up = normalize(cross(right, front))
    # A Blender camera looks along its local -Z with +Y up, so tracking -Z to `front` with Y up
    # reproduces the engine basis exactly. (A guessed euler here pointed the camera at empty sky,
    # which made the reference independent of bounce depth - the calibration failure that exposed it.)
    import mathutils

    yaw, pitch = math.radians(a.cam_yaw), math.radians(a.cam_pitch)
    front = mathutils.Vector(to_blender((
        math.cos(yaw) * math.cos(pitch),
        math.sin(pitch),
        math.sin(yaw) * math.cos(pitch),
    ))).normalized()
    cam.rotation_mode = "QUATERNION"
    cam.rotation_quaternion = front.to_track_quat("-Z", "Y")
    print(f"[cycles-ref] camera front={tuple(round(v, 4) for v in front)} "
          f"pos={tuple(a.cam_pos)} fov_y={a.fov_y}")
    bpy.context.scene.camera = cam


def set_world(a: argparse.Namespace) -> None:
    world = bpy.data.worlds.new("MGIFWorld")
    bpy.context.scene.world = world
    world.use_nodes = True
    nt = world.node_tree
    nt.nodes.clear()
    env = nt.nodes.new("ShaderNodeTexEnvironment")
    env.image = bpy.data.images.load(str(Path(a.hdri).resolve()))
    bg = nt.nodes.new("ShaderNodeBackground")
    bg.inputs["Strength"].default_value = a.hdri_strength
    out = nt.nodes.new("ShaderNodeOutputWorld")
    nt.links.new(env.outputs["Color"], bg.inputs["Color"])
    nt.links.new(bg.outputs["Background"], out.inputs["Surface"])


def set_sun(a: argparse.Namespace) -> None:
    import mathutils

    direction = mathutils.Vector(to_blender(a.sun_dir)).normalized()  # light travel direction
    sun_data = bpy.data.lights.new("MGIFSun", type="SUN")
    sun_data.energy = a.sun_strength                      # irradiance, matches the *3.0 multiplier
    sun_data.color = a.sun_color
    sun_data.angle = 0.0                                  # engine default sun is a delta light
    sun = bpy.data.objects.new("MGIFSun", sun_data)
    bpy.context.collection.objects.link(sun)
    # A sun lamp emits along its local -Z; align -Z with the travel direction.
    sun.rotation_mode = "QUATERNION"
    sun.rotation_quaternion = direction.to_track_quat("-Z", "Y")


def configure_render(a: argparse.Namespace) -> None:
    sc = bpy.context.scene
    sc.render.engine = "CYCLES"
    sc.cycles.device = a.device
    sc.cycles.samples = a.samples
    sc.cycles.use_denoising = True
    sc.cycles.max_bounces = a.total_bounces
    sc.cycles.diffuse_bounces = a.diffuse_bounces
    sc.cycles.glossy_bounces = 4
    sc.cycles.transmission_bounces = 4
    sc.render.resolution_x = a.width
    sc.render.resolution_y = a.height
    sc.render.resolution_percentage = 100
    sc.render.film_transparent = False
    # Linear output. The comparison applies the engine's own display transform in Python so the
    # tone mapper is not a variable (spec Assumptions: tone mapping is a presentation concern).
    sc.view_settings.view_transform = "Standard"
    sc.view_settings.look = "None"
    sc.view_settings.exposure = 0.0
    sc.render.image_settings.file_format = "OPEN_EXR"
    sc.render.image_settings.color_depth = "32"
    sc.render.image_settings.exr_codec = "ZIP"


def main() -> int:
    a = parse_args()
    out = Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)

    clear_scene()
    import_scene(Path(a.scene).resolve())
    set_camera(a)
    set_world(a)
    set_sun(a)
    configure_render(a)

    sc = bpy.context.scene
    sc.render.filepath = str(out.with_suffix(".exr"))
    print(f"[cycles-ref] bounces: diffuse={sc.cycles.diffuse_bounces} "
          f"total={sc.cycles.max_bounces} glossy={sc.cycles.glossy_bounces} "
          f"fast_gi={getattr(sc.cycles, 'use_fast_gi', 'n/a')}")
    print(f"[cycles-ref] rendering {a.width}x{a.height} @ {a.samples} spp -> {sc.render.filepath}")
    bpy.ops.render.render(write_still=True)

    # Same data, display-referred, only for a human glance.
    sc.render.image_settings.file_format = "PNG"
    sc.render.image_settings.color_depth = "16"   # 16-bit so the comparator can invert to linear
    sc.render.filepath = str(out.with_suffix(".png"))
    bpy.ops.render.render(write_still=True)
    # Illumination-contract manifest. A reference is only valid for the contract it was rendered
    # with; changing the camera (or sun/HDRI/resolution/bounce depth) invalidates it. The comparator
    # refuses to compare when the two manifests disagree, so a stale reference cannot silently
    # produce a confident but wrong verdict.
    contract = {
        "scene": str(a.scene),
        "cam_pos": [round(float(v), 6) for v in a.cam_pos],
        "cam_yaw": round(float(a.cam_yaw), 6),
        "cam_pitch": round(float(a.cam_pitch), 6),
        "fov_y": round(float(a.fov_y), 6),
        "resolution": [int(a.width), int(a.height)],
        "sun_dir": [round(float(v), 6) for v in a.sun_dir],
        "sun_color": [round(float(v), 6) for v in a.sun_color],
        "sun_strength": round(float(a.sun_strength), 6),
        "hdri": str(a.hdri),
        "hdri_strength": round(float(a.hdri_strength), 6),
        "diffuse_bounces": int(a.diffuse_bounces),
        "total_bounces": int(a.total_bounces),
        "samples": int(a.samples),
        "display_transform": "engine ACES fit + gamma 2.2 (applied by the comparator)",
    }
    contract["contract_hash"] = hashlib.sha256(
        json.dumps(contract, sort_keys=True).encode()).hexdigest()[:16]
    out.with_suffix(".manifest.json").write_text(json.dumps(contract, indent=2))
    # Linear PFM alongside the EXR: the comparison happens in linear light, so neither side goes
    # through a display transform.
    import numpy as np

    img = bpy.data.images.load(str(out.with_suffix(".exr")), check_existing=False)
    w, h = img.size
    buf = np.empty(w * h * 4, dtype=np.float32)
    img.pixels.foreach_get(buf)
    rgb = buf.reshape(h, w, 4)[:, :, :3]  # bottom-up already, which is PFM's order
    with open(str(out.with_suffix(".pfm")), "wb") as fh:
        fh.write(f"PF\n{w} {h}\n-1.0\n".encode())
        fh.write(rgb.astype("<f4").tobytes())
    print(f"[cycles-ref] linear pfm written ({w}x{h})")

    print(f"[cycles-ref] manifest hash {contract['contract_hash']}")
    print("[cycles-ref] done")
    return 0


if __name__ == "__main__":
    sys.exit(main())
