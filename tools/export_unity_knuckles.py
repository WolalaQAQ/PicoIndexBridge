#!/usr/bin/env python3
"""Export HOME-only Knuckles assets; the three legacy HOME files stay untouched.

PBUM v2 (little endian): magic, version, part count, level count, then
levelCount f32 U offsets indexed by battery level (0 = hide). Each part is
one record followed by its tightly packed positions, normals, UVs (f32x3,
f32x3, f32x2) and local triangle indices (u16).

Part record: NUL-padded name[16], vertex/index counts (u32), then pivot,
axis X, axis Y, press displacement (four f32x3), and travel (f32x4).
Pivot and press are Unity Aim-local meters. Vertex positions are relative
to the pivot. Axis-angle degrees use the exported axial vectors directly:
trigger travel = [rest, analog full, click override, 0];
stick travel = [X min, X max, Y min, Y max]. Combine the two signed stick
angles as a rotation vector, radially clamping the input to the unit disk.
Button and stick press displacements are applied in the parent Aim frame,
not rotated by the moving part. Only battery and led use the U offset.
"""

import argparse
import json
import struct
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw

from build_knuckles_assets import (
    AIM_OFFSET, build_battery_quad_knu, load_obj, motion_at_ratio,
    q_from_euler_yxz_deg, q_to_mat,
)


ROOT = Path(__file__).resolve().parents[1]
STEAMVR_MODELS = Path(
    r"C:\Program Files (x86)\Steam\steamapps\common\SteamVR"
    r"\drivers\indexcontroller\resources\rendermodels"
)
FLIP_Z = np.diag([1.0, 1.0, -1.0])
HEADER = struct.Struct("<4sIII")
PART_HEADER = struct.Struct("<16sII3f3f3f3f4f")
ATLAS_W, ATLAS_H, STRIP_H = 2048, 1024, 72
SLOT_W = ATLAS_W // 6
LEVEL_U = tuple((5 - level) * SLOT_W / ATLAS_W for level in range(6))
BATTERY_UV = np.array([(x / ATLAS_W, y / ATLAS_H)
                       for x, y in ((74.5, 14.5), (266.5, 14.5),
                                    (266.5, 69.5), (74.5, 69.5))])
