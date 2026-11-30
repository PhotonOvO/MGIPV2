#!/usr/bin/env python3
"""Calibrate the Blender/Cycles sun unit against the analytic Lambert result.

A 1x1 plane with albedo 1, lit head-on by a sun of strength E, with no world light, must return
outgoing radiance E/PI. Whatever the measured value is, the ratio says how Cycles' `sun.energy`
relates to the irradiance our renderer calls `sunColor` (our own chain is exact: forced albedo
(1, 0.25, 0.25) in a uniform environment returns E = (PI, PI/4, PI/4) to within 0.002).

Usage: Blender -b -P tools/blender_sun_calibration.py -- --strength 1.0 --out /tmp/rt_lin/suncal
"""
from __future__ import annotations
import argparse, math, sys
from pathlib import Path
import bpy


def main() -> int:
    argv = sys.argv
    argv = argv[argv.index("--") + 1:] if "--" in argv else []
    ap = argparse.ArgumentParser()
    ap.add_argument("--strength", type=float, default=1.0)
    ap.add_argument("--out", default="/tmp/rt_lin/suncal")
    a = ap.parse_args(argv)
    out = Path(a.out); out.parent.mkdir(parents=True, exist_ok=True)

    bpy.ops.wm.read_factory_settings(use_empty=True)
    sc = bpy.context.scene

    # 1x1 plane at the origin, albedo exactly 1, facing +Z
    bpy.ops.mesh.primitive_plane_add(size=1.0, location=(0, 0, 0))
    plane = bpy.context.object
    mat = bpy.data.materials.new("white"); mat.use_nodes = True
    bsdf = mat.node_tree.nodes["Principled BSDF"]
    bsdf.inputs["Base Color"].default_value = (1, 1, 1, 1)
    bsdf.inputs["Roughness"].default_value = 1.0
    bsdf.inputs["Specular IOR Level"].default_value = 0.0
    plane.data.materials.append(mat)

    # camera: straight down at the plane from +Z
    cam_data = bpy.data.cameras.new("cal"); cam_data.lens = 50
    cam = bpy.data.objects.new("cal", cam_data); sc.collection.objects.link(cam)
    cam.location = (0, 0, 5); cam.rotation_euler = (0, 0, 0)
    sc.camera = cam

    # sun pointing straight down (-Z) so N.L = 1 exactly
    import mathutils
    sun_data = bpy.data.lights.new("cal", type="SUN")
    sun_data.energy = a.strength
    sun_data.color = (1, 1, 1)
    sun_data.angle = 0.0
    sun = bpy.data.objects.new("cal", sun_data); sc.collection.objects.link(sun)
    sun.rotation_mode = "QUATERNION"
    sun.rotation_quaternion = mathutils.Vector((0, 0, -1)).to_track_quat("-Z", "Y")

    # no world light at all
    w = bpy.data.worlds.new("black"); sc.world = w; w.use_nodes = True
    w.node_tree.nodes["Background"].inputs["Color"].default_value = (0, 0, 0, 1)

    sc.render.engine = "CYCLES"
    sc.cycles.device = "GPU"
    sc.cycles.samples = 64
    sc.cycles.use_denoising = False
    sc.cycles.max_bounces = 0
    sc.cycles.diffuse_bounces = 0
    sc.render.resolution_x = 64; sc.render.resolution_y = 64
    sc.view_settings.view_transform = "Standard"
    sc.render.image_settings.file_format = "OPEN_EXR"
    sc.render.image_settings.color_depth = "32"
    sc.render.filepath = str(out.with_suffix(".exr"))
    bpy.ops.render.render(write_still=True)

    img = bpy.data.images.load(str(out.with_suffix(".exr")), check_existing=False)
    import numpy as np
    buf = np.empty(img.size[0] * img.size[1] * 4, dtype=np.float32)
    img.pixels.foreach_get(buf)
    px = buf.reshape(-1, 4)[:, :3]
    centre = px[(px.sum(axis=1) > 1e-6)]
    measured = float(centre.mean()) if centre.size else 0.0
    expected = a.strength / math.pi
    print(f"[sun-cal] strength={a.strength}  measured radiance={measured:.5f}  "
          f"analytic E/pi={expected:.5f}  ratio={measured/expected if expected else 0:.4f}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
