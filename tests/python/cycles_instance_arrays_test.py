# SPDX-FileCopyrightText: 2026 Blender Authors
#
# SPDX-License-Identifier: GPL-2.0-or-later

# USDNODES: Geometry Nodes instances rendered by Cycles as instance arrays (USD Nodes plan 32 › B) render as Blender's
# own copies do. Two scenes, each rendered with the copies (CYCLES_INSTANCE_ARRAYS=0) and with the arrays, in separate
# processes: a scatter of small spheres (one level), and a scatter of trees, each a cube trunk whose own Geometry Nodes
# put a leaf on every corner (nested: the leaf's random id depends on both levels' ids). Every mesh is coloured by Object
# Info › Random. The arrays must be used (Cycles' log says so) and the images must match. Then the cases where the arrays
# once differed from the copies: a trunk disabled in renders (Blender places no leaves), Show Instancer off (only the
# leaves), a placed mesh with points too (left to the copies), the instancer's Object Info › Color and Generated
# coordinates From Instancer, and a local and a linked owner of the same name (both placed).
# Run: blender --factory-startup -b --python tests/python/cycles_instance_arrays_test.py [-- CPU|CUDA|OPTIX]

import os
import subprocess
import sys
import tempfile

import bpy

ARGS = sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else []
DEVICE = ARGS[0] if ARGS else "CPU"


def random_material(look: bool = False):
    """Object Info › Random through a red-blue ramp; `look`: times the object's colour and Generated From Instancer."""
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
    color = ramp.outputs["Color"]
    if look:
        by_object = nodes.new("ShaderNodeMix")
        by_object.data_type, by_object.blend_type = "RGBA", "MULTIPLY"
        by_object.inputs["Factor"].default_value = 1.0
        links.new(color, by_object.inputs["A"])
        links.new(info.outputs["Color"], by_object.inputs["B"])
        coordinates = nodes.new("ShaderNodeTexCoord")
        coordinates.from_instancer = True
        lifted = nodes.new("ShaderNodeVectorMath")
        lifted.operation = "ADD"
        lifted.inputs[1].default_value = (0.75, 0.75, 0.75)
        links.new(coordinates.outputs["Generated"], lifted.inputs[0])
        by_coordinates = nodes.new("ShaderNodeMix")
        by_coordinates.data_type, by_coordinates.blend_type = "RGBA", "MULTIPLY"
        by_coordinates.inputs["Factor"].default_value = 1.0
        links.new(by_object.outputs["Result"], by_coordinates.inputs["A"])
        links.new(lifted.outputs["Vector"], by_coordinates.inputs["B"])
        color = by_coordinates.outputs["Result"]
    links.new(color, diffuse.inputs["Color"])
    links.new(diffuse.outputs["BSDF"], output.inputs["Surface"])
    return material


def add_points(target) -> None:
    """Geometry Nodes: `target`'s mesh and a point on each of its vertices (another component Blender makes copies of)."""
    tree = bpy.data.node_groups.new("Points", "GeometryNodeTree")
    tree.interface.new_socket("Geometry", in_out="INPUT", socket_type="NodeSocketGeometry")
    tree.interface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")
    nodes, links = tree.nodes, tree.links
    group_in, group_out = nodes.new("NodeGroupInput"), nodes.new("NodeGroupOutput")
    points = nodes.new("GeometryNodeMeshToPoints")
    points.inputs["Radius"].default_value = 0.08
    join = nodes.new("GeometryNodeJoinGeometry")
    links.new(group_in.outputs[0], points.inputs["Mesh"])
    links.new(group_in.outputs[0], join.inputs[0])
    links.new(points.outputs["Points"], join.inputs[0])
    links.new(join.outputs[0], group_out.inputs[0])
    target.modifiers.new("Points", "NODES").node_group = tree


