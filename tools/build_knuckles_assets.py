#!/usr/bin/env python3
"""Build Valve Index Knuckles 3D mesh/shader/texture assets for PICO XRShell
and studio-rendered UI icons for PICO Settings.

Outputs (under PicoIndexBridge/headset/assets/):
  xrshell_assets/
    shader/sa_pib_knuckles.xml
    shader/sa_pib_knuckles_vs.glsl
    shader/sa_pib_knuckles_ps.glsl
    texture/PIB_Knuckles.png              (2048x1024 RGBA: L+R albedo + battery and LED strip)
    mesh/PIB_Knuckles/{face,normal,uv_0,weight,skeleton/*}
  settings_icons/
    knuckles_qs_left.png                  (360x402 RGBA, Quick Settings)
    knuckles_qs_right.png                 (360x402 RGBA, Quick Settings)
    knuckles_set_left_paired.png          (510x756 RGBA, Settings -> Controller)
    knuckles_set_right_paired.png         (510x756 RGBA, Settings -> Controller)
    knuckles_set_left_unavail.png         (510x756 RGBA, Settings -> Controller dimmed)
    knuckles_set_right_unavail.png        (510x756 RGBA, Settings -> Controller dimmed)

All assets are derived from the user's local SteamVR Index Controller render models.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import struct
import sys
from pathlib import Path
from typing import Dict, List, Tuple

import numpy as np
from PIL import Image, ImageDraw, ImageEnhance, ImageFilter

# ---------------------------------------------------------------------------
# Exact verified alignment constants (shared with PC config.hpp defaults!)
# T_knu_to_aim = T_knu_tip * T_xrshell_case6^-1 so XRShell's laser ray matches
# Valve's official Knuckles `tip` to 0.000 mm / 0.000 deg.
# ---------------------------------------------------------------------------
AIM_OFFSET = {
    "left": {
        "pos": np.array([+0.015177, +0.009339, +0.063121], dtype=np.float64),
        "yxz_deg": (+4.2177, -29.6786, -4.5939),
    },
    "right": {
        "pos": np.array([-0.015177, +0.009339, +0.063121], dtype=np.float64),
        "yxz_deg": (-4.2177, -29.6786, +4.5939),
    },
}

# XRShell ControllerPhoenix::update applies diag(0.0098) after mesh conversion.
XRSHELL_SCALE = 0.0098

# Exact 16-bone layout expected by libxrshell.so ControllerPhoenix::update/initialize.
# Bones 0..7 = Right (midBoneNumber = 8), Bones 8..15 = Left.
BONE_DEFS = [
    # idx, name,            parent, pid,        bid
    (0,  "SkinR",          -1, 0x704e34b1, 0x3f64c538),
    (1,  "SkinRY",          0, 0x3f64c538, 0x704e5cb7),
    (2,  "SkinRX",          0, 0x3f64c538, 0x704e5cb6),
    (3,  "SkinRJoystick",   0, 0x3f64c538, 0x3ed0f852),
    (4,  "SkinRTrigger",    0, 0x3f64c538, 0x697b8f11),
    (5,  "SkinRGrip",       0, 0x3f64c538, 0x6141fffe),
    (6,  "SkinRPico",       0, 0x3f64c538, 0x6273e742),
    (7,  "SkinRMenu",       0, 0x3f64c538, 0x620b9fee),
    (8,  "SkinL",          -1, 0x704e34af, 0x3f64c526),
    (9,  "SkinLY",          8, 0x3f64c526, 0x704eaca9),
    (10, "SkinLX",          8, 0x3f64c526, 0x704eaca8),
    (11, "SkinLJoystick",   8, 0x3f64c526, 0x2869ed28),
    (12, "SkinLTrigger",    8, 0x3f64c526, 0x1d19d49a),
    (13, "SkinLGrip",       8, 0x3f64c526, 0x77ee42a9),
    (14, "SkinLPico",       8, 0x3f64c526, 0x79215a15),
    (15, "SkinLMenu",       8, 0x3f64c526, 0x78b922b9),
]

SKEL_HI_ID = 0x122C3DE9
SKEL_LO_ID = 0x69E16FC4

# Actions order MUST match ControllerPhoenix::update index mapping:
#   Left  (a3==2): 0=Y, 1=X, 2=Pico, 3=Menu, 4=Trigger, 5=Grip, 6=JoyX, 7=JoyY
#   Right (a3==4): 8=Y, 9=X, 10=Pico, 11=Menu, 12=Trigger, 13=Grip, 14=JoyX, 15=JoyY
ACTION_DEFS = [
    ("YDown_SkinLY",             5,  0,  4, 166, 9,  "button_press"),
    ("XDown_SkinLX",             5,  7, 11, 166, 10, "button_press"),
    ("PicoDown_SkinLPico",       5, 15, 19, 166, 14, "idle"),
    ("MenuDown_SkinLMenu",       5, 22, 26, 166, 15, "button_press"),
    ("Trigger_SkinLTrigger",     2, 30, 31,  66, 12, "trigger"),
    ("Grip_SkinLGrip",           2, 30, 31,  66, 13, "grip"),
    ("JoystickX_SkinLJoystick",  2, 30, 31,  66, 11, "joy_x"),
    ("JoystickY_SkinLJoystick",  2, 30, 31,  66, 11, "joy_y"),
    ("YDown_SkinRY",             5,  0,  4, 166, 1,  "button_press"),
    ("XDown_SkinRX",             5,  7, 11, 166, 2,  "button_press"),
    ("PicoDown_SkinRPico",       5, 15, 19, 166, 6,  "idle"),
    ("MenuDown_SkinRMenu",       5, 22, 26, 166, 7,  "button_press"),
    ("Trigger_SkinRTrigger",     2, 30, 31,  66, 4,  "trigger"),
    ("Grip_SkinRGrip",           2, 30, 31,  66, 5,  "grip"),
    ("JoystickX_SkinRJoystick",  2, 30, 31,  66, 3,  "joy_x"),
    ("JoystickY_SkinRJoystick",  2, 30, 31,  66, 3,  "joy_y"),
]

# ---------------------------------------------------------------------------
# Math helpers
# ---------------------------------------------------------------------------

def q_mul(a: np.ndarray, b: np.ndarray) -> np.ndarray:
    aw, ax, ay, az = a
    bw, bx, by, bz = b
    return np.array([
        aw * bw - ax * bx - ay * by - az * bz,
        aw * bx + ax * bw + ay * bz - az * by,
        aw * by - ax * bz + ay * bw + az * bx,
        aw * bz + ax * by - ay * bx + az * bw,
    ], dtype=np.float64)


def q_conj(q: np.ndarray) -> np.ndarray:
    return np.array([q[0], -q[1], -q[2], -q[3]], dtype=np.float64)


def q_norm(q: np.ndarray) -> np.ndarray:
    return q / np.linalg.norm(q)


def q_axis_angle(axis: np.ndarray, deg: float) -> np.ndarray:
    ax = np.asarray(axis, dtype=np.float64)
    n = np.linalg.norm(ax)
    if n < 1e-12 or abs(deg) < 1e-12:
        return np.array([1.0, 0.0, 0.0, 0.0], dtype=np.float64)
    ax = ax / n
    r = math.radians(deg) * 0.5
    return np.array([math.cos(r), *(ax * math.sin(r))], dtype=np.float64)


def q_from_euler_yxz_deg(yaw: float, pitch: float, roll: float) -> np.ndarray:
    return q_norm(q_mul(q_mul(q_axis_angle([0, 1, 0], yaw),
                              q_axis_angle([1, 0, 0], pitch)),
                        q_axis_angle([0, 0, 1], roll)))


def q_to_mat(q: np.ndarray) -> np.ndarray:
    w, x, y, z = q_norm(q)
    return np.array([
        [1 - 2 * (y * y + z * z), 2 * (x * y - z * w),     2 * (x * z + y * w)],
        [2 * (x * y + z * w),     1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
        [2 * (x * z - y * w),     2 * (y * z + x * w),     1 - 2 * (x * x + y * y)],
    ], dtype=np.float64)


def steamvr_rot_mat(rx: float, ry: float, rz: float) -> np.ndarray:
    q = q_norm(q_mul(q_mul(q_axis_angle([0, 0, 1], rz),
                           q_axis_angle([0, 1, 0], ry)),
                     q_axis_angle([1, 0, 0], rx)))
    return q_to_mat(q)


# File -> upright aim-local basis, verified against stock PICO4Controller
# weight and A/B .xra: stick +Y, trigger -Z, press -Y. Do not substitute just
# the raw mesh-loader stage at 0x23c6c4: it differs by Rx(180) from this basis.
M_CONV = np.array([
    [1.0,  0.0, 0.0],
    [0.0,  0.0, 1.0],
    [0.0, -1.0, 0.0],
], dtype=np.float64)
M_CONV_INV = M_CONV.T  # (x, y, z)_aim -> (x, -z, +y)_file


def knu_to_file_transform(side: str) -> Tuple[np.ndarray, np.ndarray]:
    """Returns (R_file_from_knu, t_file_from_knu) such that:
       p_file = R_file_from_knu @ p_knu + t_file_from_knu
       and T_aim * diag(0.0098) * M_CONV * p_file == p_knu in the upright reference.
    """
    cfg = AIM_OFFSET[side]
    R_aim = q_to_mat(q_from_euler_yxz_deg(*cfg["yxz_deg"]))
    p_aim = cfg["pos"]
    # p_in_aim = R_aim^T @ (p_knu - p_aim)
    # p_file   = (1 / XRSHELL_SCALE) * M_CONV_INV @ p_in_aim
    R_lin = M_CONV_INV @ R_aim.T
    s = 1.0 / XRSHELL_SCALE
    return R_lin * s, -(R_lin @ p_aim) * s


# ---------------------------------------------------------------------------
# Wavefront OBJ loader (handles triangles & quads, deduplicates cleanly)
# ---------------------------------------------------------------------------

def load_obj(path: Path) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Return (positions[N,3], normals[N,3], uvs[N,2], tris[M,3]) in vertex-expanded triangle soup
    with deduplication, preserving exact per-face normals/UVs and wrapped-UV fix per triangle."""
    vs: List[Tuple[float, float, float]] = []
    vns: List[Tuple[float, float, float]] = []
    vts: List[Tuple[float, float]] = []
    raw_tris: List[Tuple[Tuple[int, int, int], ...]] = []

    with path.open("r", encoding="utf-8", errors="ignore") as f:
        for line in f:
            if line.startswith("v "):
                p = line.split()
                vs.append((float(p[1]), float(p[2]), float(p[3])))
            elif line.startswith("vn "):
                p = line.split()
                vns.append((float(p[1]), float(p[2]), float(p[3])))
            elif line.startswith("vt "):
                p = line.split()
                vts.append((float(p[1]), float(p[2])))
            elif line.startswith("f "):
                toks = line.split()[1:]
                corners = []
                for t in toks:
                    parts = t.split("/")
                    vi = int(parts[0]) - 1
                    ti = int(parts[1]) - 1 if len(parts) > 1 and parts[1] else -1
                    ni = int(parts[2]) - 1 if len(parts) > 2 and parts[2] else -1
                    corners.append((vi, ti, ni))
                for k in range(1, len(corners) - 1):
                    raw_tris.append((corners[0], corners[k], corners[k + 1]))

    out_pos = []
    out_nrm = []
    out_uv = []
    out_idx = []
    vert_map: Dict[Tuple, int] = {}

    for tri in raw_tris:
        # Handle the rare tiled UVs outside [0, 1] by integer-shifting the triangle's UV patch
        tri_uvs = [vts[c[1]] if c[1] >= 0 else (0.5, 0.5) for c in tri]
        us = [u for u, _ in tri_uvs]
        vs_t = [v for _, v in tri_uvs]
        if min(us) < 0.0 or max(us) > 1.0 or min(vs_t) < 0.0 or max(vs_t) > 1.0:
            du = math.floor(sum(us) / 3.0)
            dv = math.floor(sum(vs_t) / 3.0)
            tri_uvs = [(max(0.002, min(0.998, u - du)), max(0.002, min(0.998, v - dv))) for u, v in tri_uvs]

        # Fallback geometric face normal if missing
        p0 = np.array(vs[tri[0][0]], dtype=np.float64)
        p1 = np.array(vs[tri[1][0]], dtype=np.float64)
        p2 = np.array(vs[tri[2][0]], dtype=np.float64)
        fn = np.cross(p1 - p0, p2 - p0)
        fn_len = np.linalg.norm(fn)
        fn = fn / fn_len if fn_len > 1e-12 else np.array([0.0, 1.0, 0.0])

        t_indices = []
        for (vi, _ti, ni), (u, v) in zip(tri, tri_uvs):
            n_val = vns[ni] if ni >= 0 else (float(fn[0]), float(fn[1]), float(fn[2]))
            key = (vi, round(n_val[0], 5), round(n_val[1], 5), round(n_val[2], 5), round(u, 5), round(v, 5))
            idx = vert_map.get(key)
            if idx is None:
                idx = len(out_pos)
                vert_map[key] = idx
                out_pos.append(vs[vi])
                out_nrm.append(n_val)
                out_uv.append((u, v))
            t_indices.append(idx)
        out_idx.append(t_indices)

    return (
        np.asarray(out_pos, dtype=np.float64),
        np.asarray(out_nrm, dtype=np.float64),
        np.asarray(out_uv, dtype=np.float64),
        np.asarray(out_idx, dtype=np.uint32),
    )


