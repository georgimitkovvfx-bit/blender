# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: render jobs with their own engine and resolution (`render.render(engine=…, resolution=…)`, feature
# "render_job"; USD Nodes plan 33 > C, ADR 0090): the scene's render settings are neither used nor changed, a
# viewport-only engine renders, its passes are in the result, and the next plain render is the scene's own again.
# Run: blender --factory-startup -b --python tests/python/hydra_render_job_test.py

import os
import sys
import tempfile

import bpy
import _bpy_hydra
import numpy as np

RENDERED = []
FRAMES = []
ENGINES_MADE = []


class JobEngine(bpy.types.RenderEngine):
    bl_idname = "USDNODES_RENDER_JOB_TEST"
    bl_label = "Render Job Test"
    bl_use_viewport_only = True
    bl_use_postprocess = True

    def update_render_passes(self, scene=None, renderlayer=None):
        self.register_pass(scene, renderlayer, "Combined", 4, "RGBA", "COLOR")
        self.register_pass(scene, renderlayer, "spec", 3, "RGB", "COLOR")

    def render(self, depsgraph):
        if not getattr(self, "counted", False):  # a kept (persistent) engine is the same Python object
            self.counted = True
            ENGINES_MADE.append(self.bl_idname)
        camera = self.camera_override.name if self.camera_override else None
        RENDERED.append((self.bl_idname, self.resolution_x, self.resolution_y, camera))
        FRAMES.append((depsgraph.scene.frame_current, depsgraph.view_layer.name))
        result = self.begin_result(0, 0, self.resolution_x, self.resolution_y)
        for render_pass in result.layers[0].passes:
            colour = (1.0, 1.0, 0.0, 1.0)[:render_pass.channels] if render_pass.name == "spec" else \
                (0.0, 0.0, 1.0, 1.0)[:render_pass.channels]
            render_pass.rect = np.tile(np.array(colour, np.float32), (self.resolution_x * self.resolution_y, 1))
        self.end_result(result)


OtherJobEngine = type("OtherJobEngine", (bpy.types.RenderEngine,), {
    "bl_idname": "USDNODES_RJ_OTHER_TEST", "bl_label": "Render Job Other Test", "bl_use_viewport_only": True,
    "bl_use_postprocess": True, "update_render_passes": JobEngine.update_render_passes, "render": JobEngine.render})
"""Another engine type (not a subclass: Blender would register the two as one)."""


class BakeEngine(bpy.types.RenderEngine):
    """Bakes, and tells which engine object did it (USD Nodes plan 37 > E10)."""
    bl_idname = "USDNODES_RJ_BAKE_TEST"
    bl_label = "Render Job Bake Test"
    baked = []

    def render(self, depsgraph):
        pass

    def bake(self, depsgraph, obj, pass_type, pass_filter, width, height):
        BakeEngine.baked.append(self.bl_idname)


class StormJobEngine(bpy.types.HydraRenderEngine):
    bl_idname = "USDNODES_RENDER_JOB_STORM_TEST"
    bl_label = "Render Job Storm Test"
    bl_use_viewport_only = True
    bl_use_gpu_context = True
    bl_delegate_id = "HdStormRendererPlugin"

    def get_render_settings(self, engine_type):
        return {"aovToken:Combined": "color"}


class FailingAfterSyncEngine(StormJobEngine):
    """Its second render's update fails before the sync (USD Nodes plan 33 > G, the user's crash: a Live render after
    the stage it held had ended). Blender still calls render: it must not crash — not on an engine that never synced,
    nor on a kept (persistent) one whose previous render's depsgraph is freed."""
    bl_idname = "USDNODES_RJ_FAIL_TEST"
    bl_label = "Render Job Failing Kept Test"
    calls = 0

    def update(self, data, depsgraph):
        FailingAfterSyncEngine.calls += 1
        if FailingAfterSyncEngine.calls > 1:
            # As USD Nodes' engine did: the renderer made, then an error before its sync.
            self.engine_ptr = self.engine_ptr or _bpy_hydra.engine_create(self, "FINAL", self.bl_delegate_id)
            raise RuntimeError("the second update fails before syncing")
        super().update(data, depsgraph)


def written_size(path):
    image = bpy.data.images.load(path)
    size = tuple(image.size)
    bpy.data.images.remove(image)
    return size


