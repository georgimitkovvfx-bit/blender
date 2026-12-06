# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: the prim under a pixel (`_bpy_hydra.engine_pick`, USD Nodes plan 29 › C), with Storm.
# Run: blender --factory-startup --gpu-backend vulkan|opengl -b --python tests/python/hydra_pick_test.py
#
# The default camera looks at the origin: the centre pixel is on whatever stands there, the lower left one on nothing.

import sys

import bpy
import _bpy_hydra
from pxr import Gf, Usd, UsdGeom, UsdLux, UsdUtils

SIZE = 64


def make_stage(instanced):
    stage = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.z)
    UsdGeom.SetStageMetersPerUnit(stage, 1.0)
    UsdGeom.Xform.Define(stage, "/world")
    UsdLux.DomeLight.Define(stage, "/world/dome")
    if instanced:
        # Two point instances of one cube: the second one at the origin.
        instancer = UsdGeom.PointInstancer.Define(stage, "/world/scatter")
        UsdGeom.Cube.Define(stage, "/world/scatter/proto").CreateSizeAttr(1.0)
        instancer.CreatePrototypesRel().SetTargets(["/world/scatter/proto"])
        instancer.CreateProtoIndicesAttr([0, 0])
        instancer.CreatePositionsAttr([Gf.Vec3f(100, 0, 0), Gf.Vec3f(0, 0, 0)])
    else:
        mover = UsdGeom.Xform.Define(stage, "/world/mover")
        mover.AddTranslateOp().Set(Gf.Vec3d(0, 0, 0))
        UsdGeom.Cube.Define(stage, "/world/mover/cube").CreateSizeAttr(1.0)
    return stage


def make_purposes_stage():
    """A render cube and a proxy cube in one place: what is picked says which purpose the engine shows."""
    stage = Usd.Stage.CreateInMemory()
    UsdGeom.SetStageUpAxis(stage, UsdGeom.Tokens.z)
    UsdGeom.SetStageMetersPerUnit(stage, 1.0)
    UsdGeom.Xform.Define(stage, "/world")
    UsdLux.DomeLight.Define(stage, "/world/dome")
    for purpose in ("render", "proxy"):
        cube = UsdGeom.Cube.Define(stage, f"/world/{purpose}")
        cube.CreateSizeAttr(1.0)
        cube.CreatePurposeAttr(purpose)
    return stage


def usd_matrix(matrix):
    """A Blender matrix (column vectors) as the 16 numbers of USD's (row vectors)."""
    return [matrix[column][row] for row in range(4) for column in range(4)]


class PickTestEngine(bpy.types.HydraRenderEngine):
    bl_idname = "HYDRA_PICK_TEST"
    bl_label = "Hydra Pick Test"
    bl_use_gpu_context = True
    bl_delegate_id = "HdStormRendererPlugin"

    case = {}
    picks = {}

    def get_render_settings(self, engine_type):
        return {"aovToken:Combined": "color"}

    def update(self, data, depsgraph):
        super().update(data, depsgraph)
        case = type(self).case
        _bpy_hydra.engine_stage_set(self.engine_ptr, "test", case["id"], show_blender_scene=case.get("show", False))

    def render(self, depsgraph):
        super().render(depsgraph)
        case = type(self).case
        if case.get("edit"):
            case["edit"]()  # the pick itself must take the stage's pending edits
        camera = depsgraph.scene.camera.evaluated_get(depsgraph)
        view = usd_matrix(camera.matrix_world.inverted())
        projection = usd_matrix(camera.calc_matrix_camera(depsgraph, x=SIZE, y=SIZE))
        for k, purpose in enumerate(case.get("tag_sequence", ())):
            # one engine, its tags changed again and again (only the first change was taken, 2026-12-06)
            _bpy_hydra.engine_set_render_tags(self.engine_ptr, ["geometry", purpose])
            found = _bpy_hydra.engine_pick(self.engine_ptr, view, projection, SIZE // 2, SIZE // 2, SIZE, SIZE)
            type(self).picks[f"{k} {purpose}"] = found
        for name, (x, y) in (("centre", (SIZE // 2, SIZE // 2)), ("corner", (1, 1))):
            type(self).picks[name] = _bpy_hydra.engine_pick(self.engine_ptr, view, projection, x, y, SIZE, SIZE)


def picks(**case):
    PickTestEngine.case, PickTestEngine.picks = case, {}
    bpy.ops.render.render()
    return PickTestEngine.picks


def main():
    assert "pick" in _bpy_hydra.features
    bpy.utils.register_class(PickTestEngine)
    scene = bpy.context.scene
    scene.render.engine = "HYDRA_PICK_TEST"
    scene.render.resolution_x = scene.render.resolution_y = SIZE
    scene.render.resolution_percentage = 100
    scene.hydra.export_method = "HYDRA"
    cache = UsdUtils.StageCache.Get()
    plain, instanced = make_stage(False), make_stage(True)
    plain_id, instanced_id = cache.Insert(plain).ToLongInt(), cache.Insert(instanced).ToLongInt()
    failed = []

    def check(name, got, wanted):
        ok = got is None if wanted is None else got is not None and got[:3] == wanted
        print("PASS" if ok else "FAIL", name, "-", got)
        if not ok:
            failed.append(name)

    found = picks(id=plain_id)
    check("a prim, by its path in the stage", found["centre"], ("test", "/world/mover/cube", -1))
    check("nothing beside it", found["corner"], None)
    depth = found["centre"][3] if found["centre"] else -1.0
    check("its depth is inside the view", None if 0.0 < depth < 1.0 else depth, None)

    found = picks(id=instanced_id)
    check("a point instance, with its index", found["centre"], ("test", "/world/scatter/proto", 1))

    found = picks(id=plain_id, show=True)
    centre = found["centre"]
    check("Blender's own cube (no stage key) in front", None if centre and centre[0] == "" else centre, None)

    translate = UsdGeom.Xformable(plain.GetPrimAtPath("/world/mover")).GetOrderedXformOps()[0]
    found = picks(id=plain_id, edit=lambda: translate.Set(Gf.Vec3d(100, 0, 0)))
    check("a prim moved away since the render is not picked", found["centre"], None)

    purposes = make_purposes_stage()
    sequence = ("render", "proxy", "render", "proxy")
    found = picks(id=cache.Insert(purposes).ToLongInt(), tag_sequence=sequence)
    for k, purpose in enumerate(sequence):
        check(f"render tags changed {k + 1} times: the {purpose} cube", found[f"{k} {purpose}"],
              ("test", f"/world/{purpose}", -1))

    if failed:
        sys.exit(1)
    print("hydra_pick_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