# ---------------------------------------------------------------------------
# 1. Build 2048x1024 PIB_Knuckles.png texture atlas (L+R diffuse + 5-step battery strip)
# ---------------------------------------------------------------------------

BATTERY_LED_UV = (0.10, 0.002)


def enhance_knuckles_diffuse(diff_path: Path, spec_path: Path, target_size: Tuple[int, int]) -> Image.Image:
    """Enhance Valve's dark charcoal Knuckles diffuse with subtle specular micro-contrast
    so contours and buttons remain crisp and readable in VR and passthrough."""
    diff = Image.open(diff_path).convert("RGB").resize(target_size, Image.Resampling.LANCZOS)
    spec = Image.open(spec_path).convert("RGB").resize(target_size, Image.Resampling.LANCZOS)
    d = np.asarray(diff, dtype=np.float32) / 255.0
    s = np.asarray(spec, dtype=np.float32) / 255.0
    # Gentle sRGB-aware shadow lift + micro-detail from spec map so matte black isn't crushed
    lifted = np.power(np.clip(d, 0.0, 1.0), 0.86) * 0.92 + 0.065 + s * 0.10
    rgb = np.clip(lifted * 255.0, 0.0, 255.0).astype(np.uint8)
    rgba = np.dstack([rgb, np.full((target_size[1], target_size[0]), 255, dtype=np.uint8)])
    return Image.fromarray(rgba, mode="RGBA")


