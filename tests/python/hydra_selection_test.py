# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: selected prims highlighted by the renderer (`_bpy_hydra.engine_selection_set`, USD Nodes plan 29 › C).
# Run: blender --factory-startup --gpu-backend vulkan|opengl -b --python tests/python/hydra_selection_test.py
#
# A red cube at the origin, in the centre of the default camera's image: selected, Storm tints it with the
# selection colour (orange), so its green rises against its red.

import os
import sys
import tempfile

import bpy
import _bpy_hydra
from pxr import Gf, Usd, UsdGeom, UsdLux, UsdUtils


def make_stage():
    stage = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.z)
    UsdGeom.SetStageMetersPerUnit(stage, 1.0)
    cube = UsdGeom.Cube.Define(stage, "/world/cube")
    cube.CreateSizeAttr(1.0)
    cube.CreateDisplayColorAttr([Gf.Vec3f(1, 0, 0)])
    UsdGeom.Cube.Define(stage, "/world/other").AddTranslateOp().Set(Gf.Vec3d(100, 0, 0))
    UsdLux.DomeLight.Define(stage, "/world/dome")
    return stage


class SelectionTestEngine(bpy.types.HydraRenderEngine):
    bl_idname = "HYDRA_SELECTION_TEST"
    bl_label = "Hydra Selection Test"
    bl_use_gpu_context = True
    bl_delegate_id = "HdStormRendererPlugin"

    case = {}

    def get_render_settings(self, engine_type):
        return {"aovToken:Combined": "color"}

    def update(self, data, depsgraph):
        super().update(data, depsgraph)
        case = type(self).case
        _bpy_hydra.engine_stage_set(self.engine_ptr, "test", case["id"])
        for paths in case["selections"]:  # the last one is what the image shows
            _bpy_hydra.engine_selection_set(self.engine_ptr, "test", paths)


def green_of_red(stage_id, *selections):
    """Green over red of the centre pixel, rendered after these selections were set one after the other."""
    SelectionTestEngine.case = {"id": stage_id, "selections": selections}
    scene = bpy.context.scene
    path = os.path.join(tempfile.gettempdir(), "hydra_selection_test.png")
    scene.render.filepath = path
    bpy.ops.render.render(write_still=True)
    image = bpy.data.images.load(path)
    width, height = image.size
    offset = 4 * ((height // 2) * width + width // 2)
    r, g, _b, a = image.pixels[offset:offset + 4]
    bpy.data.images.remove(image)
    assert a > 0.5 and r > 0.1, f"the cube is not in the centre of the image ({r:.3f}, {g:.3f}, alpha {a:.3f})"
    return g / r


def main():
    assert "selection" in _bpy_hydra.features
    bpy.utils.register_class(SelectionTestEngine)
    scene = bpy.context.scene
    scene.render.engine = "HYDRA_SELECTION_TEST"
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.render.film_transparent = True
    scene.render.image_settings.file_format = "PNG"
    scene.render.image_settings.color_mode = "RGBA"
    scene.view_settings.view_transform = "Standard"
    stage_id = UsdUtils.StageCache.Get().Insert(make_stage()).ToLongInt()

    plain = green_of_red(stage_id, [])
    selected = green_of_red(stage_id, ["/world/cube"])
    parent = green_of_red(stage_id, ["/world"])
    other = green_of_red(stage_id, ["/world/other"])
    cleared = green_of_red(stage_id, ["/world/cube"], [])
    print(f"green / red: plain {plain:.3f}, selected {selected:.3f}, its parent selected {parent:.3f}, "
          f"another prim selected {other:.3f}, selected then cleared {cleared:.3f}")
    failed = []
    if not selected > plain + 0.15:
        failed.append("the selected cube is not tinted")
    if not parent > plain + 0.15:
        failed.append("a selected parent does not tint its children")
    if abs(other - plain) > 0.02:
        failed.append("selecting another prim changed the cube")
    if abs(cleared - plain) > 0.02:
        failed.append("a cleared selection still tints")
    try:
        _bpy_hydra.engine_selection_set(0, "test", ["not a path"])
        failed.append("a bad path was accepted")
    except ValueError:
        pass
    for problem in failed:
        print("FAIL", problem)
    if failed:
        sys.exit(1)
    print("hydra_selection_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
