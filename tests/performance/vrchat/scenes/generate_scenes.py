"""Create repeatable small, medium and large Blender fixtures."""

import argparse
from pathlib import Path
import sys

import bpy

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from harness.config import OUTPUT, SCALES, SCENES
from scenes.common import (
    TARGET, area_light, box, camera_rig, collection, collection_instance,
    edit_grid, linked_duplicate, make_materials, make_textures, seeded_rng,
)


def table(parent, materials, target_name="TableTop", position=(0, 0, 0)):
    x, y, z = position
    top = box(target_name, (x, y, z + .85), (1.6, .9, .16), materials[0], parent)
    bevel = top.modifiers.new("Rounded edges", "BEVEL")
    bevel.width, bevel.segments = .045, 3
    for index, (dx, dy) in enumerate([(-.68, -.34), (-.68, .34), (.68, -.34), (.68, .34)]):
        box(f"Leg_{index}", (x + dx, y + dy, z + .38), (.13, .13, .76), materials[1], parent)
    return top


def prop(root, mats, scale):
    prop_parts = collection("Table and lamp", root)
    top = table(prop_parts, mats, TARGET)
    shelf = box("Shelf slat", (0, -.30, .34), (1.35, .12, .08), mats[0], prop_parts)
    array = shelf.modifiers.new("Shelf repeats", "ARRAY")
    array.count = 5
    array.relative_offset_displace = (0, 1.25, 0)
    box("Lamp base", (.48, .10, .98), (.26, .24, .09), mats[1], prop_parts)
    box("Lamp stem", (.48, .10, 1.18), (.075, .075, .4), mats[1], prop_parts)
    shade = box("Lamp shade", (.48, .10, 1.41), (.47, .42, .28), mats[2], prop_parts)
    sub = shade.modifiers.new("Soft shade", "SUBSURF")
    sub.levels = sub.render_levels = 2
    area_light("Key", (1, -3, 4), (0, 0, .8), 380, 3, root)
    area_light("Fill", (-2, 2, 2), (0, 0, .8), 210, 2, root)
    box("Studio floor", (0, 0, -.1), (30, 30, .2), mats[3], root)
    stock = collection("Stock props", root)
    for index in range(scale.prop_duplicates):
        obj = linked_duplicate(top, f"Stock_{index:04d}", (5 + index % 15, 4 + index // 15, .85), stock)
        obj.material_slots[0].link = "OBJECT"
        obj.material_slots[0].material = mats[index % len(mats)]
    target = (0, 0, .75)
    return [
        (name, eye, target) for name, eye in (
            ("Front", (0, -3, 1.45)), ("Side", (3, 0, 1.6)), ("Rear", (0, 3, 1.7)),
            ("Diagonal", (-2.4, -2.4, 2.4)), ("Overhead", (-.2, -.3, 3.8)),
            ("Low", (2.2, -2, .65)),
        )
    ]


def room(root, mats, scale):
    architecture = collection("Architecture", root)
    box("Floor", (0, 0, -.11), (18, 14, .22), mats[0], architecture)
    box("Ceiling", (0, 0, 4.2), (18, 14, .2), mats[2], architecture)
    box("Back wall", (0, 7, 2.05), (18, .2, 4.1), mats[2], architecture)
    box("Left wall", (-9, 0, 2.05), (.2, 14, 4.1), mats[3], architecture)
    box("Window sill", (9, 0, .50), (.2, 14, 1), mats[3], architecture)
    box("Window header", (9, 0, 3.68), (.2, 14, .85), mats[3], architecture)
    for index in range(8):
        box(f"Window mullion {index}", (9, -7 + 2 * index, 2.15), (.2, .18, 2.45), mats[1], architecture)
    furniture = collection("Furniture", root)
    table(furniture, mats, TARGET)
    template = collection("Chair template")
    seat = box("Seat", (0, 0, .48), (.48, .46, .13), mats[1], template)
    box("Seat back", (0, .2, .71), (.48, .09, .47), mats[0], template)
    rng = seeded_rng("room")
    for index in range(scale.furniture):
        point = (index % 24 * .68 - 7.9, index // 24 * .54 - 5.8, 0)
        if index % 2 == 0:
            instance = collection_instance(template, f"Chair {index:04d}", point, furniture)
            instance.rotation_euler.z = rng.uniform(-.2, .2)
        else:
            obj = linked_duplicate(seat, f"Seat {index:04d}", (point[0], point[1], .48), furniture)
            obj.material_slots[0].link = "OBJECT"
            obj.material_slots[0].material = mats[index % len(mats)]
    area_light("Ceiling light", (0, 0, 3.8), (0, 0, 0), 880, 5, root)
    area_light("Window light", (9.5, -1, 3), (0, 0, .5), 1400, 5, root)
    return [
        ("Entrance", (0, -6, 1.7), (0, 0, 1)),
        ("Seated", (-1.4, -1.4, 1.15), (1, 2, .9)),
        ("Diagonal", (-7, -5, 3), (3, 2, .9)),
        ("Window", (7.8, 1, 2), (0, 0, .8)),
        ("Rear", (0, 5.5, 1.7), (0, 0, .9)),
        ("Furniture", (3, 2, 1.6), (0, 0, .8)),
    ]


def world(root, mats, scale):
    plaza = collection("Plaza", root)
    table(plaza, mats, TARGET)
    box("Plaza floor", (0, 0, -.12), (12, 12, .24), mats[0], plaza)
    area_light("Plaza light", (1, -2, 7), (0, 0, 0), 2000, 6, plaza)
    template = collection("Bench template")
    base = box("Bench seat", (0, 0, .48), (1.4, .4, .18), mats[0], template)
    box("Bench stand", (0, 0, .21), (.4, .28, .42), mats[1], template)
    districts = collection("Districts", root)
    rng = seeded_rng("world")
    for index in range(scale.zones):
        x, y = index % 8 * 10 - 10, index // 8 * 12 + 10
        zone = collection(f"Zone {index:02d}", districts)
        structure = collection("Structure", zone)
        furnishings = collection("Furnishings", zone)
        mat = mats[index % len(mats)]
        box("Room floor", (x, y, -.13), (9, 7, .26), mat, structure)
        box("Corridor", (x, y - 4.3, -.11), (10, 2, .22), mats[2], structure)
        box("Room back", (x, y + 3.5, 1.5), (9, .2, 3), mat, structure)
        box("Room side", (x - 4.5, y, 1.5), (.2, 7, 3), mats[3], structure)
        area_light("Room light", (x, y, 4), (x, y, 0), 320, 3, zone)
        for item in range(max(4, scale.furniture // 4)):
            point = (x - 3.7 + item % 10 * .8, y - 2.9 + item // 10 * .52, 0)
            if item % 2 == 0:
                instance = collection_instance(template, f"Bench {item:03d}", point, furnishings)
                instance.rotation_euler.z = rng.uniform(-.1, .1)
            else:
                obj = linked_duplicate(base, f"Cushion {item:03d}", (point[0], point[1], .48), furnishings)
                obj.material_slots[0].link = "OBJECT"
                obj.material_slots[0].material = mats[(index + item) % len(mats)]
    return [
        ("Plaza Entry", (0, -5, 1.7), (0, 0, 1)),
        ("Plaza Diagonal", (4.9, 3, 2.1), (0, 0, .8)),
        ("Corridor Entry", (0, 4, 1.65), (0, 10, 1.1)),
        ("West Zone", (-9, 7.5, 1.65), (-10, 11, 1)),
        ("Central Zone", (1, 8, 1.65), (0, 11, 1)),
        ("East Corridor", (7, 5.7, 1.65), (15, 8.5, 1)),
        ("East Zone", (18, 8, 1.65), (20, 11, 1)),
        ("Overlook", (10, -6, 14), (6, 9, 0)),
    ]


BUILD = dict(zip(SCENES, (prop, room, world)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--scale", choices=SCALES, default="small")
    parser.add_argument("--scenes", choices=SCENES, nargs="+", default=SCENES)
    parser.add_argument("--out-dir", type=Path)
    args = parser.parse_args(sys.argv[sys.argv.index("--") + 1:] if "--" in sys.argv else [])
    out_dir = (args.out_dir or OUTPUT / "scenes" / args.scale).resolve()
    scale = SCALES[args.scale]
    textures = make_textures(out_dir, scale.textures, scale.texture_size)
    for scene_name in args.scenes:
        bpy.ops.wm.read_factory_settings(use_empty=True)
        scene = bpy.context.scene
        scene.name = scene_name
        scene["benchmark_scale"] = args.scale
        scene.world = bpy.data.worlds.new("Benchmark World")
        scene.world.use_nodes = True
        scene.world.node_tree.nodes["Background"].inputs["Strength"].default_value = .35
        scene.render.resolution_x = 480
        scene.render.resolution_y = 320
        scene.render.resolution_percentage = 100
        scene.view_settings.view_transform = "Standard"
        mats = make_materials(textures)
        root = scene.collection
        views = BUILD[scene_name](root, mats, scale)
        camera_rig(views, collection("Viewpoints", root))
        edit_grid(scene, scale.edit_grid)
        bpy.context.view_layer.update()
        path = out_dir / f"{scene_name}.blend"
        for image in bpy.data.images:
            if image.source == "FILE" and image.filepath:
                image.filepath = bpy.path.relpath(image.filepath, start=str(out_dir))
        bpy.ops.wm.save_as_mainfile(filepath=str(path), relative_remap=False)


if __name__ == "__main__":
    main()