def main():
    results = {"feature": ("render_job" in _bpy_hydra.features, True)}
    bpy.utils.register_class(JobEngine)
    bpy.utils.register_class(StormJobEngine)
    scene = bpy.context.scene
    scene.render.resolution_x, scene.render.resolution_y, scene.render.resolution_percentage = 64, 64, 50
    scene.render.use_border = True  # a job renders without the scene's border
    scene.render.border_min_x, scene.render.border_max_x = 0.0, 0.5
    scene.render.image_settings.file_format = "PNG"
    folder = tempfile.mkdtemp()

    # A job: its engine (viewport-only), resolution and camera; the scene's settings untouched.
    job_camera = bpy.data.objects.new("JobCam", bpy.data.cameras.new("JobCam"))
    scene.collection.objects.link(job_camera)
    scene_camera = scene.camera
    scene.render.filepath = os.path.join(folder, "job.png")
    bpy.ops.render.render(write_still=True, engine=JobEngine.bl_idname, resolution=(40, 20), camera="JobCam")
    results["the job's engine, size and camera"] = (list(RENDERED), [(JobEngine.bl_idname, 40, 20, "JobCam")])
    results["the scene's camera untouched"] = (scene.camera, scene_camera)
    results["written at the job's size"] = (written_size(scene.render.filepath), (40, 20))
    results["the scene's engine untouched"] = (scene.render.engine, "BLENDER_EEVEE")
    results["the scene's resolution untouched"] = (
        (scene.render.resolution_x, scene.render.resolution_y, scene.render.resolution_percentage), (64, 64, 50))

    # Its own passes reach the compositor through the result (the scene's Render Layers node lists the scene
    # engine's passes, plan 33 > spike: a job's passes come through our own compositor node later).
    scene.render.image_settings.media_type = "MULTI_LAYER_IMAGE"
    scene.render.filepath = os.path.join(folder, "job.exr")
    bpy.ops.render.render(write_still=True, engine=JobEngine.bl_idname, resolution=(40, 20))
    import OpenImageIO as oiio
    image, names, index = oiio.ImageInput.open(scene.render.filepath), set(), 0
    while image.seek_subimage(index, 0):
        names |= {c.rsplit(".", 1)[0].split(".", 1)[-1] for c in image.spec().channelnames}
        index += 1
    results["the job engine's passes in the result"] = ("spec" in names, True)

    # An animation over a frame list, on the job's view layers only (plan 33 > C3): a shot's frames, its passes.
    scene.view_layers[0].name = "beauty"
    scene.view_layers.new("hero")
    scene.render.image_settings.media_type = "IMAGE"
    scene.render.image_settings.file_format = "PNG"
    scene.render.filepath = os.path.join(folder, "anim_")
    frame_before = scene.frame_current
    FRAMES.clear()
    bpy.ops.render.render(animation=True, engine=JobEngine.bl_idname, resolution=(8, 8), frames="3,5-6",
                          view_layers="hero")
    results["the job's frames, on its view layers"] = (list(FRAMES), [(3, "hero"), (5, "hero"), (6, "hero")])
    results["the scene's frame back"] = (scene.frame_current, frame_before)
    FRAMES.clear()
    bpy.ops.render.render(animation=True, engine=JobEngine.bl_idname, resolution=(8, 8), frames="2",
                          view_layers="beauty, hero")
    results["several view layers"] = (sorted(FRAMES), [(2, "beauty"), (2, "hero")])
    # USD Nodes plan 37 > E9: what does not read is an error, not another render.
    for frames, layers, wanted in (("10-5", "", "runs backwards"), ("abc", "", "no frame or range"),
                                   ("1-2000000", "", "no frame or range"), ("1", "nowhere", "no view layer")):
        FRAMES.clear()
        try:
            bpy.ops.render.render(animation=True, engine=JobEngine.bl_idname, resolution=(8, 8), frames=frames,
                                  view_layers=layers)
            told = "rendered"
        except RuntimeError as error:
            told = wanted if wanted in str(error) else str(error)
        results[f"frames {frames!r}, view layers {layers!r}: an error"] = ((told, list(FRAMES)), (wanted, []))
    results["an animation writes the scene's output"] = (sorted(os.listdir(folder))[:2], ["anim_0002.png",
                                                                                         "anim_0003.png"])
    for name in os.listdir(folder):
        if name.startswith("anim_"):
            os.remove(os.path.join(folder, name))
    bpy.ops.render.render(animation=True, engine=JobEngine.bl_idname, resolution=(8, 8), frames="4",
                          write_output=False)
    results["a job without output writes nothing"] = ([n for n in os.listdir(folder) if n.startswith("anim_")], [])

    # A job's compositing (plan 33 > C4): the scene's comp turns the engine's blue into green.
    comp = bpy.data.node_groups.new("Job Comp", "CompositorNodeTree")
    comp.interface.new_socket("Image", in_out="OUTPUT", socket_type="NodeSocketColor")
    rgb = comp.nodes.new("CompositorNodeRGB")
    rgb.outputs[0].default_value = (0.0, 1.0, 0.0, 1.0)
    comp.links.new(rgb.outputs[0], comp.nodes.new("NodeGroupOutput").inputs[0])
    effect = scene.compositor_effects.new("Job Comp")
    effect.node_group = comp
    scene.render.image_settings.media_type = "IMAGE"
    scene.render.image_settings.file_format = "PNG"

    def written_colour(**options):
        path = os.path.join(folder, "comp.png")
        scene.render.filepath = path
        bpy.ops.render.render(write_still=True, engine=JobEngine.bl_idname, resolution=(8, 8), **options)
        image = bpy.data.images.load(path)
        colour = tuple(round(v) for v in image.pixels[0:3])
        bpy.data.images.remove(image)
        return colour

    scene.render.use_compositing = True
    results["compositing: the scene's (on)"] = (written_colour(), (0, 1, 0))
    results["compositing: off for the job"] = (written_colour(compositing="OFF"), (0, 0, 1))
    scene.render.use_compositing = False
    results["compositing: the scene's (off)"] = (written_colour(), (0, 0, 1))
    results["compositing: on for the job"] = (written_colour(compositing="ON"), (0, 1, 0))
    results["the scene's Compositing untouched"] = (scene.render.use_compositing, False)

    # A job's own effects (plan 33 > D2): its node group composites instead of the scene's effects.
    own = bpy.data.node_groups.new("Job Own Comp", "CompositorNodeTree")
    own.interface.new_socket("Image", in_out="OUTPUT", socket_type="NodeSocketColor")
    red = own.nodes.new("CompositorNodeRGB")
    red.outputs[0].default_value = (1.0, 0.0, 0.0, 1.0)
    own.links.new(red.outputs[0], own.nodes.new("NodeGroupOutput").inputs[0])
    results["a job's own effects"] = (written_colour(compositing="ON", effects="Job Own Comp"), (1, 0, 0))
    results["the scene's effects untouched"] = ([e.node_group.name for e in scene.compositor_effects],
                                                ["Job Comp"])
    results["the next render: the scene's effects"] = (written_colour(compositing="ON"), (0, 1, 0))

    # A job's own output (plan 33 > D3): the composite of each frame, to its own path and format; the scene's output
    # path gets nothing.
    scene.render.filepath = os.path.join(folder, "scene_out_")
    output = os.path.join(folder, "job_out", "comp_####.png")
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8), compositing="ON", output=output)
    still = os.path.join(folder, "job_out", f"comp_{scene.frame_current:04d}.png")
    results["a still to the job's output"] = (os.path.isfile(still), True)
    if os.path.isfile(still):
        image = bpy.data.images.load(still)
        results["the composite (green) in it"] = (tuple(round(v) for v in image.pixels[0:3]), (0, 1, 0))
        bpy.data.images.remove(image)
    bpy.ops.render.render(animation=True, engine=JobEngine.bl_idname, resolution=(8, 8), frames="2-3",
                          write_output=False, output=os.path.join(folder, "job_out", "anim_####.exr"))
    results["an animation's frames to the job's output"] = (
        sorted(n for n in os.listdir(os.path.join(folder, "job_out")) if n.startswith("anim_")),
        ["anim_0002.exr", "anim_0003.exr"])
    results["nothing to the scene's output"] = ([n for n in os.listdir(folder) if n.startswith("scene_out_")], [])
    scene.compositor_effects.remove(effect)

    # A persistent job keeps its engine for the next render (plan 33 > G1: Live), until freed.
    _bpy_hydra.render_job_free(scene)
    ENGINES_MADE.clear()
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8), persistent=True)
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8), persistent=True)
    results["a persistent job's engine made once for two renders"] = (len(ENGINES_MADE), 1)
    _bpy_hydra.render_job_free(scene)
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8), persistent=True)
    results["after render_job_free: a new engine"] = (len(ENGINES_MADE), 2)
    _bpy_hydra.render_job_free(scene)
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8))
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8))
    results["a plain job's engine made for every render"] = (len(ENGINES_MADE), 4)

    # A kept engine renders for its own type only: a job with another engine (or F12 after Live) gets its own.
    bpy.utils.register_class(OtherJobEngine)
    ENGINES_MADE.clear()
    RENDERED.clear()
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8), persistent=True)
    bpy.ops.render.render(engine=OtherJobEngine.bl_idname, resolution=(8, 8), persistent=True)
    results["a kept engine is not used for another engine"] = (
        list(dict.fromkeys(name for name, *_ in RENDERED)), [JobEngine.bl_idname, OtherJobEngine.bl_idname])
    results["render_job_free says it freed"] = (_bpy_hydra.render_job_free(scene), True)
    results["render_job_stop without a render leaves no break"] = (_bpy_hydra.render_job_stop(), None)
    bpy.utils.unregister_class(OtherJobEngine)

    # The next plain render is the scene's own again (Workbench: fast, no window).
    RENDERED.clear()
    scene.render.engine = "BLENDER_WORKBENCH"
    scene.render.use_border = False
    scene.render.image_settings.media_type = "IMAGE"
    scene.render.image_settings.file_format = "PNG"
    scene.render.filepath = os.path.join(folder, "plain.png")
    bpy.ops.render.render(write_still=True)
    results["a plain render after: the scene's engine"] = (list(RENDERED), [])
    results["a plain render after: the scene's size"] = (written_size(scene.render.filepath), (32, 32))

    # Blender's Hydra engine renders at the job's size too (it read the scene's before).
    scene.render.filepath = os.path.join(folder, "storm.png")
    bpy.ops.render.render(write_still=True, engine=StormJobEngine.bl_idname, resolution=(48, 24))
    results["Hydra at the job's size"] = (written_size(scene.render.filepath), (48, 24))

    # USD Nodes plan 37 > E10: a bake after a kept job engine of another type bakes with its own engine.
    bpy.utils.register_class(BakeEngine)
    scene.render.engine = BakeEngine.bl_idname  # first: changing the scene's engine frees kept engines
    bpy.ops.render.render(engine=JobEngine.bl_idname, resolution=(8, 8), persistent=True)
    bpy.ops.mesh.primitive_plane_add()
    plane = bpy.context.active_object
    material = bpy.data.materials.new("baked")
    plane.data.materials.append(material)
    tree = material.node_tree
    target = tree.nodes.new("ShaderNodeTexImage")
    target.image = bpy.data.images.new("baked", 8, 8)
    tree.nodes.active = target
    BakeEngine.baked.clear()
    try:
        bpy.ops.object.bake(type="EMIT")
    except RuntimeError as error:
        print("bake:", error)
    results["a bake after another engine's kept job: its own engine"] = (BakeEngine.baked, [BakeEngine.bl_idname])
    scene.render.engine = "BLENDER_EEVEE"
    _bpy_hydra.render_job_free(scene)
    bpy.utils.unregister_class(BakeEngine)

    # An update that fails: the render goes on without a crash (a kept engine never uses a freed depsgraph).
    bpy.utils.register_class(FailingAfterSyncEngine)
    bpy.ops.render.render(engine=FailingAfterSyncEngine.bl_idname, resolution=(8, 8), persistent=True)
    bpy.ops.render.render(engine=FailingAfterSyncEngine.bl_idname, resolution=(8, 8), persistent=True)
    results["a render whose update failed: no crash"] = (FailingAfterSyncEngine.calls > 1, True)
    _bpy_hydra.render_job_free(scene)
    bpy.utils.unregister_class(FailingAfterSyncEngine)

    bpy.utils.unregister_class(StormJobEngine)
    bpy.utils.unregister_class(JobEngine)
    failed = {name: result for name, result in results.items() if result[0] != result[1]}
    for name, (got, wanted) in results.items():
        print("FAIL" if name in failed else "PASS", name, "-", got if name not in failed else f"{got} (wanted {wanted})")
    if failed:
        sys.exit(1)
    print("hydra_render_job_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