def draw_battery_strip(width: int = 2048, height: int = 72) -> Image.Image:
    """Draw 4/3/2/1 pips and a critical alert, plus one LED swatch per slot."""
    ss = 2
    W, H = width * ss, height * ss
    img = Image.new("RGBA", (W, H), (0, 0, 0, 0))
    draw = ImageDraw.Draw(img)

    slot_w = W / 5.0
    green = (104, 201, 67, 255)
    amber = (238, 181, 49, 255)
    red = (230, 65, 62, 255)
    unlit = (53, 57, 63, 210)
    specs = [
        (4, green),
        (3, green),
        (2, amber),
        (1, red),
        (0, red),  # Level 1: show a critical warning instead of pips.
    ]

    for i, (filled, color) in enumerate(specs):
        x0 = round((i + 0.12) * slot_w)
        x1 = round((i + 0.88) * slot_w)
        y0, y1 = round(H * 0.16), round(H * 0.84)
        draw.rounded_rectangle((x0, y0, x1, y1), radius=6 * ss, fill=(22, 25, 29, 192))

        if filled:
            inset = round(slot_w * 0.05)
            step = (x1 - x0 - 2 * inset) / 4
            for j in range(4):
                left = round(x0 + inset + j * step)
                right = round(x0 + inset + (j + 1) * step) - 7 * ss
                draw.rounded_rectangle((left, y0 + 9 * ss, right, y1 - 9 * ss),
                                       radius=3 * ss, fill=color if j < filled else unlit)
        else:
            cx = (x0 + x1) // 2
            draw.rounded_rectangle((cx - 8 * ss, y0 + 8 * ss, cx + 8 * ss, y1 - 20 * ss),
                                   radius=3 * ss, fill=color)
            draw.ellipse((cx - 7 * ss, y1 - 15 * ss, cx + 7 * ss, y1 - 8 * ss), fill=color)

    img = img.resize((width, height), Image.Resampling.LANCZOS)
    draw = ImageDraw.Draw(img)
    # Below the quad's UV range. Level 0 clamps to the untouched transparent right edge.
    for i, (_, color) in enumerate(specs):
        x = int((BATTERY_LED_UV[0] + i * 0.2) * width)
        draw.rectangle((x - 6, height - 3, x + 6, height - 1), fill=color)
    return img


def build_atlas(steamvr_root: Path, out_png: Path) -> None:
    l_dir = steamvr_root / "valve_controller_knu_1_0_left"
    r_dir = steamvr_root / "valve_controller_knu_1_0_right"
    atlas = Image.new("RGBA", (2048, 1024), (30, 32, 36, 255))

    img_l = enhance_knuckles_diffuse(
        l_dir / "valve_controller_knu_1_0_left_diff.png",
        l_dir / "valve_controller_knu_1_0_left_spec.png",
        (1024, 952),
    )
    img_r = enhance_knuckles_diffuse(
        r_dir / "valve_controller_knu_1_0_right_diff.png",
        r_dir / "valve_controller_knu_1_0_right_spec.png",
        (1024, 952),
    )
    atlas.paste(img_l, (0, 0))
    atlas.paste(img_r, (1024, 0))

    strip = draw_battery_strip(2048, 72)
    atlas.paste(strip, (0, 952))
    out_png.parent.mkdir(parents=True, exist_ok=True)
    atlas.save(out_png, optimize=True)


# ---------------------------------------------------------------------------
# 2. Build the battery indicator just beyond the Knuckles handle base
# ---------------------------------------------------------------------------

def build_battery_quad_knu(side: str) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Build the tail badge in Knuckles HEAD space (meters)."""
    sgn = 1.0 if side == "left" else -1.0
    # Align X with Valve's base anchor; the nearest quad edge clears the shell in Z by ~4 mm.
    center = np.array([sgn * 0.004758, -0.029, 0.2085], dtype=np.float64)
    normal = np.array([0.0, math.cos(math.radians(24.0)), math.sin(math.radians(24.0))], dtype=np.float64)
    right = np.array([1.0, 0.0, 0.0], dtype=np.float64)
    up = np.cross(normal, right)

    half_w = 0.009
    half_h = 0.00275

    # 4 corners: BL, BR, TR, TL (CCW when viewed from +normal)
    p_bl = center - right * half_w - up * half_h
    p_br = center + right * half_w - up * half_h
    p_tr = center + right * half_w + up * half_h
    p_tl = center - right * half_w + up * half_h

    pos = np.vstack([p_bl, p_br, p_tr, p_tl])
    nrm = np.tile(normal, (4, 1))
    # UV strictly inside slot 0 [0.004, 0.196] x [0.004, 0.066] (< 0.0703125!)
    # Shader adds texcoordUOffset = (5 - level) * 0.2 to sample slots 0..4!
    uv = np.array([
        [0.004, 0.004],
        [0.196, 0.004],
        [0.196, 0.066],
        [0.004, 0.066],
    ], dtype=np.float64)
    tris = np.array([[0, 1, 2], [0, 2, 3]], dtype=np.uint32)
    return pos, nrm, uv, tris


# ---------------------------------------------------------------------------
# 3. Build XRShell binary mesh + 16-bone skeleton + .xra animations + shaders
# ---------------------------------------------------------------------------

def motion_at_ratio(kind: str, motion: Dict, ratio: float) -> Tuple[np.ndarray, np.ndarray, float]:
    """Return HEAD-space translation (m), rotation axis and angle (deg)."""
    delta = np.zeros(3)
    axis = np.zeros(3)
    angle = 0.0
    if kind in ("button_press", "trigger", "grip"):
        axis = np.asarray(motion["axis"], dtype=np.float64)
        axis /= np.linalg.norm(axis)
        travel = motion["value_mapping"][1]
        if kind == "trigger":
            angle = travel * ratio
        else:
            # Keep a 1 mm squeeze travel; the Valve squeeze curve gives its direction.
            delta = axis * (travel if kind == "button_press" else math.copysign(0.001, travel)) * ratio
    elif kind in ("joy_x", "joy_y"):
        # Opposite the click travel is the outward stick axis. Project Valve's
        # lateral basis into that plane, then take forward toward the nose (-Z).
        outward = -np.asarray(motion["press_translate"], dtype=np.float64)
        outward /= np.linalg.norm(outward)
        lateral = steamvr_rot_mat(*motion["rotate_xyz"])[:, 0]
        lateral -= outward * np.dot(outward, lateral)
        lateral /= np.linalg.norm(lateral)
        forward = np.cross(outward, lateral)
        # Phoenix supplies ratio=(1-input)/2: ratio=0 is right or forward.
        # Rotation about outward × direction tips the cap toward direction.
        direction, curve = ((lateral, "joystick_rotation_x") if kind == "joy_x"
                            else (forward, "joystick_rotation_y"))
        axis = np.cross(outward, direction)
        start, end = motion[curve]
        angle = (1.0 - ratio) * start + ratio * end
    return delta, axis, angle


def write_utf16le_xml(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    # Match PICO's UTF-16LE with BOM CRLF XML format
    content = text.replace("\r\n", "\n").replace("\n", "\r\n")
    path.write_bytes(b"\xff\xfe" + content.encode("utf-16le"))


def ensure_xrshell_shaders(shader_dir: Path) -> None:
    shader_dir.mkdir(parents=True, exist_ok=True)

    def write_missing(name: str, source: str) -> None:
        path = shader_dir / name
        if not path.exists():
            path.write_text(source, encoding="utf-8", newline="\n")

    xml = """<?xml version="1.0" encoding="utf-8"?>
