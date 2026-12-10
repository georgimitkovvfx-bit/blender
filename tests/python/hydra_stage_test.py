# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: a USD stage kept by an add-on in Blender's Hydra (`_bpy_hydra.engine_stage_*`, USD Nodes plan 29 › A).
# Run: blender --factory-startup --gpu-backend vulkan|opengl -b --python tests/python/hydra_stage_test.py
#
# The stage holds a small red cube at the origin, inside Blender's default (grey, larger) cube: the pixel at the
# centre of the default camera's image tells which of the two is drawn, or neither.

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
    mover = UsdGeom.Xform.Define(stage, "/world/mover")
    translate = mover.AddTranslateOp()
    translate.Set(Gf.Vec3d(0, 0, 0), 1)
    translate.Set(Gf.Vec3d(100, 0, 0), 50)
    cube = UsdGeom.Cube.Define(stage, "/world/mover/cube")
    cube.CreateSizeAttr(1.0)
    cube.CreateDisplayColorAttr([Gf.Vec3f(1, 0, 0)])
    UsdLux.DomeLight.Define(stage, "/world/dome").CreateIntensityAttr(1.0)
    sun = UsdLux.DistantLight.Define(stage, "/world/sun")
    sun.CreateIntensityAttr(3.0)
    sun.AddRotateXYZOp().Set(Gf.Vec3f(45, 0, 30))
    return stage


class StageTestEngine(bpy.types.HydraRenderEngine):
    bl_idname = "HYDRA_STAGE_TEST"
    bl_label = "Hydra Stage Test"
    # HYDRA_STAGE_TEST_ADDON=<add-on> HYDRA_STAGE_TEST_DELEGATE=<plugin id>: another render delegate, registered by
    # an add-on (Hydra Cycles: hdcycles_blender, HdCyclesPlugin); such delegates render without Blender's GPU context.
    bl_delegate_id = os.environ.get("HYDRA_STAGE_TEST_DELEGATE", "HdStormRendererPlugin")
    bl_use_gpu_context = bl_delegate_id == "HdStormRendererPlugin"

    case = {}

    def get_render_settings(self, engine_type):
        return {"aovToken:Combined": "color", "samples": 16}

    def update(self, data, depsgraph):
        super().update(data, depsgraph)
        case = type(self).case
        _bpy_hydra.engine_stage_set(self.engine_ptr, "test", case["id"], show_blender_scene=case.get("show", False),
                                    draw_modes=case.get("draw_modes", True))
        if "shares" in case:
            _bpy_hydra.engine_stage_shares(self.engine_ptr, "test", case["shares"])
        if "time" in case:
            _bpy_hydra.engine_stage_time(self.engine_ptr, "test", case["time"])
        if "replace_with" in case:  # another stage under the key, after the settings above
            _bpy_hydra.engine_stage_set(self.engine_ptr, "test", case["replace_with"],
                                        show_blender_scene=case.get("show", False))
        if case.get("remove"):
            _bpy_hydra.engine_stage_remove(self.engine_ptr, "test")
            _bpy_hydra.engine_update(self.engine_ptr, depsgraph, None)

    def render(self, depsgraph):
        super().render(depsgraph)
        edit = type(self).case.get("edit")
        if edit:
            # The same engine again after an edit of the stage: only USD's change notices can tell Hydra.
            edit()
            _bpy_hydra.engine_update(self.engine_ptr, depsgraph, None)
            super().render(depsgraph)


