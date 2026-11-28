bl_info = {
    "name": "MGIP Scene Proxy & glTF Export Tools",
    "author": "MGIP",
    "version": (0, 1, 0),
    "blender": (4, 2, 0),
    "location": "View3D > Sidebar (N) > MGIP",
    "description": (
        "Author placeholder proxy objects (terrain, procedural foliage) in Blender "
        "and export glTF/GLB with extras, lights, and cameras for MGIP."
    ),
    "category": "Import-Export",
}

import os
import bpy
from bpy.props import StringProperty


def _ensure_prop(obj, key, default, *, min_val=None, max_val=None, description=""):
    if key not in obj:
        obj[key] = default
    try:
        ui = obj.id_properties_ui(key)
        kwargs = {}
        if min_val is not None:
            kwargs["min"] = min_val
        if max_val is not None:
            kwargs["max"] = max_val
        if description:
            kwargs["description"] = description
        if kwargs:
            ui.update(**kwargs)
    except Exception:
        pass


class MGIP_OT_add_terrain_proxy(bpy.types.Operator):
    bl_idname = "mgip.add_terrain_proxy"
    bl_label = "Add Terrain Proxy"
    bl_description = "Create a placeholder plane that MGIP expands into a 3D terrain mesh"
    bl_options = {"REGISTER", "UNDO"}

    def execute(self, context):
        bpy.ops.mesh.primitive_plane_add(size=40.0, location=(0.0, 0.0, 0.0))
        obj = context.active_object
        obj.name = "MGIP_Terrain_Proxy"
        obj.display_type = "SOLID"

        _ensure_prop(obj, "mgip_proxy_type", "terrain", description="MGIP proxy kind")
        _ensure_prop(obj, "mgip_hide_proxy", True, description="Hide Blender placeholder mesh in MGIP")
        _ensure_prop(obj, "mgip_subdivisions", 96, min_val=4, max_val=256, description="Terrain grid subdivisions")
        _ensure_prop(obj, "mgip_max_height", 4.0, min_val=0.0, max_val=200.0, description="Max terrain height (m)")
        _ensure_prop(obj, "mgip_noise_scale", 0.08, min_val=0.001, max_val=5.0, description="Procedural FBM frequency")
        _ensure_prop(obj, "mgip_seed", 1337, min_val=0, max_val=999999, description="Deterministic terrain seed")
        _ensure_prop(obj, "mgip_heightmap", "", description="Optional relative/absolute heightmap image path")
        _ensure_prop(obj, "mgip_uv_tile", 8.0, min_val=0.1, max_val=128.0, description="UV tiling factor")
        return {"FINISHED"}


class MGIP_OT_add_foliage_proxy(bpy.types.Operator):
    bl_idname = "mgip.add_foliage_proxy"
    bl_label = "Add Foliage Scatter Proxy"
    bl_description = "Create a wireframe box volume where MGIP procedurally scatters foliage"
    bl_options = {"REGISTER", "UNDO"}

    def execute(self, context):
        bpy.ops.mesh.primitive_cube_add(size=12.0, location=(0.0, 0.0, 2.0))
        obj = context.active_object
        obj.name = "MGIP_Foliage_Proxy"
        obj.scale = (1.0, 1.0, 0.35)
        obj.display_type = "WIRE"

        _ensure_prop(obj, "mgip_proxy_type", "foliage_scatter", description="MGIP proxy kind")
        _ensure_prop(obj, "mgip_hide_proxy", True, description="Hide Blender placeholder box in MGIP")
        _ensure_prop(obj, "mgip_foliage_style", "mixed", description="pine | grass | shrub | mixed")
        _ensure_prop(obj, "mgip_prototype_node", "", description="Optional Blender object name to scatter")
        _ensure_prop(obj, "mgip_hide_prototype", True, description="Hide prototype object when scattered")
        _ensure_prop(obj, "mgip_density", 0.35, min_val=0.01, max_val=20.0, description="Instances per m^2")
        _ensure_prop(obj, "mgip_count", 0, min_val=0, max_val=2500, description="Explicit count (>0 overrides density)")
        _ensure_prop(obj, "mgip_seed", 42, min_val=0, max_val=999999, description="Deterministic scatter seed")
        _ensure_prop(obj, "mgip_scale_min", 0.75, min_val=0.05, max_val=10.0, description="Min instance scale")
        _ensure_prop(obj, "mgip_scale_max", 1.35, min_val=0.05, max_val=10.0, description="Max instance scale")
        _ensure_prop(obj, "mgip_align_terrain", True, description="Snap scattered foliage onto MGIP terrain")
        _ensure_prop(obj, "mgip_slope_align", 0.25, min_val=0.0, max_val=1.0, description="Normal alignment blend")
        _ensure_prop(obj, "mgip_max_slope_deg", 42.0, min_val=1.0, max_val=89.0, description="Max terrain slope (deg)")
        return {"FINISHED"}


class MGIP_OT_export_glb(bpy.types.Operator):
    bl_idname = "mgip.export_glb"
    bl_label = "Export GLB for MGIP"
    bl_description = "Export current scene as GLB with Custom Properties (extras), Cameras, and Punctual Lights"

    def execute(self, context):
        path = bpy.path.abspath(context.scene.mgip_export_path)
        if not path:
            self.report({"ERROR"}, "Set MGIP Export Path first")
            return {"CANCELLED"}
        parent = os.path.dirname(path)
        if parent:
            os.makedirs(parent, exist_ok=True)
        bpy.ops.export_scene.gltf(
            filepath=path,
            export_format="GLB",
            export_extras=True,
            export_cameras=True,
            export_lights=True,
            export_yup=True,
            export_apply=False,
        )
        self.report({"INFO"}, f"Exported MGIP scene to {path}")
        return {"FINISHED"}


class MGIP_PT_panel(bpy.types.Panel):
    bl_label = "MGIP Scene"
    bl_idname = "MGIP_PT_panel"
    bl_space_type = "VIEW_3D"
    bl_region_type = "UI"
    bl_category = "MGIP"

    def draw(self, context):
        layout = self.layout
        col = layout.column(align=True)
        col.label(text="Placeholder Proxies:")
        col.operator("mgip.add_terrain_proxy", icon="MESH_GRID")
        col.operator("mgip.add_foliage_proxy", icon="OUTLINER_OB_FORCE_FIELD")

        obj = context.active_object
        if obj is not None and "mgip_proxy_type" in obj:
            box = layout.box()
            box.label(text=f"Active Proxy: {obj['mgip_proxy_type']}")
            for key in sorted(obj.keys()):
                if key.startswith("mgip_"):
                    box.prop(obj, f'["{key}"]', text=key.removeprefix("mgip_"))

        layout.separator()
        export_box = layout.box()
        export_box.label(text="Export to MGIP Viewer:")
        export_box.prop(context.scene, "mgip_export_path", text="GLB")
        export_box.operator("mgip.export_glb", icon="EXPORT")


_CLASSES = (
    MGIP_OT_add_terrain_proxy,
    MGIP_OT_add_foliage_proxy,
    MGIP_OT_export_glb,
    MGIP_PT_panel,
)


def register():
    for cls in _CLASSES:
        bpy.utils.register_class(cls)
    bpy.types.Scene.mgip_export_path = StringProperty(
        name="MGIP Export Path",
        subtype="FILE_PATH",
        default="//mgip_scene.glb",
    )


def unregister():
    if hasattr(bpy.types.Scene, "mgip_export_path"):
        del bpy.types.Scene.mgip_export_path
    for cls in reversed(_CLASSES):
        bpy.utils.unregister_class(cls)


if __name__ == "__main__":
    register()
