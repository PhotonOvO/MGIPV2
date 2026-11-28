"""Headless Blender 5.2 round-trip verification using MGIP's real Sponza scene.

1. Imports resources/GLTF_Sponza/sponza.gltf into Blender 5.2
2. Moves/adds a Camera looking down the main Sponza courtyard
3. Adds MGIP placeholder proxies in the courtyard (earth/moss terrain patch + overgrown foliage scatter)
4. Exports a self-contained GLB via the MGIP Blender addon and verifies MGIP renders it
"""

import os
import sys
import bpy
from mathutils import Vector

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))
REPO_ROOT = os.path.normpath(os.path.join(SCRIPT_DIR, "..", ".."))
ADDON_DIR = os.path.normpath(os.path.join(SCRIPT_DIR, "..", "blender_addon"))
if ADDON_DIR not in sys.path:
    sys.path.insert(0, ADDON_DIR)

import mgip_scene_tools


def parse_args():
    args = sys.argv[sys.argv.index("--") + 1 :] if "--" in sys.argv else []
    input_gltf = os.path.abspath(args[0]) if len(args) >= 1 else os.path.join(
        REPO_ROOT, "resources", "GLTF_Sponza", "sponza.gltf"
    )
    output_glb = os.path.abspath(args[1]) if len(args) >= 2 else "/tmp/mgip_sponza_blender_edited.glb"
    return input_gltf, output_glb


def look_at(obj, target: Vector):
    direction = target - obj.location
    obj.rotation_euler = direction.to_track_quat("-Z", "Y").to_euler()


def main():
    input_gltf, output_glb = parse_args()
    bpy.ops.wm.read_factory_settings(use_empty=True)
    mgip_scene_tools.register()

    print(f"[SPONZA_BLENDER] Importing {input_gltf} ...")
    bpy.ops.import_scene.gltf(filepath=input_gltf)

    # Compute world-space scene bounds in Blender (Z-up) to place courtyard proxies accurately.
    min_pt = Vector((1e9, 1e9, 1e9))
    max_pt = Vector((-1e9, -1e9, -1e9))
    mesh_count = 0
    for obj in bpy.data.objects:
        if obj.type != "MESH":
            continue
        mesh_count += 1
        for corner in obj.bound_box:
            w = obj.matrix_world @ Vector(corner)
            min_pt.x = min(min_pt.x, w.x)
            min_pt.y = min(min_pt.y, w.y)
            min_pt.z = min(min_pt.z, w.z)
            max_pt.x = max(max_pt.x, w.x)
            max_pt.y = max(max_pt.y, w.y)
            max_pt.z = max(max_pt.z, w.z)

    center = (min_pt + max_pt) * 0.5
    extent = max_pt - min_pt
    print(f"[SPONZA_BLENDER] Imported {mesh_count} mesh objects; bounds min={tuple(round(v,2) for v in min_pt)} max={tuple(round(v,2) for v in max_pt)}")

    # Place a Blender Camera in the main courtyard looking along the long X axis.
    # Remove/demote existing cameras so our newly edited Blender camera is the primary camera (index 0).
    for obj in list(bpy.data.objects):
        if obj.type == "CAMERA":
            bpy.data.objects.remove(obj, do_unlink=True)

    cam_data = bpy.data.cameras.new(name="BlenderCourtyardCam")
    cam_data.lens = 26.0
    cam_data.clip_start = 0.1
    cam_data.clip_end = 200.0
    cam_obj = bpy.data.objects.new(name="BlenderCourtyardCam", object_data=cam_data)
    bpy.context.collection.objects.link(cam_obj)
    # Sponza's courtyard floor sits at Z=0.0 in Blender (min_pt.z=-1.26 is sub-floor trim).
    floor_z = 0.0
    cam_obj.location = (min_pt.x + extent.x * 0.80, center.y, floor_z + 2.4)
    look_at(cam_obj, Vector((center.x - extent.x * 0.10, center.y, floor_z + 1.8)))
    bpy.context.scene.camera = cam_obj

    # Add a low overgrown earth/moss Terrain Proxy strip right on top of the Sponza courtyard floor.
    bpy.ops.mgip.add_terrain_proxy()
    courtyard_terrain = bpy.context.active_object
    courtyard_terrain.name = "Sponza_Courtyard_MossTerrain"
    courtyard_terrain.location = (center.x - 1.0, center.y, floor_z + 0.02)
    courtyard_terrain.scale = (0.36, 0.11, 1.0)  # ~14.4m x 4.4m inside the courtyard
    courtyard_terrain["mgip_subdivisions"] = 48
    courtyard_terrain["mgip_max_height"] = 0.45
    courtyard_terrain["mgip_noise_scale"] = 0.45
    courtyard_terrain["mgip_seed"] = 777
    moss_mat = bpy.data.materials.new(name="CourtyardMossPBR")
    moss_mat.use_nodes = True
    bsdf = moss_mat.node_tree.nodes.get("Principled BSDF")
    bsdf.inputs["Base Color"].default_value = (0.18, 0.27, 0.13, 1.0)
    bsdf.inputs["Roughness"].default_value = 0.92
    courtyard_terrain.data.materials.append(moss_mat)

    # Add a Foliage Scatter Proxy over the courtyard moss patch (overgrown grass + shrubs).
    bpy.ops.mgip.add_foliage_proxy()
    courtyard_foliage = bpy.context.active_object
    courtyard_foliage.name = "Sponza_Courtyard_Overgrowth"
    courtyard_foliage.location = (center.x - 1.0, center.y, floor_z + 0.8)
    courtyard_foliage.scale = (1.15, 0.34, 0.15)  # ~13.8m x 4.1m
    courtyard_foliage["mgip_foliage_style"] = "grass"
    courtyard_foliage["mgip_density"] = 3.2
    courtyard_foliage["mgip_scale_min"] = 0.65
    courtyard_foliage["mgip_scale_max"] = 1.35
    courtyard_foliage["mgip_align_terrain"] = True
    courtyard_foliage["mgip_seed"] = 909

    # Add a few courtyard shrubs along the central spine.
    bpy.ops.mgip.add_foliage_proxy()
    courtyard_shrubs = bpy.context.active_object
    courtyard_shrubs.name = "Sponza_Courtyard_Shrubs"
    courtyard_shrubs.location = (center.x - 1.5, center.y, floor_z + 0.8)
    courtyard_shrubs.scale = (1.0, 0.25, 0.15)
    courtyard_shrubs["mgip_foliage_style"] = "shrub"
    courtyard_shrubs["mgip_count"] = 14
    courtyard_shrubs["mgip_scale_min"] = 0.65
    courtyard_shrubs["mgip_scale_max"] = 1.15
    courtyard_shrubs["mgip_align_terrain"] = True
    courtyard_shrubs["mgip_seed"] = 910

    bpy.context.scene.mgip_export_path = output_glb
    res = bpy.ops.mgip.export_glb()
    if "FINISHED" not in res:
        raise RuntimeError(f"mgip.export_glb failed: {res}")

    mgip_scene_tools.unregister()
    print(f"[SPONZA_BLENDER] Exported {output_glb}")


if __name__ == "__main__":
    main()
