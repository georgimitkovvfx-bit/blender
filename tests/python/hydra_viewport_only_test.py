# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: viewport-only render engines (`bl_use_viewport_only`, feature "viewport_only_engines"; USD Nodes plan 33 > A,
# ADR 0090): not offered as the scene's render engine, still a 3D viewport's own engine; a scene that already uses one
# keeps it.
# Run: blender --factory-startup -b --python tests/python/hydra_viewport_only_test.py

import sys

import bpy
import _bpy_hydra


def engine_class(viewport_only):
    return type("ViewportOnlyTestEngine", (bpy.types.RenderEngine,), {
        "bl_idname": "USDNODES_VIEWPORT_ONLY_TEST",
        "bl_label": "Viewport Only Test",
        "bl_use_viewport_only": viewport_only,
    })


def scene_accepts(scene, idname):
    try:
        scene.render.engine = idname
        return True
    except TypeError:
        return False


def main():
    results = {}
    scene = bpy.context.scene
    results["feature"] = ("viewport_only_engines" in _bpy_hydra.features, True)

    # A scene that chose the engine before it became viewport-only (a file from before) keeps it.
    plain = engine_class(False)
    bpy.utils.register_class(plain)
    scene.render.engine = plain.bl_idname
    bpy.utils.unregister_class(plain)
    only = engine_class(True)
    bpy.utils.register_class(only)
    results["a scene that uses it keeps it"] = (scene.render.engine, only.bl_idname)
    results["and may set it again"] = (scene_accepts(scene, only.bl_idname), True)

    # Any other scene: not offered.
    scene.render.engine = "CYCLES"
    results["no longer offered once left"] = (scene_accepts(scene, only.bl_idname), False)
    other = bpy.data.scenes.new("other")
    results["not offered to another scene"] = (scene_accepts(other, only.bl_idname), False)
    results["other engines still offered"] = (scene_accepts(other, "BLENDER_WORKBENCH"), True)

    # A 3D viewport's own engine (a string, ADR 0089) takes it.
    shading = None
    for screen in bpy.data.screens:
        for area in screen.areas:
            if area.type == "VIEW_3D":
                shading = area.spaces[0].shading
                break
        if shading is not None:
            break
    if shading is not None:
        shading.render_engine = only.bl_idname
        results["a viewport's own engine"] = (shading.render_engine, only.bl_idname)
        shading.render_engine = ""
    bpy.utils.unregister_class(only)

    failed = {name: result for name, result in results.items() if result[0] != result[1]}
    for name, (got, wanted) in results.items():
        print("FAIL" if name in failed else "PASS", name, "-", got if name not in failed else f"{got} (wanted {wanted})")
    if failed:
        sys.exit(1)
    print("hydra_viewport_only_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