def place_on_points(target, instance, keep_own: bool) -> None:
    """Geometry Nodes: `instance` (Object Info › As Instance) on every point of `target`; `keep_own`: and its mesh."""
    tree = bpy.data.node_groups.new("Place", "GeometryNodeTree")
    tree.interface.new_socket("Geometry", in_out="INPUT", socket_type="NodeSocketGeometry")
    tree.interface.new_socket("Geometry", in_out="OUTPUT", socket_type="NodeSocketGeometry")
    nodes, links = tree.nodes, tree.links
    group_in, group_out = nodes.new("NodeGroupInput"), nodes.new("NodeGroupOutput")
    info = nodes.new("GeometryNodeObjectInfo")
    info.inputs["Object"].default_value = instance
    info.inputs["As Instance"].default_value = True
    on_points = nodes.new("GeometryNodeInstanceOnPoints")
    links.new(group_in.outputs[0], on_points.inputs["Points"])
    links.new(info.outputs["Geometry"], on_points.inputs["Instance"])
    if keep_own:
        join = nodes.new("GeometryNodeJoinGeometry")
        links.new(group_in.outputs[0], join.inputs[0])
        links.new(on_points.outputs["Instances"], join.inputs[0])
        links.new(join.outputs[0], group_out.inputs[0])
    else:
        links.new(on_points.outputs["Instances"], group_out.inputs[0])
    target.modifiers.new("Place", "NODES").node_group = tree


def scene(image: str, device: str, case: str) -> None:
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
    scene.render.image_settings.file_format = "PNG" if image.endswith(".png") else "OPEN_EXR"
    sun = bpy.data.objects.new("sun", bpy.data.lights.new("sun", "SUN"))
    sun.data.energy = 4.0
    scene.collection.objects.link(sun)
    camera = bpy.data.objects.new("camera", bpy.data.cameras.new("camera"))
    camera.location = (0, 0, 30)
    scene.collection.objects.link(camera)
    scene.camera = camera
    material = random_material(look=case == "look")

    if case in {"flat", "look", "components", "linked"}:
        bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=1, radius=0.25, location=(0, 0, -50))
        placed = bpy.context.active_object
        placed.data.materials.append(material)
        if case == "components":
            add_points(placed)
        if case == "look":
            placed.color = (0, 1, 0, 1)  # Blender's copies take the instancer's colour, not this
        if case == "linked":
            bpy.ops.mesh.primitive_grid_add(x_subdivisions=24, y_subdivisions=24, size=8, location=(5, 0, 0))
        else:
            bpy.ops.mesh.primitive_grid_add(x_subdivisions=49, y_subdivisions=49, size=20)
    else:
        bpy.ops.mesh.primitive_ico_sphere_add(subdivisions=1, radius=0.12, location=(0, 0, -60))
        leaf = bpy.context.active_object
        leaf.data.materials.append(material)
        bpy.ops.mesh.primitive_cube_add(size=0.5, location=(0, 0, -50))
        placed = bpy.context.active_object
        placed.data.materials.append(material)
        place_on_points(placed, leaf, keep_own=True)
        bpy.ops.mesh.primitive_grid_add(x_subdivisions=19, y_subdivisions=19, size=20)
    owner = bpy.context.active_object
    place_on_points(owner, placed, keep_own=False)
    if case == "look":
        owner.color = (1, 0.2, 1, 1)
    if case == "hidden":
        placed.hide_render = True  # its copies render, its leaves are not placed
    if case == "show_instancer":
        placed.show_instancer_for_render = False  # only its leaves render
    if case == "linked":
        # the same owner and sphere written to a library and linked back: a second "Grid" placing a second "Icosphere"
        library = os.path.join(os.path.dirname(image), "library.blend")
        bpy.data.libraries.write(library, {owner})
        owner.location = (-5, 0, 0)
        with bpy.data.libraries.load(library, link=True) as (source, linked):
            linked.objects = ["Grid"]
        scene.collection.objects.link(linked.objects[0])
    if case == "motion":
        # the owner moves across the shutter: every copy (and every nested leaf) moves with it
        scene.render.use_motion_blur = True
        scene.frame_set(1)
        owner.location = (0, 0, 0)
        owner.keyframe_insert("location", frame=1)
        owner.location = (1.5, 0, 0)
        owner.keyframe_insert("location", frame=2)
        scene.frame_set(1)

    scene.render.filepath = image
    bpy.ops.render.render(write_still=True)