def centre(**case):
    """Render with the case; the centre pixel as "red" (the stage's cube), "grey" (Blender's) or "empty"."""
    StageTestEngine.case = case
    scene = bpy.context.scene
    path = os.path.join(tempfile.gettempdir(), "hydra_stage_test.png")
    scene.render.filepath = path
    bpy.ops.render.render(write_still=True)
    image = bpy.data.images.load(path)
    width, height = image.size
    offset = 4 * ((height // 2) * width + width // 2)
    r, g, b, a = image.pixels[offset:offset + 4]
    bpy.data.images.remove(image)
    if a < 0.5:
        return "empty"
    if r > 0.2 and r > 2.0 * g and r > 2.0 * b:
        return "red"
    return "grey"


def main():
    assert "stage" in _bpy_hydra.features
    if os.environ.get("HYDRA_STAGE_TEST_ADDON"):
        import addon_utils
        addon_utils.enable(os.environ["HYDRA_STAGE_TEST_ADDON"])
    bpy.utils.register_class(StageTestEngine)
    scene = bpy.context.scene
    scene.render.engine = "HYDRA_STAGE_TEST"
    scene.render.resolution_x = scene.render.resolution_y = 64
    scene.render.resolution_percentage = 100
    scene.render.film_transparent = True
    scene.render.image_settings.file_format = "PNG"
    scene.render.image_settings.color_mode = "RGBA"
    scene.view_settings.view_transform = "Standard"
    scene.hydra.export_method = "HYDRA"

    stage = make_stage()
    cache = UsdUtils.StageCache.Get()
    stage_id = cache.Insert(stage).ToLongInt()
    results = {}

    # A stage made in Python is imaged by Blender's Hydra, alone unless Blender's scene is asked for.
    results["stage alone"] = (centre(id=stage_id), "red")
    results["with Blender's scene"] = (centre(id=stage_id, show=True), "grey")
    results["stage removed"] = (centre(id=stage_id, remove=True), "grey")

    # Time: the scene's frame, or the add-on's time code.
    results["time code 50"] = (centre(id=stage_id, time=50.0), "empty")
    results["time code 1"] = (centre(id=stage_id, time=1.0), "red")
    scene.frame_set(50)
    results["scene frame 50"] = (centre(id=stage_id), "empty")
    scene.frame_set(1)

    # USD Nodes plan 37 > E11: a stage replaced under its key keeps what was set on it (here the time code).
    other_id = cache.Insert(make_stage()).ToLongInt()
    results["replaced: its time kept"] = (centre(id=stage_id, time=50.0, replace_with=other_id), "empty")

    try:
        _bpy_hydra.engine_stage_set(0, "x", 1, wrong=True)
        results["wrong keyword"] = ("accepted", "TypeError")
    except TypeError:
        pass

    # An edit after the first render reaches Hydra without a new engine or a new stage.
    translate = UsdGeom.Xformable(stage.GetPrimAtPath("/world/mover")).GetOrderedXformOps()[0]

    def move_away():
        translate.Set(Gf.Vec3d(100, 0, 0), 1)

    results["edited between two renders"] = (centre(id=stage_id, edit=move_away), "empty")
    translate.Set(Gf.Vec3d(0, 0, 0), 1)
    results["edited back"] = (centre(id=stage_id), "red")

    # A prim drawn as its bounds (a box's uncoloured edges, its near corner at the centre) is full geometry without draw modes.
    assert "stage_draw_modes" in _bpy_hydra.features
    model = UsdGeom.ModelAPI.Apply(stage.GetPrimAtPath("/world/mover"))
    model.CreateModelDrawModeAttr("bounds")
    model.CreateModelApplyDrawModeAttr(True)
    model.SetExtentsHint([Gf.Vec3f(-0.5), Gf.Vec3f(0.5)])
    if StageTestEngine.bl_use_gpu_context:  # Storm draws the edges
        results["draw mode bounds"] = (centre(id=stage_id), "grey")
    results["draw modes ignored"] = (centre(id=stage_id, draw_modes=False), "red")

    # Dense point instancers drawn in part: none of them with a share of 0 (Storm only asks for it).
    assert "stage_shares" in _bpy_hydra.features
    scattered = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(scattered, UsdGeom.Tokens.z)
    UsdGeom.SetStageMetersPerUnit(scattered, 1.0)
    instancer = UsdGeom.PointInstancer.Define(scattered, "/scatter")
    cube = UsdGeom.Cube.Define(scattered, "/scatter/cube")
    cube.CreateSizeAttr(1.0)
    cube.CreateDisplayColorAttr([Gf.Vec3f(1, 0, 0)])
    instancer.CreatePrototypesRel().SetTargets(["/scatter/cube"])
    instancer.CreateProtoIndicesAttr([0])
    instancer.CreatePositionsAttr([(0, 0, 0)])
    UsdLux.DomeLight.Define(scattered, "/dome").CreateIntensityAttr(1.0)
    scattered_id = cache.Insert(scattered).ToLongInt()
    results["scatter"] = (centre(id=scattered_id), "red")
    results["none of the scatter"] = (centre(id=scattered_id, shares={"/scatter": 0.0}), "empty")

    failed = {name: result for name, result in results.items() if result[0] != result[1]}
    for name, (got, wanted) in results.items():
        print("FAIL" if name in failed else "PASS", name, "-", got if name not in failed else f"{got} (wanted {wanted})")
    if failed:
        sys.exit(1)
    print("hydra_stage_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