LED_UV = ((SLOT_W // 2 + 0.5) / ATLAS_W, 2.5 / ATLAS_H)
STATIC = ("body.obj", "gripsqueeze.obj", "trackpad.obj")
MOVING = (
    ("trigger", "trigger", "trigger.obj"),
    ("thumbstick", "thumbstick", "thumbstick.obj"),
    ("btn_a", "button_a", "button_a.obj"),
    ("btn_b", "button_b", "button_b.obj"),
    ("btn_system", "sys_button", "button_system.obj"),
)
ZERO = (0.0, 0.0, 0.0)


def model_dir(models: Path, side: str) -> Path:
    return models / f"valve_controller_knu_1_0_{side}"


def unity_atlas(models: Path) -> Image.Image:
    atlas = Image.new("RGBA", (ATLAS_W, ATLAS_H))
    for i, side in enumerate(("left", "right")):
        source = model_dir(models, side)
        with Image.open(source / f"{source.name}_diff.png") as diffuse:
            tile = diffuse.convert("RGB").resize((ATLAS_W // 2, ATLAS_H - STRIP_H),
                                                 Image.Resampling.LANCZOS)
        atlas.paste(tile, (i * ATLAS_W // 2, 0))

    # The last slot (offline) remains transparent, including its LED swatch.
    strip = Image.new("RGBA", (ATLAS_W, STRIP_H))
    draw = ImageDraw.Draw(strip)
    green, amber, red = (104, 201, 67, 255), (238, 181, 49, 255), (230, 65, 62, 255)
    for slot, (filled, color) in enumerate(((4, green), (3, green), (2, amber), (1, red), (0, red))):
        x = slot * SLOT_W
        draw.rounded_rectangle((x + 78, 5, x + 262, 55), radius=6, fill=(22, 25, 29, 255))
        if filled:
            for i in range(4):
                start = x + 86 + 43 * i
                draw.rounded_rectangle((start, 13, start + 37, 47), radius=3,
                                       fill=color if i < filled else (53, 57, 63, 255))
        else:
            cx = x + SLOT_W // 2
            draw.rectangle((cx - 3, 12, cx + 3, 36), fill=color)
            draw.ellipse((cx - 3, 40, cx + 3, 46), fill=color)
        cx = x + SLOT_W // 2
        draw.rectangle((cx - 8, 65, cx + 8, 71), fill=color)
    atlas.paste(strip, (0, ATLAS_H - STRIP_H))
    return atlas


def join_meshes(meshes):
    positions, normals, uvs, triangles = [], [], [], []
    offset = 0
    for p, n, uv, tri in meshes:
        positions.append(p)
        normals.append(n)
        uvs.append(uv)
        triangles.append(tri + offset)
        offset += len(p)
    return tuple(np.concatenate(parts) for parts in (positions, normals, uvs, triangles))


def part_bytes(name, mesh, change, aim_origin, *, pivot=None, axis_x=ZERO, axis_y=ZERO,
               press=ZERO, travel=(0.0, 0.0, 0.0, 0.0)):
    pos, normal, uv, faces = mesh
    # Vertices and displacements are polar vectors. Rotation axes are axial:
    # C R(a, t) C^-1 = R(det(C) C a, t) for orthogonal C.
    pivot = aim_origin if pivot is None else np.asarray(pivot)
    pos = np.asarray((pos - pivot) @ change.T, dtype="<f4")
    normal = np.asarray((normal / np.linalg.norm(normal, axis=1, keepdims=True)) @ change.T,
                        dtype="<f4")
    uv = np.asarray(uv, dtype="<f4")
    faces = faces[:, [0, 2, 1]]
    assert 0 < len(pos) < 65536 and faces.max() < len(pos)
    assert all(np.isfinite(a).all() for a in (pos, normal, uv))
    assert ((0 <= uv) & (uv <= 1)).all()

    # Valve's supplied normals oppose a few source faces. Align those after
    # the reflection; keep all vertices and UV seams, even on tiny triangles.
    edges = pos[faces[:, 1:]] - pos[faces[:, :1]]
    facing = np.sum(np.cross(edges[:, 0], edges[:, 1]) * normal[faces].mean(axis=1), axis=1)
    backwards = facing < 0
    faces[backwards] = faces[backwards][:, [0, 2, 1]]
    header = PART_HEADER.pack(name.encode("ascii"), len(pos), faces.size,
                              *(change @ (pivot - aim_origin)), *(-change @ axis_x),
                              *(-change @ axis_y), *(change @ press), *travel)
    return header + pos.tobytes() + normal.tobytes() + uv.tobytes() + faces.astype("<u2").tobytes()


def build_hand(models: Path, side: str) -> bytes:
    source = model_dir(models, side)
    with (source / f"{source.name}.json").open(encoding="utf-8") as f:
        components = json.load(f)["components"]
    aim = AIM_OFFSET[side]
    change = FLIP_Z @ q_to_mat(q_from_euler_yxz_deg(*aim["yxz_deg"])).T
    origin = aim["pos"]
    np.testing.assert_allclose(np.linalg.det(change), -1.0, atol=1e-10)

    def diffuse_part(filename):
        v, n, uv, tri = load_obj(source / filename)
        uv[:, 0] = (0.002 if side == "left" else 0.502) + 0.496 * uv[:, 0]
        uv[:, 1] = 0.074 + 0.924 * uv[:, 1]
        return v, n, uv, tri

    records = [part_bytes("body", join_meshes(diffuse_part(n) for n in STATIC), change, origin)]
    for name, key, filename in MOVING:
        comp = components[key]
        motion = comp["motion"]
        if name == "trigger":
            axis = np.asarray(motion["axis"], dtype=np.float64)
            params = dict(pivot=motion["pivot"], axis_x=axis / np.linalg.norm(axis),
                          travel=(*motion["value_mapping"], motion["pressed_value_override"], 0.0))
        elif name == "thumbstick":
            _, axis_x, xmax = motion_at_ratio("joy_x", motion, 0.0)
            _, axis_y, ymax = motion_at_ratio("joy_y", motion, 0.0)
            params = dict(pivot=motion["center"], axis_x=axis_x, axis_y=axis_y,
                          press=motion["press_translate"],
                          travel=(motion["joystick_rotation_x"][1], xmax,
                                  motion["joystick_rotation_y"][1], ymax))
        else:
            axis = np.asarray(motion["axis"], dtype=np.float64)
            params = dict(pivot=comp["component_local"]["origin"],
                          press=axis * (motion["value_mapping"][1] / np.linalg.norm(axis)))
        records.append(part_bytes(name, diffuse_part(filename), change, origin, **params))

    p, n, _, tri = build_battery_quad_knu(side)
    records.append(part_bytes("battery", (p, n, BATTERY_UV, tri), change, origin, pivot=p.mean(axis=0)))
    p, n, uv, tri = load_obj(source / f"led_{side}.obj")
    uv[:] = LED_UV
    records.append(part_bytes("led", (p, n, uv, tri), change, origin, pivot=p.mean(axis=0)))
    return (HEADER.pack(b"PBUM", 2, len(records), len(LEVEL_U)) +
            struct.pack(f"<{len(LEVEL_U)}f", *LEVEL_U) + b"".join(records))


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--models", type=Path, default=STEAMVR_MODELS)
    ap.add_argument("--output", type=Path, default=ROOT / "headset/assets/vrshell_assets")
    args = ap.parse_args()
    hands = {side: build_hand(args.models, side) for side in ("left", "right")}
    atlas = unity_atlas(args.models)
    args.output.mkdir(parents=True, exist_ok=True)
    for side, data in hands.items():
        path = args.output / f"knuckles_unity_{side[0]}.pibmesh"
        path.write_bytes(data)
        print(f"{path}: PBUM v2, {len(data)} bytes")
    path = args.output / "knuckles_unity_albedo.png"
    atlas.save(path, optimize=True)
    print(f"{path}: {ATLAS_W}x{ATLAS_H} RGBA, original Valve diffuse + battery/LED strip")


if __name__ == "__main__":
    main()