<fx>
\t<shader>
\t\t<vertext>../shader/sa_pib_knuckles_vs.glsl</vertext>
\t\t<fragement>../shader/sa_pib_knuckles_ps.glsl</fragement>
\t</shader>

\t<textures>
\t\t<texture name="baseColorMap" sampler="clampPoint" type="sampler2D" >../texture/PIB_Knuckles.png</texture>
\t</textures>

\t<material>
\t\t<attribute name="fvMatDiffuse" type="color" disp="材质颜色" >[1.0, 1.0, 1.0, 1.0]</attribute>
\t\t<attribute name="midBoneNumber" type="int" disp="骨骼中间编号" >8</attribute>
\t\t<attribute name="leftMatrix" type="mat4" disp="左控制器矩阵" >[1.0, 0.0, 0.0, 0.0,    0.0, 1.0, 0.0, 0.0,   0.0, 0.0, 1.0, 0.0,   0.0, 0.0, 0.0, 1.0,]</attribute>
\t\t<attribute name="rightMatrix" type="mat4" disp="右控制器矩阵" >[1.0, 0.0, 0.0, 0.0,    0.0, 1.0, 0.0, 0.0,   0.0, 0.0, 1.0, 0.0,   0.0, 0.0, 0.0, 1.0,]</attribute>
\t\t<attribute name="boneHighLightColor" type="color" disp="骨骼高亮颜色" >[0.42745, 1.0, 0.81176, 1.0]</attribute>
\t\t<attribute name="leftTexcoordUOffset"     type="float">0.0</attribute>
\t\t<attribute name="rightTexcoordUOffset"     type="float">0.0</attribute>
\t</material>
</fx>
"""
    write_missing("sa_pib_knuckles.xml", xml)

    vs = """#version 310 es

#extension GL_OVR_multiview2 : require

layout(num_views = 2) in;

#define VIEW_ID gl_ViewID_OVR
#define VIEW_COUNT 2
precision mediump float;

layout(shared, binding = 0) uniform xPerFrameTranform
{
        vec4    cameraArg;
        vec4    cameraLeft[VIEW_COUNT];
        vec4    cameraDir[VIEW_COUNT];
        vec4    cameraUp[VIEW_COUNT];
        vec4    cameraPos[VIEW_COUNT];

        mat4    matView[VIEW_COUNT];
        mat4    matProj;
        mat4    matViewProj[VIEW_COUNT];
        mat4    matViewInverse[VIEW_COUNT];
        mat4    matProjInverse;
        mat4    matViewProjInverse[VIEW_COUNT];
        vec4    timeArgs;
        vec4    randPerFrame;
};

layout(shared, binding = 1) uniform xPerMeshInfo
{
    mat4   matWorld;
    mat4   matWorldInverse;
    mat4   matWorldNormal;
    mat4   matWorldNormalTransposeInverse;

    vec4   aabb_center;
    vec4   aabb_size;
    vec4   randomOnceValues;
};

layout(shared, binding = 2) uniform xBoneMatrix
{
    mat4 boneMatrix[72];
    int  boneHeightLightIndices[72];
};

layout(location = 0) in vec3 Position;
layout(location = 1) in vec3 Normal;
layout(location = 2) in vec2 UV;
layout(location = 7) in ivec4 Indices;
layout(location = 8) in vec4 Weights;

out vec2 Texcoord;
out vec4 vColor;
out float texcoordUOffset;
out vec3 vWorldNormal;
out vec3 vViewDir;

uniform vec4 boneHighLightColor;
uniform int midBoneNumber;
uniform mat4 leftMatrix;
uniform mat4 rightMatrix;
uniform float leftTexcoordUOffset;
uniform float rightTexcoordUOffset;

void main(void)
{
    vColor = vec4(1.0, 1.0, 1.0, 1.0);
    mat4 boneTransform  = boneMatrix[int(Indices.x)] * Weights.x;
         boneTransform += boneMatrix[int(Indices.y)] * Weights.y;
         boneTransform += boneMatrix[int(Indices.z)] * Weights.z;
         boneTransform += boneMatrix[int(Indices.w)] * Weights.w;

    mat4 tempWorldMat = matWorld;
    if (int(Indices.x) >= midBoneNumber)
    {
        tempWorldMat = leftMatrix;
        texcoordUOffset = leftTexcoordUOffset;
    }
    else
    {
        tempWorldMat = rightMatrix;
        texcoordUOffset = rightTexcoordUOffset;
    }

    vec4 skinPosition = boneTransform * vec4(Position, 1.0);
    vec4 worldPos = tempWorldMat * skinPosition;
    vec3 skinNormal = mat3(boneTransform) * Normal;
    vWorldNormal = normalize(mat3(tempWorldMat) * skinNormal);
    vViewDir = normalize(cameraPos[VIEW_ID].xyz - worldPos.xyz);

    for (int i = 0; i < 4; i++)
    {
        if (Weights[i] > 0.0 && bool(boneHeightLightIndices[Indices[i]]) == true)
        {
            vColor = boneHighLightColor;
        }
    }

    gl_Position = matProj * matView[VIEW_ID] * worldPos;
    Texcoord = UV;
}
"""
    write_missing("sa_pib_knuckles_vs.glsl", vs)

    ps = """#version 310 es
