"""Headless Blender 5.2 verification scene builder for MGIP.

Builds a scene combining:
  - Standard glTF PBR architectural pavilion (stone plinth/pillars, brass orb, emissive lantern)
  - Native Blender Sun light, Point light, and Camera
  - MGIP Terrain Proxy (flat Blender Plane -> 3D hilly terrain in MGIP)
  - MGIP Foliage Scatter Proxies (wireframe Boxes -> procedural pine forest + meadow in MGIP)

Usage:
  /Applications/Blender.app/Contents/MacOS/Blender --background \
      --python tools/blender_verify/build_blender_proxy_demo.py -- /tmp/mgip_blender_proxy_demo.glb
"""

import math
import os
import sys
import bpy
from mathutils import Vector

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
ADDON_DIR = os.path.normpath(os.path.join(SCRIPT_DIR, "..", "blender_addon"))
if ADDON_DIR not in sys.path:
    sys.path.insert(0, ADDON_DIR)

import mgip_scene_tools


def parse_output_path() -> str:
    if "--" in sys.argv:
        args = sys.argv[sys.argv.index("--") + 1 :]
        if args:
            return os.path.abspath(args[0])
    return "/tmp/mgip_blender_proxy_demo.glb"


def make_pbr_material(
    name: str,
    base_color=(0.8, 0.8, 0.8, 1.0),
    metallic=0.0,
    roughness=0.5,
    emissive=None,
    emissive_strength=1.0,
):
    mat = bpy.data.materials.new(name=name)
    mat.use_nodes = True
    bsdf = mat.node_tree.nodes.get("Principled BSDF")
    bsdf.inputs["Base Color"].default_value = base_color
    bsdf.inputs["Metallic"].default_value = metallic
    bsdf.inputs["Roughness"].default_value = roughness
    if emissive is not None:
        if "Emission Color" in bsdf.inputs:
            bsdf.inputs["Emission Color"].default_value = (*emissive, 1.0)
        if "Emission Strength" in bsdf.inputs:
            bsdf.inputs["Emission Strength"].default_value = emissive_strength
    return mat


def look_at(obj, target: Vector):
    direction = target - obj.location
    obj.rotation_euler = direction.to_track_quat("-Z", "Y").to_euler()