def render(folder: str, case: str, arrays: bool) -> tuple:
    image = os.path.join(folder, f"{case}_{'arrays' if arrays else 'copies'}.exr")
    env = dict(os.environ, CYCLES_INSTANCE_ARRAYS="1" if arrays else "0")
    result = subprocess.run([bpy.app.binary_path, "--factory-startup", "-b", "--log", "cycles.*", "--log-level", "debug",
                             "--python", __file__, "--", DEVICE, "child", case, image],
                            env=env, capture_output=True, text=True, timeout=600)
    loaded = bpy.data.images.load(image)
    pixels = list(loaded.pixels)
    bpy.data.images.remove(loaded)
    return pixels, result.stdout + result.stderr


def check(folder: str, case: str, expected: str, tolerance: float = 2e-3, times: int = 1) -> float:
    copies, copies_log = render(folder, case, arrays=False)
    arrays, arrays_log = render(folder, case, arrays=True)
    assert arrays_log.count(expected) == times, f"{case}: {arrays_log[-2000:]}"
    assert "Instance arrays: Grid places" not in copies_log, f"{case}: CYCLES_INSTANCE_ARRAYS=0 keeps Blender's copies"
    difference = [abs(a - b) for a, b in zip(arrays, copies)]
    mean = sum(difference) / len(difference)
    worst = sum(1 for d in difference if d > 0.05) / len(difference)
    # the same random per copy: the same colours; the noise of 16 samples is the same (same seed, same geometry)
    assert mean < tolerance and worst < 5 * tolerance,         f"{case}: arrays against Blender's copies: mean {mean:.5f}, {worst:.2%} off"
    reds = sum(1 for i in range(0, len(copies), 4) if copies[i] > copies[i + 2] + 0.1)
    blues = sum(1 for i in range(0, len(copies), 4) if copies[i + 2] > copies[i] + 0.1)
    assert reds > 50 and blues > 50, f"{case}: the copies' random spreads the colours (reds {reds}, blues {blues})"
    return mean, arrays


def main() -> None:
    if "child" in ARGS:
        scene(ARGS[-1], DEVICE, ARGS[-2])
        return
    with tempfile.TemporaryDirectory() as folder:
        flat, _ = check(folder, "flat", "Instance arrays: Grid places 2500 copies through 1 chains")
        # 400 trees: 400 trunks and 3 200 leaves, two chains (the trunk's, and the leaf's through the tree)
        nested, still = check(folder, "nested", "Instance arrays: Grid places 3600 copies through 2 chains")
        # the same forest moving with motion blur: each copy's steps found again by its instance id at every motion
        # time; interpolated per level instead of per object, so equal within a little noise
        motion, blurred = check(folder, "motion", "Instance arrays: Grid places 3600 copies through 2 chains",
                                tolerance=0.01)
        # a trunk disabled in renders: its 400 copies, no leaves (one chain)
        hidden, _ = check(folder, "hidden", "Instance arrays: Grid places 400 copies through 1 chains")
        # Show Instancer off on the trunk: the 3 200 leaves only (its own chain places nothing)
        shown, _ = check(folder, "show_instancer", "Instance arrays: Grid places 3200 copies through 2 chains")
        # points on the placed sphere: Blender makes copies of them, so the owner keeps its copies
        components, _ = check(folder, "components", "keeps its copies (a placed object with other components")
        # the instancer's colour and Generated From Instancer (-0.5 for a Geometry Nodes instance)
        look, _ = check(folder, "look", "Instance arrays: Grid places 2500 copies through 1 chains")
        # a local and a linked "Grid": each its own arrays
        linked, _ = check(folder, "linked", "Instance arrays: Grid places 625 copies through 1 chains", times=2)
    # and blurred: not the still forest (a motion blur silently off would match its copies too)
    changed = sum(1 for i in range(0, len(still), 4) if abs(still[i] - blurred[i]) > 0.1)
    assert changed > 0.05 * len(still) / 4, f"motion blur: only {changed} pixels differ from the still forest"
    print(f"CYCLES_INSTANCE_ARRAYS_TEST OK ({DEVICE}): mean difference {flat:.5f} (one level), {nested:.5f} (nested), "
          f"{motion:.5f} (motion blur), {hidden:.5f} (trunk disabled), {shown:.5f} (Show Instancer off), "
          f"{components:.5f} (points), {look:.5f} (colour, Generated), {linked:.5f} (local and linked)")


if __name__ == "__main__":
    try:
        main()
    except AssertionError as error:
        print(f"CYCLES_INSTANCE_ARRAYS_TEST FAILED: {error}")
        sys.exit(1)