precision highp float;

in vec2 Texcoord;
in vec4 vColor;
in float texcoordUOffset;
in vec3 vWorldNormal;
in vec3 vViewDir;

layout(location = 0) out vec4 Out_FragColor;

uniform sampler2D baseColorMap;
uniform vec4 fvMatDiffuse;

void main()
{
    if (Texcoord.y < 0.0703125)
    {
        vec2 batUV = vec2(Texcoord.x + texcoordUOffset, Texcoord.y);
        vec4 batColor = texture(baseColorMap, batUV) * fvMatDiffuse;
        if (batColor.a < 0.05)
        {
            discard;
        }
        Out_FragColor = batColor;
        return;
    }

    vec4 baseColor = texture(baseColorMap, Texcoord) * fvMatDiffuse;
    if (baseColor.a < 0.01)
    {
        discard;
    }

    vec3 N = normalize(vWorldNormal);
    vec3 V = normalize(vViewDir);
    // Crisp studio 3-point + hemisphere shading so Valve Index Knuckles contours pop in passthrough
    vec3 Lkey  = normalize(vec3(0.35, 0.85, 0.40));
    vec3 Lfill = normalize(vec3(-0.65, 0.25, -0.55));
    float ndlKey  = max(dot(N, Lkey), 0.0);
    float ndlFill = max(dot(N, Lfill), 0.0);
    float hemi    = 0.5 + 0.5 * N.y;

    vec3 Hkey = normalize(Lkey + V);
    float spec = pow(max(dot(N, Hkey), 0.0), 28.0) * 0.28;
    float fresnel = pow(1.0 - max(dot(N, V), 0.0), 3.0) * 0.14;

    float diffuseTerm = 0.34 + 0.20 * hemi + 0.62 * ndlKey + 0.22 * ndlFill;
    vec3 lit = baseColor.rgb * diffuseTerm + vec3(spec + fresnel);
    Out_FragColor = vec4(clamp(lit, 0.0, 1.0), baseColor.a) * vColor;
}
"""
    write_missing("sa_pib_knuckles_ps.glsl", ps)


def build_xrshell_mesh_and_skeleton(steamvr_root: Path, mesh_dir: Path) -> Dict:
    """Convert both Valve Index Knuckles into XRShell's 16-bone skinned mesh + animations.
    Returns verification metrics dict.
    """
    mesh_dir.mkdir(parents=True, exist_ok=True)
    skel_dir = mesh_dir / "skeleton"
    skel_dir.mkdir(parents=True, exist_ok=True)

    all_pos = []
    all_nrm = []
    all_uv = []
    all_bone = []
    all_tris = []
    v_offset = 0

    # Bone pivots in file coordinates (for skeleton + .xra animations)
    bone_pivots_file = np.zeros((16, 3), dtype=np.float64)
    bone_meta: Dict[int, Tuple[np.ndarray, Dict]] = {}

    verify_max_pos_err_mm = 0.0

    for side in ("right", "left"):
        s_dir = steamvr_root / f"valve_controller_knu_1_0_{side}"
        j = json.loads((s_dir / f"valve_controller_knu_1_0_{side}.json").read_text(encoding="utf-8"))
        comps = j["components"]

        R_f, t_f = knu_to_file_transform(side)
        # Rotation-only linear transform for normals (orthogonal!)
        R_nrm = R_f * XRSHELL_SCALE
        # Forward verify matrices
        cfg = AIM_OFFSET[side]
        R_aim = q_to_mat(q_from_euler_yxz_deg(*cfg["yxz_deg"]))
        p_aim = cfg["pos"]

        # Map each component OBJ to its PICO ControllerPhoenix bone index
        b_base = 0 if side == "right" else 8
        part_specs = [
            ("body.obj",         b_base + 0, "body"),
            (f"led_{side}.obj",  b_base + 0, "led"),
            ("button_b.obj",     b_base + 1, "button_b"),
            ("button_a.obj",     b_base + 2, "button_a"),
            ("thumbstick.obj",   b_base + 3, "thumbstick"),
            ("trigger.obj",      b_base + 4, "trigger"),
            ("gripsqueeze.obj",  b_base + 5, "squeeze"),
            ("button_system.obj",b_base + 7, "sys_button"),  # Menu is the driven slot.
            ("trackpad.obj",     b_base + 6, "trackpad"),    # Pico slot stays idle.
        ]

        # UV packing: Left -> U in [0.002, 0.498], Right -> U in [0.502, 0.998]; V in [0.074, 0.998]
        u_lo, u_hi = (0.002, 0.498) if side == "left" else (0.502, 0.998)
        v_lo, v_hi = (0.074, 0.998)

        for fn, bone_idx, comp_key in part_specs:
            pos_k, nrm_k, uv_k, tris_k = load_obj(s_dir / fn)
            pos_file = (pos_k @ R_f.T) + t_f
            nrm_file = nrm_k @ R_nrm.T
            nlen = np.linalg.norm(nrm_file, axis=1, keepdims=True)
            nrm_file = np.where(nlen > 1e-12, nrm_file / np.maximum(nlen, 1e-12), np.array([0, 1, 0]))

            # Encoder round-trip check, including mesh float32 quantization.
            pos_gl = (pos_file.astype(np.float32) @ M_CONV.T) * XRSHELL_SCALE
            pos_knu_back = (pos_gl @ R_aim.T) + p_aim
            err_mm = float(np.linalg.norm(pos_knu_back - pos_k, axis=1).max() * 1000.0)
            verify_max_pos_err_mm = max(verify_max_pos_err_mm, err_mm)

            uv_packed = np.empty_like(uv_k)
            if comp_key == "led":
                # Use the original lamp geometry with an unlit swatch driven by the hand's battery offset.
                uv_packed[:] = BATTERY_LED_UV
            else:
                uv_packed[:, 0] = u_lo + uv_k[:, 0] * (u_hi - u_lo)
                uv_packed[:, 1] = v_lo + uv_k[:, 1] * (v_hi - v_lo)

            all_pos.append(pos_file)
            all_nrm.append(nrm_file)
            all_uv.append(uv_packed)
            all_bone.append(np.full(len(pos_file), bone_idx, dtype=np.uint16))
            all_tris.append(tris_k + v_offset)
            v_offset += len(pos_file)

            # Component labels are not necessarily on the physical rotation joint.
            if bone_idx != b_base:
                comp = comps[comp_key]
                motion = comp["motion"]
                piv_k = np.asarray(
                    motion["pivot"] if comp_key == "trigger" else
                    motion["center"] if comp_key == "thumbstick" else
                    comp["component_local"]["origin"], dtype=np.float64)
                bone_pivots_file[bone_idx] = (R_f @ piv_k) + t_f
                bone_meta[bone_idx] = (R_nrm, motion)

        # Add battery indicator quad attached to body root bone (b_base + 0)
        bq_pos_k, bq_nrm_k, bq_uv, bq_tris = build_battery_quad_knu(side)
        bq_pos_f = (bq_pos_k @ R_f.T) + t_f
        bq_nrm_f = bq_nrm_k @ R_nrm.T
        all_pos.append(bq_pos_f)
        all_nrm.append(bq_nrm_f)
        all_uv.append(bq_uv)
        all_bone.append(np.full(len(bq_pos_f), b_base, dtype=np.uint16))
        all_tris.append(bq_tris + v_offset)
        v_offset += len(bq_pos_f)

    pos_all = np.vstack(all_pos).astype(np.float32)
    nrm_all = np.vstack(all_nrm).astype(np.float32)
    uv_all = np.vstack(all_uv).astype(np.float32)
    bone_all = np.concatenate(all_bone).astype(np.uint16)
    tris_all = np.vstack(all_tris).astype(np.uint32)

    nv = len(pos_all)
    ntri = len(tris_all)

    # Verify winding consistency (dot(cross(v1-v0, v2-v0), n0) > 0)
    v0 = pos_all[tris_all[:, 0]]
    v1 = pos_all[tris_all[:, 1]]
    v2 = pos_all[tris_all[:, 2]]
    dots = (np.cross(v1 - v0, v2 - v0) * nrm_all[tris_all[:, 0]]).sum(axis=1)
    ccw_ratio = float((dots >= 0).mean())

    # Write face
    with (mesh_dir / "face").open("wb") as f:
        f.write(struct.pack("<II", ntri, 0))
        f.write(tris_all.tobytes())

    # Write normal
    with (mesh_dir / "normal").open("wb") as f:
        f.write(struct.pack("<I", nv))
        f.write(nrm_all.tobytes())

    # Write uv_0
    with (mesh_dir / "uv_0").open("wb") as f:
        f.write(struct.pack("<I", nv))
        f.write(uv_all.tobytes())

    # Write weight: u32 nv, nv * 37 B (f32x3 pos, u8 n=1, 4 * {u16 bone, f32 w})
    w_buf = bytearray(4 + nv * 37)
    struct.pack_into("<I", w_buf, 0, nv)
    off = 4
    for i in range(nv):
        struct.pack_into(
            "<3fB H f H f H f H f",
            w_buf,
            off,
            float(pos_all[i, 0]), float(pos_all[i, 1]), float(pos_all[i, 2]),
            1,
            int(bone_all[i]), 1.0,
            0, 0.0,
            0, 0.0,
            0, 0.0,
        )
        off += 37
    (mesh_dir / "weight").write_bytes(w_buf)

    # Write skeleton/skeleton (13 + 16 * 204 + 4 = 3281 bytes)
    sk_buf = bytearray(13 + 16 * 204 + 4)
    struct.pack_into("<IIIB", sk_buf, 0, 16, SKEL_HI_ID, SKEL_LO_ID, 1)
    for idx, name, parent, pid, bid in BONE_DEFS:
        rec_off = 13 + idx * 204
        name_u16 = name.encode("utf-16le")
        sk_buf[rec_off:rec_off + len(name_u16)] = name_u16
        struct.pack_into("<iII", sk_buf, rec_off + 64, parent, pid, bid)
        # GLM columns on disk: pure translation by the file-space pivot.
        bind = np.eye(4, dtype=np.float32)
        bind[3, :3] = bone_pivots_file[idx].astype(np.float32)
        inv_bind = np.eye(4, dtype=np.float32)
        inv_bind[3, :3] = (-bone_pivots_file[idx]).astype(np.float32)
        struct.pack_into("<16f", sk_buf, rec_off + 76, *bind.ravel())
        struct.pack_into("<16f", sk_buf, rec_off + 140, *inv_bind.ravel())
    struct.pack_into("<f", sk_buf, 13 + 16 * 204, 1.0)
    (skel_dir / "skeleton").write_bytes(sk_buf)

    # Write skeleton/hiberarchy (exact 144-byte structure matching PICO4Controller)
    hib_vals = [
        SKEL_HI_ID, SKEL_LO_ID,
        2, 0, 8,          # 2 root bones: 0 (SkinR) and 8 (SkinL)
        16,               # total bones
        7, 1, 2, 3, 4, 5, 6, 7, 0, 0, 0, 0, 0, 0, 0,      # children of 0..7
        7, 9, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0, 0, 0, 0, # children of 8..15
    ]
    (skel_dir / "hiberarchy").write_bytes(struct.pack(f"<{len(hib_vals)}I", *hib_vals))

    # Write skeleton/skeleton.xml
    skel_xml = """<?xml version="1.0" encoding="unicode"?>
