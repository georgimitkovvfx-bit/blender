# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: render settings between Python and a Hydra delegate (`_bpy_hydra.engine_set_render_setting`,
# `engine_create`'s delegate settings, `engine_render_setting_descriptors`; USD Nodes plan 29 › H, I3, I5): a value
# that cannot be converted raises its Python error instead of returning with it set (a SystemError later), and the
# descriptors are a list of (key, name, default).
# Run: blender --factory-startup -b --python tests/python/hydra_settings_test.py

import os
import sys
import tempfile

import bpy
import _bpy_hydra

HUGE = 10 ** 400  # no C long, no double: OverflowError


class SettingsTestEngine(bpy.types.HydraRenderEngine):
    bl_idname = "HYDRA_SETTINGS_TEST"
    bl_label = "Hydra Settings Test"
    bl_delegate_id = os.environ.get("HYDRA_STAGE_TEST_DELEGATE", "HdStormRendererPlugin")
    bl_use_gpu_context = bl_delegate_id == "HdStormRendererPlugin"

    results = {}

    def get_render_settings(self, engine_type):
        return {"aovToken:Combined": "color"}

    def render(self, depsgraph):
        results = type(self).results

        def raises(name, value, error):
            try:
                _bpy_hydra.engine_set_render_setting(self.engine_ptr, "usdnodes:test", value)
                results[name] = ("accepted", error.__name__)
            except error:
                results[name] = (error.__name__, error.__name__)

        raises("an int too large", HUGE, OverflowError)
        raises("a vector with a number too large", (1.0, 2.0, HUGE), OverflowError)
        raises("text that is not UTF-8", "\udc80", UnicodeEncodeError)
        _bpy_hydra.engine_set_render_setting(self.engine_ptr, "usdnodes:test", (1.0, 0.5, 0.25))
        results["a vector"] = ("set", "set")

        descriptors = _bpy_hydra.engine_render_setting_descriptors(self.engine_ptr)
        shapes = {(type(d), len(d), type(d[0]), type(d[1])) for d in descriptors}
        results["descriptors"] = ("list of (str, str, value)" if isinstance(descriptors, list) and shapes <= {
            (tuple, 3, str, str)} else repr(descriptors[:3]), "list of (str, str, value)")
        super().render(depsgraph)


def main():
    if "render_setting_descriptors" not in _bpy_hydra.features:
        print("hydra_settings_test: SKIP (no render_setting_descriptors)")
        return
    if os.environ.get("HYDRA_STAGE_TEST_ADDON"):
        import addon_utils
        addon_utils.enable(os.environ["HYDRA_STAGE_TEST_ADDON"])
    bpy.utils.register_class(SettingsTestEngine)
    scene = bpy.context.scene
    scene.render.engine = "HYDRA_SETTINGS_TEST"
    scene.render.resolution_x = scene.render.resolution_y = 16
    scene.render.resolution_percentage = 100
    scene.render.filepath = os.path.join(tempfile.gettempdir(), "hydra_settings_test.png")
    bpy.ops.render.render(write_still=True)

    results = dict(SettingsTestEngine.results)
    try:
        _bpy_hydra.engine_create(None, "FINAL", SettingsTestEngine.bl_delegate_id, {"usdnodes:test": HUGE})
        results["engine_create with a number too large"] = ("accepted", "OverflowError")
    except OverflowError:
        results["engine_create with a number too large"] = ("OverflowError", "OverflowError")
    if not results:
        results["render ran"] = ("no", "yes")

    failed = {name: result for name, result in results.items() if result[0] != result[1]}
    for name, (got, wanted) in results.items():
        print("FAIL" if name in failed else "PASS", name, "-", got if name not in failed else f"{got} (wanted {wanted})")
    if failed:
        sys.exit(1)
    print("hydra_settings_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
