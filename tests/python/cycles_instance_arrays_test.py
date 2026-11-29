# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: Geometry Nodes instances rendered by Cycles as instance arrays (USD Nodes plan 32 › B1) render as Blender's
# own copies do: a scatter of small spheres whose colour is Object Info › Random, rendered with the copies
# (CYCLES_INSTANCE_ARRAYS=0) and with the arrays, in two processes. The arrays must be used (Cycles' log says so) and
# the images must match (each copy keeps Blender's random id).
# Run: blender --factory-startup -b --python tests/python/cycles_instance_arrays_test.py [-- CPU|CUDA|OPTIX]

import os
import subprocess
import sys
import tempfile

import bpy

DEVICE = sys.argv[sys.argv.index("--") + 1] if "--" in sys.argv and len(sys.argv) > sys.argv.index("--") + 1 else "CPU"


def scene(image: str, device: str) -> None:
    """The child process: build the scene and render it to `image`."""
    for ob in list(bpy.data.objects):
        bpy.data.objects.remove(ob)
    scene = bpy.context.scene
    scene.render.engine = "CYCLES"
    if device != "CPU":
        prefs = bpy.context.preferences.addons["cycles"].preferences
        prefs.compute_device_type = device
        prefs.get_devices()
        for d in prefs.devices:
            d.use = d.type == device
        scene.cycles.device = "GPU"
    scene.cycles.samples = 16
    scene.cycles.seed = 3
    scene.cycles.use_denoising = False
    scene.render.resolution_x = scene.render.resolution_y = 96
    scene.render.image_settings.file_format = ("PNG" if image.endswith(".png") else "OPEN_EXR")
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
    sun.data.energy = 4.0
    scene.collection.objects.link(sun)

    camera = bpy.data.objects.new("camera", bpy.data.cameras.new("camera"))
    camera.location = (0, 0, 30)
    scene.collection.objects.link(camera)
    scene.camera = camera

    material = bpy.data.materials.new("random")
    nodes, links = material.node_tree.nodes, material.node_tree.links
    nodes.clear()
    info = nodes.new("ShaderNodeObjectInfo")
    ramp = nodes.new("ShaderNodeValToRGB")
    ramp.color_ramp.elements[0].color = (1, 0, 0, 1)
    ramp.color_ramp.elements[1].color = (0, 0, 1, 1)
    diffuse = nodes.new("ShaderNodeBsdfDiffuse")
    output = nodes.new("ShaderNodeOutputMaterial")
    links.new(info.outputs["Random"], ramp.inputs["Fac"])
    links.new(ramp.outputs["Color"], diffuse.inputs["Color"])
    links.new(diffuse.outputs["BSDF"], output.inputs["Surface"])

    bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=1, radius=0.25, location=(0, 0, -50))
    sphere = bpy.context.active_object
    sphere.data.materials.append(material)
    bpy.ops.mesh.primitive_grid_add(x_subdivisions=49, y_subdivisions=49, size=20)
    grid = bpy.context.active_object

    tree = bpy.data.node_groups.new("Scatter", "GeometryNodeTree")
    tree.interface.new_socket("Geometry", in_out="INPUT", socket_type="NodeSocketGeometry")
    tree.interface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")
    group_in, group_out = tree.nodes.new("NodeGroupInput"), tree.nodes.new("NodeGroupOutput")
    object_info = tree.nodes.new("GeometryNodeObjectInfo")
    object_info.inputs["Object"].default_value = sphere
    object_info.inputs["As Instance"].default_value = True
    on_points = tree.nodes.new("GeometryNodeInstanceOnPoints")
    tree.links.new(group_in.outputs[0], on_points.inputs["Points"])
    tree.links.new(object_info.outputs["Geometry"], on_points.inputs["Instance"])
    tree.links.new(on_points.outputs["Instances"], group_out.inputs[0])
    grid.modifiers.new("Scatter", "NODES").node_group = tree

    scene.render.filepath = image
    bpy.ops.render.render(write_still=True)


def render(folder: str, arrays: bool) -> tuple:
    image = os.path.join(folder, f"{'arrays' if arrays else 'copies'}.exr")
    env = dict(os.environ, CYCLES_INSTANCE_ARRAYS="1" if arrays else "0")
    result = subprocess.run([bpy.app.binary_path, "--factory-startup", "-b", "--log", "cycles.*", "--log-level", "debug",
                             "--python", __file__, "--", DEVICE, "child", image],
                            env=env, capture_output=True, text=True, timeout=600)
    loaded = bpy.data.images.load(image)
    pixels = list(loaded.pixels)
    bpy.data.images.remove(loaded)
    return pixels, result.stdout + result.stderr


def main() -> None:
    if "child" in sys.argv:
        scene(sys.argv[-1], DEVICE)
        return
    with tempfile.TemporaryDirectory() as folder:
        copies, copies_log = render(folder, arrays=False)
        arrays, arrays_log = render(folder, arrays=True)
    assert "Instance arrays: Grid places 2500 copies" in arrays_log, arrays_log[-2000:]
    assert "Instance arrays: Grid places" not in copies_log, "CYCLES_INSTANCE_ARRAYS=0 keeps Blender's copies"
    difference = [abs(a - b) for a, b in zip(arrays, copies)]
    mean = sum(difference) / len(difference)
    worst = sum(1 for d in difference if d > 0.05) / len(difference)
    # the same random per copy: the same colours; the noise of 16 samples is the same (same seed, same geometry)
    assert mean < 2e-3 and worst < 0.01, f"arrays against Blender's copies: mean {mean:.5f}, {worst:.2%} off"
    reds = sum(1 for i in range(0, len(copies), 4) if copies[i] > copies[i + 2] + 0.1)
    blues = sum(1 for i in range(0, len(copies), 4) if copies[i + 2] > copies[i] + 0.1)
    assert reds > 50 and blues > 50, f"the copies' random spreads the colours (reds {reds}, blues {blues})"
    print(f"CYCLES_INSTANCE_ARRAYS_TEST OK ({DEVICE}): mean difference {mean:.5f}")


try:
    main()
except AssertionError as error:
    print(f"CYCLES_INSTANCE_ARRAYS_TEST FAILED: {error}")
    sys.exit(1)
