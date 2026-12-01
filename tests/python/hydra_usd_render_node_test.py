# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: the USD Render compositor node (`CompositorNodeUSDRender`, feature "usd_render_node"; USD Nodes plan 33 >
# D1, ADR 0090): it declares the outputs it is told (ID properties `usdnodes_view_layer`, `usdnodes_passes`), reads
# them from the Render Result of a render job whose engine is not the scene's, and makes the pipeline render the
# scene when the compositor is on.
# Run: blender --factory-startup -b --python tests/python/hydra_usd_render_node_test.py

import os
import sys
import tempfile

import bpy
import _bpy_hydra
import numpy as np

COLOURS = {("beauty", "Combined"): (1.0, 0.0, 0.0, 1.0), ("hero", "Combined"): (0.0, 0.0, 1.0, 1.0),
           ("beauty", "spec"): (0.0, 0.0, 0.0), ("hero", "spec"): (0.0, 1.0, 0.0)}


class PassEngine(bpy.types.RenderEngine):
    bl_idname = "USDNODES_USD_RENDER_NODE_TEST"
    bl_label = "USD Render Node Test"
    bl_use_viewport_only = True
    bl_use_postprocess = True

    def update_render_passes(self, scene=None, renderlayer=None):
        self.register_pass(scene, renderlayer, "Combined", 4, "RGBA", "COLOR")
        self.register_pass(scene, renderlayer, "spec", 3, "RGB", "COLOR")

    def render(self, depsgraph):
        layer = depsgraph.view_layer.name
        result = self.begin_result(0, 0, self.resolution_x, self.resolution_y, layer=layer)
        for render_pass in result.layers[0].passes:
            colour = COLOURS[(layer, render_pass.name)][:render_pass.channels]
            render_pass.rect = np.tile(np.array(colour, np.float32), (self.resolution_x * self.resolution_y, 1))
        self.end_result(result)


def composite(scene, folder):
    path = os.path.join(folder, "comp.png")
    scene.render.filepath = path
    bpy.ops.render.render(write_still=True, engine=PassEngine.bl_idname, resolution=(8, 8), compositing="ON")
    image = bpy.data.images.load(path)
    colour = tuple(round(v) for v in image.pixels[0:3])
    bpy.data.images.remove(image)
    return colour


def main():
    results = {"feature": ("usd_render_node" in _bpy_hydra.features, True)}
    bpy.utils.register_class(PassEngine)
    scene = bpy.context.scene
    scene.view_layers[0].name = "beauty"
    scene.view_layers.new("hero")
    scene.render.image_settings.file_format = "PNG"
    scene.view_settings.view_transform = "Standard"  # colours compared as written (AgX would whiten cyan)
    folder = tempfile.mkdtemp()

    comp = bpy.data.node_groups.new("USD Comp", "CompositorNodeTree")
    comp.interface.new_socket("Image", in_out="OUTPUT", socket_type="NodeSocketColor")
    node = comp.nodes.new("CompositorNodeUSDRender")
    results["outputs before it is told"] = ([s.name for s in node.outputs], ["Image", "Alpha"])
    node["usdnodes_view_layer"] = "hero"
    node["usdnodes_passes"] = "Combined:4:COLOR,spec:3:COLOR"
    node.update()
    results["the outputs it is told"] = ([s.name for s in node.outputs], ["Image", "Alpha", "spec"])
    output = comp.nodes.new("NodeGroupOutput")
    link = comp.links.new(node.outputs["Image"], output.inputs[0])
    effect = scene.compositor_effects.new("USD Comp")
    effect.node_group = comp

    results["the hero layer's beauty, the job engine's"] = (composite(scene, folder), (0, 0, 1))
    comp.links.remove(link)
    comp.links.new(node.outputs["spec"], output.inputs[0])
    results["a pass of its own"] = (composite(scene, folder), (0, 1, 0))
    node["usdnodes_view_layer"] = "beauty"
    comp.links.new(node.outputs["Image"], output.inputs[0])
    results["another view layer"] = (composite(scene, folder), (1, 0, 0))

    # A cached frame (plan 33 > D4): the node reads its view layer's passes from a multilayer image instead.
    import OpenImageIO as oiio

    cache = os.path.join(folder, "cached.exr")
    names = ["beauty.Combined.R", "beauty.Combined.G", "beauty.Combined.B", "beauty.Combined.A",
             "hero.Combined.R", "hero.Combined.G", "hero.Combined.B", "hero.Combined.A",
             "hero.spec.R", "hero.spec.G", "hero.spec.B"]
    pixels = np.zeros((8, 8, len(names)), np.float32)
    pixels[..., 0:4] = (1, 1, 0, 1)   # beauty: yellow
    pixels[..., 4:8] = (0, 1, 1, 1)   # hero: cyan
    pixels[..., 8:11] = (1, 0, 1)     # hero spec: magenta
    spec = oiio.ImageSpec(8, 8, len(names), "float")
    spec.channelnames = tuple(names)
    out = oiio.ImageOutput.create(cache)
    out.open(cache, spec)
    out.write_image(pixels)
    out.close()
    node["usdnodes_image"] = bpy.data.images.load(cache)
    node["usdnodes_view_layer"] = "hero"
    node.update()
    comp.links.clear()
    comp.links.new(node.outputs["Image"], output.inputs[0])
    results["a cached frame's beauty"] = (composite(scene, folder), (0, 1, 1))
    comp.links.clear()
    comp.links.new(node.outputs["spec"], output.inputs[0])
    results["a cached frame's pass"] = (composite(scene, folder), (1, 0, 1))
    node["usdnodes_view_layer"] = "beauty"
    comp.links.clear()
    comp.links.new(node.outputs["Image"], output.inputs[0])
    results["a cached frame's other layer"] = (composite(scene, folder), (1, 1, 0))
    del node["usdnodes_image"]
    results["without it: the render again"] = (composite(scene, folder), (1, 0, 0))

    scene.compositor_effects.remove(effect)
    bpy.utils.unregister_class(PassEngine)
    failed = {name: result for name, result in results.items() if result[0] != result[1]}
    for name, (got, wanted) in results.items():
        print("FAIL" if name in failed else "PASS", name, "-", got if name not in failed else f"{got} (wanted {wanted})")
    if failed:
        sys.exit(1)
    print("hydra_usd_render_node_test: OK")


if __name__ == "__main__":
    try:
        main()
    except Exception:
        import traceback
        traceback.print_exc()
        sys.exit(1)