def build_scene(output_glb: str):
    bpy.ops.wm.read_factory_settings(use_empty=True)
    mgip_scene_tools.register()

    # Materials (pure glTF 2.0 Principled BSDF)
    stone_mat = make_pbr_material("StonePBR", base_color=(0.55, 0.52, 0.47, 1.0), metallic=0.0, roughness=0.82)
    brass_mat = make_pbr_material("PolishedBrassPBR", base_color=(0.88, 0.68, 0.28, 1.0), metallic=0.95, roughness=0.18)
    lantern_mat = make_pbr_material(
        "EmissiveLanternPBR",
        base_color=(1.0, 0.72, 0.35, 1.0),
        metallic=0.0,
        roughness=0.2,
        emissive=(1.0, 0.65, 0.22),
        emissive_strength=8.0,
    )
    terrain_preview_mat = make_pbr_material("TerrainGroundPBR", base_color=(0.24, 0.31, 0.17, 1.0), metallic=0.0, roughness=0.9)
    proxy_box_mat = make_pbr_material("ProxyVolumePreview", base_color=(0.75, 0.25, 0.20, 1.0), metallic=0.0, roughness=0.6)

    # 1. Standard PBR Pavilion at the center (stays identical in Blender and MGIP)
    bpy.ops.mesh.primitive_cylinder_add(vertices=24, radius=3.2, depth=2.6, location=(0.0, 0.0, 1.3))
    plinth = bpy.context.active_object
    plinth.name = "Pavilion_Plinth"
    plinth.data.materials.append(stone_mat)

    for idx in range(6):
        angle = idx * (2.0 * math.pi / 6.0)
        px = 2.4 * math.cos(angle)
        py = 2.4 * math.sin(angle)
        bpy.ops.mesh.primitive_cylinder_add(vertices=16, radius=0.22, depth=3.4, location=(px, py, 4.3))
        col = bpy.context.active_object
        col.name = f"Pavilion_Pillar_{idx}"
        col.data.materials.append(stone_mat)

    bpy.ops.mesh.primitive_cylinder_add(vertices=24, radius=3.0, depth=0.35, location=(0.0, 0.0, 6.15))
    roof = bpy.context.active_object
    roof.name = "Pavilion_Roof"
    roof.data.materials.append(stone_mat)

    bpy.ops.mesh.primitive_uv_sphere_add(segments=32, ring_count=16, radius=0.95, location=(0.0, 0.0, 3.8))
    orb = bpy.context.active_object
    orb.name = "Pavilion_BrassOrb"
    orb.data.materials.append(brass_mat)

    bpy.ops.mesh.primitive_uv_sphere_add(segments=16, ring_count=12, radius=0.32, location=(0.0, -2.5, 5.4))
    lantern = bpy.context.active_object
    lantern.name = "Pavilion_Lantern"
    lantern.data.materials.append(lantern_mat)

    # 2. MGIP Terrain Proxy (flat Blender Plane -> 3D hilly terrain in MGIP)
    bpy.ops.mgip.add_terrain_proxy()
    terrain = bpy.context.active_object
    terrain.name = "MGIP_Terrain_Valley"
    terrain.scale = (1.1, 1.1, 1.0)
    terrain["mgip_max_height"] = 4.2
    terrain["mgip_subdivisions"] = 96
    terrain["mgip_noise_scale"] = 0.075
    terrain["mgip_seed"] = 2026
    terrain.data.materials.append(terrain_preview_mat)

    # 3. MGIP Foliage Scatter Proxy #1: Conifer forest on the left/back hills
    bpy.ops.mgip.add_foliage_proxy()
    forest = bpy.context.active_object
    forest.name = "MGIP_Forest_BackHills"
    forest.location = (-8.5, 7.5, 2.2)
    forest.scale = (1.35, 1.15, 0.35)
    forest["mgip_foliage_style"] = "pine"
    forest["mgip_density"] = 0.14
    forest["mgip_scale_min"] = 0.85
    forest["mgip_scale_max"] = 1.45
    forest["mgip_seed"] = 101
    forest.data.materials.append(proxy_box_mat)

    # 4. MGIP Foliage Scatter Proxy #2: Mixed pine + shrub + grass on right hill
    bpy.ops.mgip.add_foliage_proxy()
    right_grove = bpy.context.active_object
    right_grove.name = "MGIP_Grove_RightHill"
    right_grove.location = (9.5, 4.0, 2.2)
    right_grove.scale = (1.1, 1.25, 0.35)
    right_grove["mgip_foliage_style"] = "mixed"
    right_grove["mgip_density"] = 0.45
    right_grove["mgip_scale_min"] = 0.80
    right_grove["mgip_scale_max"] = 1.30
    right_grove["mgip_seed"] = 202
    right_grove.data.materials.append(proxy_box_mat)

    # 5. MGIP Foliage Scatter Proxy #3: Foreground grass meadow
    bpy.ops.mgip.add_foliage_proxy()
    meadow = bpy.context.active_object
    meadow.name = "MGIP_Meadow_Foreground"
    meadow.location = (-2.0, -7.5, 1.5)
    meadow.scale = (1.4, 0.65, 0.20)
    meadow["mgip_foliage_style"] = "grass"
    meadow["mgip_density"] = 1.6
    meadow["mgip_scale_min"] = 0.85
    meadow["mgip_scale_max"] = 1.45
    meadow["mgip_seed"] = 303
    meadow.data.materials.append(proxy_box_mat)

    # 6. Native Blender Lights (exported via KHR_lights_punctual)
    sun_data = bpy.data.lights.new(name="SunLight", type="SUN")
    sun_data.energy = 4.0
    sun_data.color = (1.0, 0.94, 0.84)
    sun_obj = bpy.data.objects.new(name="SunLight", object_data=sun_data)
    bpy.context.collection.objects.link(sun_obj)
    sun_obj.location = (12.0, -10.0, 16.0)
    look_at(sun_obj, Vector((0.0, 0.0, 2.0)))

    pt_data = bpy.data.lights.new(name="LanternPointLight", type="POINT")
    pt_data.energy = 280.0
    pt_data.color = (1.0, 0.68, 0.32)
    pt_obj = bpy.data.objects.new(name="LanternPointLight", object_data=pt_data)
    bpy.context.collection.objects.link(pt_obj)
    pt_obj.location = (0.0, -2.5, 5.0)

    # 7. Native Blender Camera
    cam_data = bpy.data.cameras.new(name="MainCamera")
    cam_data.lens = 32.0
    cam_data.clip_start = 0.1
    cam_data.clip_end = 250.0
    cam_obj = bpy.data.objects.new(name="MainCamera", object_data=cam_data)
    bpy.context.collection.objects.link(cam_obj)
    cam_obj.location = (0.0, -22.0, 8.8)
    look_at(cam_obj, Vector((0.0, 1.5, 3.0)))
    bpy.context.scene.camera = cam_obj

    # Export via the addon's operator to verify end-to-end addon execution!
    bpy.context.scene.mgip_export_path = output_glb
    res = bpy.ops.mgip.export_glb()
    if "FINISHED" not in res:
        raise RuntimeError(f"mgip.export_glb failed: {res}")

    mgip_scene_tools.unregister()
    print(f"[BLENDER_VERIFY] Successfully exported {output_glb}")


if __name__ == "__main__":
    build_scene(parse_output_path())