<hiberarchy IsRagidAni="false" nBone="16" scale="1.000000" beforeSkelPose="true">
\t<id LoID="0x69e16fc4" HiID="0x122c3de9" />
\t<bone name="SkinR" index="0">
\t\t<bone index="1" name="SkinRY" />
\t\t<bone index="2" name="SkinRX" />
\t\t<bone index="3" name="SkinRJoystick" />
\t\t<bone index="4" name="SkinRTrigger" />
\t\t<bone index="5" name="SkinRGrip" />
\t\t<bone index="6" name="SkinRPico" />
\t\t<bone index="7" name="SkinRMenu" />
\t</bone>
\t<bone name="SkinL" index="8">
\t\t<bone name="SkinLY" index="9" />
\t\t<bone name="SkinLX" index="10" />
\t\t<bone name="SkinLJoystick" index="11" />
\t\t<bone name="SkinLTrigger" index="12" />
\t\t<bone name="SkinLGrip" index="13" />
\t\t<bone name="SkinLPico" index="14" />
\t\t<bone name="SkinLMenu" index="15" />
\t</bone>
</hiberarchy>
"""
    write_utf16le_xml(skel_dir / "skeleton.xml", skel_xml)

    # Write skeleton/actions.xml and all 16 .xra animation clips
    act_lines = ['<?xml version="1.0" encoding="unicode"?>', "<actions>"]
    for name, nframe, first_f, last_f, dur_ms, target_bone, kind in ACTION_DEFS:
        act_lines.append(
            f'\t<{name} Name="{name}" ActionType="1" FirstFrame="{first_f}" '
            f'LastFrame="{last_f}" nFrame="{nframe}" DurTime="{dur_ms}" />'
        )

        # Build .xra binary: 32B header + nframe * 16 * 40B
        xra = bytearray(32 + nframe * 16 * 40)
        # Original timeline indices belong in actions.xml. Each .xra starts at local frame 0.
        struct.pack_into("<8I", xra, 0, SKEL_HI_ID, SKEL_LO_ID, 16, dur_ms, 0, nframe - 1, nframe, 1)

        R_file, motion = bone_meta[target_bone]
        for fi in range(nframe):
            ratio = fi / (nframe - 1)
            delta, axis, angle = motion_at_ratio(kind, motion, ratio)
            for bi in range(16):
                q_wxyz = (1.0, 0.0, 0.0, 0.0)
                tr = bone_pivots_file[bi]
                if bi == target_bone:
                    tr = tr + (R_file @ delta) / XRSHELL_SCALE
                    q_wxyz = q_axis_angle(R_file @ axis, angle)

                # xBoneTrans::toRightHandQuat (0x22a114) conjugates the disk XYZW.
                off = 32 + (fi * 16 + bi) * 40
                struct.pack_into(
                    "<10f", xra, off,
                    -q_wxyz[1], -q_wxyz[2], -q_wxyz[3], q_wxyz[0],
                    float(tr[0]), float(tr[1]), float(tr[2]),
                    1.0, 1.0, 1.0,
                )
        (skel_dir / f"{name}.xra").write_bytes(xra)

    act_lines.append("</actions>")
    write_utf16le_xml(skel_dir / "actions.xml", "\n".join(act_lines) + "\n")

    return {
        "nv": nv,
        "ntri": ntri,
        "ccw_ratio": ccw_ratio,
        "max_pos_err_mm": verify_max_pos_err_mm,
    }


# ---------------------------------------------------------------------------
# 4. High-quality software 3D renderer for Settings & Quick Settings RGBA PNGs
# ---------------------------------------------------------------------------

def render_knuckles_icon(
    steamvr_root: Path,
    side: str,
    out_w: int,
    out_h: int,
    fill_frac: float,
    y_center_frac: float,
    dimmed: bool = False,
) -> Image.Image:
    """Render a crisp 2x-supersampled studio-lit 3/4 product icon of Valve Index Knuckles
    with transparent RGBA background, matching PICO OS Settings & Quick Settings icon aesthetic.
    """
    s_dir = steamvr_root / f"valve_controller_knu_1_0_{side}"
    pos, nrm, uv, tris = load_obj(s_dir / f"valve_controller_knu_1_0_{side}.obj")
    tex_d = np.asarray(
        Image.open(s_dir / f"valve_controller_knu_1_0_{side}_diff.png").convert("RGB"),
        dtype=np.float32,
    ) / 255.0
    tex_s = np.asarray(
        Image.open(s_dir / f"valve_controller_knu_1_0_{side}_spec.png").convert("RGB"),
        dtype=np.float32,
    ) / 255.0
    th, tw, _ = tex_d.shape

    # Camera/model orientation matching stock phx_left_controller / phx_right_controller 3/4 heroic view:
    # Knuckles handle runs along +Z (top at Z=0.02, bottom at Z=0.20), faceplate faces +Y, arc on outer X.
    # Stand the controller upright (-Z -> +Y_cam), angle 3/4 so BOTH the iconic tracking halo arc
    # AND the thumbstick/trackpad/A-B buttons are clearly visible!
    sgn = -1.0 if side == "left" else 1.0
    # Step 1: stand upright: Rx(+74 deg) puts top (-Z) upward and tilts faceplate toward camera!
    # Step 2: yaw slightly inward so faceplate + buttons + outer tracking arc show cleanly!
    # Step 3: subtle roll for dynamic PICO-style silhouette!
    R_stand = q_to_mat(q_axis_angle([1, 0, 0], 78.0))
    R_yaw = q_to_mat(q_axis_angle([0, 1, 0], -sgn * 34.0))
    R_roll = q_to_mat(q_axis_angle([0, 0, 1], sgn * 14.0))
    R_view = R_roll @ R_yaw @ R_stand

    v_cam = pos @ R_view.T
    n_cam = nrm @ R_view.T
    n_len = np.linalg.norm(n_cam, axis=1, keepdims=True)
    n_cam = n_cam / np.maximum(n_len, 1e-12)

    # Perspective camera looking along -Z_cam (camera at +Z_cam = 0.65 m)
    v_ctr = 0.5 * (v_cam.min(axis=0) + v_cam.max(axis=0))
    v_cam = v_cam - v_ctr
    cam_dist = 0.62
    z_depth = cam_dist - v_cam[:, 2]
    proj_x = v_cam[:, 0] / z_depth
    proj_y = v_cam[:, 1] / z_depth

    # Supersample 2x for crisp anti-aliased edges
    ss = 2
    W, H = out_w * ss, out_h * ss
    span_x = proj_x.max() - proj_x.min()
    span_y = proj_y.max() - proj_y.min()
    scale = min((W * fill_frac) / span_x, (H * fill_frac) / span_y)
    cx = 0.5 * (proj_x.min() + proj_x.max())
    cy = 0.5 * (proj_y.min() + proj_y.max())

    sx = (proj_x - cx) * scale + W * 0.5
    sy = -(proj_y - cy) * scale + H * y_center_frac  # screen Y down

    # Rasterize triangles with Z-buffer and per-pixel textured Blinn-Phong studio lighting
    fb = np.zeros((H, W, 4), dtype=np.float32)
    zbuf = np.full((H, W), 1e9, dtype=np.float32)

    # Studio lights in camera space (+X right, +Y up, +Z toward viewer)
    L_key = np.array([-0.42 * (-sgn), 0.68, 0.60], dtype=np.float32)
    L_key /= np.linalg.norm(L_key)
    L_fill = np.array([0.65 * (-sgn), 0.15, 0.55], dtype=np.float32)
    L_fill /= np.linalg.norm(L_fill)
    L_rim = np.array([0.30 * sgn, 0.55, -0.78], dtype=np.float32)
    L_rim /= np.linalg.norm(L_rim)
    V_dir = np.array([0.0, 0.0, 1.0], dtype=np.float32)
    H_key = L_key + V_dir
    H_key /= np.linalg.norm(H_key)

    for i0, i1, i2 in tris:
        x0, y0 = sx[i0], sy[i0]
        x1, y1 = sx[i1], sy[i1]
        x2, y2 = sx[i2], sy[i2]

        # Backface cull in screen space (screen Y is down, so CCW front faces have area < 0)
        area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0)
        if area >= -1e-5:
            continue

        min_x = max(0, int(math.floor(min(x0, x1, x2))))
        max_x = min(W - 1, int(math.ceil(max(x0, x1, x2))))
        min_y = max(0, int(math.floor(min(y0, y1, y2))))
        max_y = min(H - 1, int(math.ceil(max(y0, y1, y2))))
        if min_x > max_x or min_y > max_y:
            continue

        px = np.arange(min_x, max_x + 1, dtype=np.float32) + 0.5
        py = np.arange(min_y, max_y + 1, dtype=np.float32) + 0.5
        gx, gy = np.meshgrid(px, py)

        inv_a = 1.0 / area
        w0 = ((x1 - gx) * (y2 - gy) - (y1 - gy) * (x2 - gx)) * inv_a
        w1 = ((x2 - gx) * (y0 - gy) - (y2 - gy) * (x0 - gx)) * inv_a
        w2 = 1.0 - w0 - w1

        inside = (w0 >= -1e-4) & (w1 >= -1e-4) & (w2 >= -1e-4)
        if not np.any(inside):
            continue

        z = w0 * z_depth[i0] + w1 * z_depth[i1] + w2 * z_depth[i2]
        z_sub = zbuf[min_y:max_y + 1, min_x:max_x + 1]
        mask = inside & (z < z_sub)
        if not np.any(mask):
            continue

        z_sub[mask] = z[mask]
        mw0, mw1, mw2 = w0[mask], w1[mask], w2[mask]

        # Interpolate UV and normal
        u = np.clip(mw0 * uv[i0, 0] + mw1 * uv[i1, 0] + mw2 * uv[i2, 0], 0.0, 1.0)
        v = np.clip(mw0 * uv[i0, 1] + mw1 * uv[i1, 1] + mw2 * uv[i2, 1], 0.0, 1.0)
        tx = np.clip((u * (tw - 1)).astype(np.int32), 0, tw - 1)
        ty = np.clip(((1.0 - v) * (th - 1)).astype(np.int32), 0, th - 1)

        albedo = tex_d[ty, tx]
        spec_m = tex_s[ty, tx]

        # Lift Valve's very dark charcoal slightly into clean PICO-OS dark-titanium product render tone
        albedo = np.power(np.clip(albedo, 0.0, 1.0), 0.80) * 0.88 + 0.14

        nx = mw0 * n_cam[i0, 0] + mw1 * n_cam[i1, 0] + mw2 * n_cam[i2, 0]
        ny = mw0 * n_cam[i0, 1] + mw1 * n_cam[i1, 1] + mw2 * n_cam[i2, 1]
        nz = mw0 * n_cam[i0, 2] + mw1 * n_cam[i1, 2] + mw2 * n_cam[i2, 2]
        nl = np.sqrt(nx * nx + ny * ny + nz * nz) + 1e-8
        nx /= nl
        ny /= nl
        nz /= nl

        ndl_key = np.maximum(0.0, nx * L_key[0] + ny * L_key[1] + nz * L_key[2])
        ndl_fill = np.maximum(0.0, nx * L_fill[0] + ny * L_fill[1] + nz * L_fill[2])
        ndl_rim = np.maximum(0.0, nx * L_rim[0] + ny * L_rim[1] + nz * L_rim[2])
        ndh = np.maximum(0.0, nx * H_key[0] + ny * H_key[1] + nz * H_key[2])
        ndv = np.maximum(0.0, nz)

        spec = (np.power(ndh, 32.0) * 0.42 + np.power(ndh, 8.0) * 0.12) * (0.45 + 0.75 * spec_m[:, 0])
        rim = np.power(1.0 - ndv, 2.6) * (0.28 + 0.35 * ndl_rim)
        hemi = 0.5 + 0.5 * ny

        diff_light = 0.28 + 0.20 * hemi + 0.78 * ndl_key + 0.28 * ndl_fill
        rgb = albedo * diff_light[:, None] + (spec + rim)[:, None] * np.array([0.92, 0.95, 1.0], dtype=np.float32)

        sub_fb = fb[min_y:max_y + 1, min_x:max_x + 1]
        sub_fb[mask, :3] = np.clip(rgb, 0.0, 1.0)
        sub_fb[mask, 3] = 1.0

    rgba = np.clip(fb * 255.0, 0.0, 255.0).astype(np.uint8)
    img = Image.fromarray(rgba, mode="RGBA").resize((out_w, out_h), Image.Resampling.LANCZOS)

    if dimmed:
        r, g, b, a = img.split()
        rgb_img = Image.merge("RGB", (r, g, b))
        rgb_img = ImageEnhance.Color(rgb_img).enhance(0.15)
        rgb_img = ImageEnhance.Brightness(rgb_img).enhance(0.55)
        r2, g2, b2 = rgb_img.split()
        a2 = a.point(lambda p: int(p * 0.55))
        img = Image.merge("RGBA", (r2, g2, b2, a2))

    return img


# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

def main() -> int:
    ap = argparse.ArgumentParser(description="Build Valve Index Knuckles assets for PicoIndexBridge.")
    ap.add_argument(
        "--steamvr-rendermodels",
        type=Path,
        default=Path(r"C:\Program Files (x86)\Steam\steamapps\common\SteamVR\drivers\indexcontroller\resources\rendermodels"),
    )
    ap.add_argument(
        "--out-root",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "headset" / "assets",
    )
    ap.add_argument("--xrshell-only", action="store_true", help="Skip generating the Settings icons.")
    args = ap.parse_args()

    if not (args.steamvr_rendermodels / "valve_controller_knu_1_0_left" / "body.obj").exists():
        print(f"ERROR: SteamVR Index rendermodels not found at {args.steamvr_rendermodels}", file=sys.stderr)
        return 1

    xr_dir = args.out_root / "xrshell_assets"
    print("[1/4] Providing missing XRShell Knuckles shaders (keeping existing files)...")
    ensure_xrshell_shaders(xr_dir / "shader")

    print("[2/4] Building 2048x1024 PIB_Knuckles.png atlas + 5-step battery strip...")
    build_atlas(args.steamvr_rendermodels, xr_dir / "texture" / "PIB_Knuckles.png")

    print("[3/4] Converting 16-bone skinned PIB_Knuckles .MESH + .xra animations...")
    metrics = build_xrshell_mesh_and_skeleton(args.steamvr_rendermodels, xr_dir / "mesh" / "PIB_Knuckles")
    print(f"      nv={metrics['nv']} ntri={metrics['ntri']} ccw={metrics['ccw_ratio']*100:.2f}% "
          f"max_forward_pos_err={metrics['max_pos_err_mm']:.6f} mm")
    if metrics["max_pos_err_mm"] > 0.01:
        print("ERROR: Forward mesh transform error exceeded 0.01 mm!", file=sys.stderr)
        return 2

    if args.xrshell_only:
        print(f"SUCCESS: XRShell assets built under {xr_dir}")
        return 0

    print("[4/4] Rendering studio Knuckles UI icons for PICO Settings & Quick Settings...")
    icon_dir = args.out_root / "settings_icons"
    icon_dir.mkdir(parents=True, exist_ok=True)
    for side in ("left", "right"):
        qs = render_knuckles_icon(args.steamvr_rendermodels, side, 360, 402, fill_frac=0.80, y_center_frac=0.40)
        qs.save(icon_dir / f"knuckles_qs_{side}.png", optimize=True)

        sp = render_knuckles_icon(args.steamvr_rendermodels, side, 510, 756, fill_frac=0.88, y_center_frac=0.50)
        sp.save(icon_dir / f"knuckles_set_{side}_paired.png", optimize=True)

        su = render_knuckles_icon(args.steamvr_rendermodels, side, 510, 756, fill_frac=0.88, y_center_frac=0.50, dimmed=True)
        su.save(icon_dir / f"knuckles_set_{side}_unavail.png", optimize=True)

    print(f"SUCCESS: All Knuckles assets built under {args.out_root}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
