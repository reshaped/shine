#!/usr/bin/env python3
"""Compile OBJ or glTF static stages into Shine SHNW binaries for Dreamcast.

Performs coplanar wall simplification (without T-junctions), optional diagonal
ribbon subdivision for PowerVR2 32x32 tile locality, multi-seed stripification,
optional coarse LOD cell generation, normal-cone computation, palette-indexed
corner packing, and block hints for the renderer's short paths.

Example:
    python3 tools/world.py level.obj -o build/level.shnw --cell-size 128 --report
"""
from __future__ import annotations

import argparse
from collections import defaultdict
from contextlib import ExitStack
import json
import math
from pathlib import Path
import re
import struct
import tempfile

import mesh as gltf_mesh
import shnw
from shnw import (BLOCK_EXTENTS, BLOCK_LINEAR, BLOCK_NO_GROUND, BLOCK_NO_WALL,
                  CORNER_EOL, CORNER_INDEXED, CORNER_POS_SHIFT, CORNER_UV32,
                  MAX_POS, WFLAG_DOUBLE_SIDED, WFLAG_HAS_CONE, WFLAG_NO_FOG,
                  WFLAG_PLAIN, WFLAG_RECEIVE_SHADOW, WFLAG_TEXTURED, WFLAG_UV16,
                  WORLD_NO_TEX, encode)

WLIST_OPAQUE = 0
WLIST_PUNCH = 1
WLIST_TRANS = 2

STAGE_LOD_VARIANT = 0x8000
STAGE_LOD_TAG = 0x80000000

# PowerVR2 header bits
PCW_POLY = 4 << 29
PCW_LIST_OPAQUE = 0 << 24
PCW_LIST_TRANS = 2 << 24
PCW_LIST_PUNCH = 4 << 24
PCW_GOURAUD = 1 << 1
PCW_UV16 = 1 << 0
PCW_TEXTURE = 1 << 3
PCW_SHADOW = 1 << 7
PCW_GROUP_STRIP_6 = (1 << 23) | (3 << 18)
ISP_DEPTH_GE = 6 << 29
ISP_CULL_SMALL = 1 << 27
ISP_CULL_CW = 3 << 27
ISP_TEXTURE = 1 << 25
ISP_GOURAUD = 1 << 23
ISP_UV16 = 1 << 22
TSP_OP_BLEND = (1 << 29) | (0 << 26)
TSP_ALPHA_BLEND = (1 << 20) | (4 << 29) | (5 << 26)
TSP_BILINEAR = 1 << 13
TSP_NO_FOG = 2 << 22
TSP_MODULATE = 1 << 6
TSP_MODULATE_ALPHA = 3 << 6


def f32_to_uv16_bits(v: float) -> int:
    u32 = struct.unpack('<I', struct.pack('<f', v))[0]
    exp = (u32 >> 23) & 0xFF
    if exp == 0xFF:
        return (u32 >> 16) & 0xFFFF
    rounded = u32 + 0x7fff + ((u32 >> 16) & 1)
    return (rounded >> 16) & 0xFFFF


def pack_uv16(u: float, v: float) -> int:
    return (f32_to_uv16_bits(u) << 16) | f32_to_uv16_bits(v)


def uv16_close(u: float, v: float, tol: float = 2.5e-3) -> bool:
    for val in (u, v):
        bits = f32_to_uv16_bits(val) << 16
        rt = struct.unpack('<f', struct.pack('<I', bits))[0]
        if abs(rt - val) > tol * max(1.0, abs(val)):
            return False
    return True


def parse_obj(path: Path):
    positions = []
    texcoords = []
    normals = []
    materials = {}
    mat_names = []
    cur_mat = 'default'
    tris_by_mat = defaultdict(list)

    def ensure_mat(name: str) -> int:
        if name not in materials:
            materials[name] = len(mat_names)
            mat_names.append(name)
        return materials[name]

    def index(token, values, kind):
        number = int(token)
        i = number - 1 if number > 0 else len(values) + number
        if not 0 <= i < len(values):
            raise ValueError(f'{kind} index {number} is out of range')
        return i

    def vector(parts, size):
        if len(parts) < size + 1:
            raise ValueError(f'expected {size} coordinates')
        result = tuple(struct.unpack('<f', struct.pack('<f', float(x)))[0]
                       for x in parts[1:size + 1])
        if not all(map(math.isfinite, result)):
            raise ValueError('coordinates must be finite')
        return result

    for number, raw in enumerate(path.read_text(encoding='utf-8').splitlines(), 1):
        parts = raw.partition('#')[0].split()
        if not parts:
            continue
        cmd = parts[0]
        try:
            if cmd == 'v':
                positions.append(vector(parts, 3))
            elif cmd == 'vt':
                u, v = vector(parts, 2)
                texcoords.append((u, 1.0 - v))
            elif cmd == 'vn':
                normals.append(vector(parts, 3))
            elif cmd == 'usemtl':
                if len(parts) < 2:
                    raise ValueError('missing material name')
                cur_mat = ' '.join(parts[1:])
            elif cmd == 'f':
                if len(parts) < 4:
                    raise ValueError('a face needs at least three vertices')
                mid = ensure_mat(cur_mat)
                verts = []
                for tok in parts[1:]:
                    indices = tok.split('/')
                    if len(indices) > 3:
                        raise ValueError(f'invalid face corner {tok}')
                    vi, ti, ni = (indices + ['', ''])[:3]
                    verts.append((index(vi, positions, 'position'),
                                  index(ti, texcoords, 'UV') if ti else None,
                                  index(ni, normals, 'normal') if ni else None))
                for tri in _triangulate_obj_face(positions, verts):
                    tris_by_mat[mid].append(tri)
        except (ValueError, OverflowError) as error:
            raise ValueError(f'line {number}: {error}') from error

    mat_infos = [{'name': name, 'list': WLIST_OPAQUE, 'double_sided': False,
                  'unlit': False, 'textured': False} for name in mat_names]
    return positions, texcoords, normals, mat_infos, tris_by_mat


def _light_vertex(p, n, u, v, base_argb, lx, ly, lz, ambient, intensity, unlit):
    p32 = tuple(struct.unpack('<f', struct.pack('<f', c))[0] for c in p)
    u32, v32 = (struct.unpack('<f', struct.pack('<f', c))[0] for c in (u, v))
    a8 = (base_argb >> 24) & 255
    r8 = (base_argb >> 16) & 255
    g8 = (base_argb >> 8) & 255
    b8 = base_argb & 255
    if unlit:
        argb = base_argb
    else:
        nlen = math.sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2])
        if nlen > 1e-7:
            nx, ny, nz = n[0] / nlen, n[1] / nlen, n[2] / nlen
        else:
            nx, ny, nz = 0.0, 1.0, 0.0
        dot = max(0.0, nx * lx + ny * ly + nz * lz)
        lit = min(1.0, max(0.0, ambient + intensity * dot))
        r8 = min(255, int(round(r8 * lit)))
        g8 = min(255, int(round(g8 * lit)))
        b8 = min(255, int(round(b8 * lit)))
        argb = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8
    return (p32[0], p32[1], p32[2], u32, v32, argb)


def load_gltf_lit(path: Path, lx: float, ly: float, lz: float,
                  intensity: float, ambient: float, force_double_sided: bool):
    try:
        scene = gltf_mesh._Scene(path)
        gltf_mats = scene.doc.get('materials', [])
        mat_infos = []
        for i, m in enumerate(gltf_mats):
            alpha = m.get('alphaMode', 'OPAQUE')
            wlist = (WLIST_TRANS if alpha == 'BLEND'
                     else WLIST_PUNCH if alpha == 'MASK' else WLIST_OPAQUE)
            pbr = m.get('pbrMetallicRoughness', {})
            has_tex = 'baseColorTexture' in pbr
            factor = pbr.get('baseColorFactor', (1.0, 1.0, 1.0, 1.0))
            unlit = 'KHR_materials_unlit' in m.get('extensions', {})
            mat_infos.append({
                'name': m.get('name') or f'material_{i}',
                'list': wlist,
                'double_sided': bool(m.get('doubleSided', False)) or force_double_sided,
                'unlit': unlit,
                'textured': has_tex,
                'factor': factor,
            })

        default_mid = None
        lit_by_mat = defaultdict(list)
        for mesh, world in scene.instances():
            for prim in mesh['primitives']:
                if 'material' in prim:
                    mid = gltf_mesh._item(range(len(gltf_mats)), prim['material'], 'material')
                else:
                    if default_mid is None:
                        default_mid = len(mat_infos)
                        mat_infos.append({
                            'name': 'default', 'list': WLIST_OPAQUE,
                            'double_sided': force_double_sided, 'unlit': False,
                            'textured': False,
                            'factor': (1.0, 1.0, 1.0, 1.0),
                        })
                    mid = default_mid
                info = mat_infos[mid]
                fx, fy, fz, fa = info.get('factor', (1.0, 1.0, 1.0, 1.0))
                vertices, faces = gltf_mesh._geometry(scene, prim, world)
                for a, b, c in faces:
                    tri_v = []
                    for idx in (a, b, c):
                        vx, vy, vz, nx, ny, nz, u, v, cargb = vertices[idx]
                        ca = round(min(1.0, max(0.0, ((cargb >> 24) & 255) / 255.0 * fa)) * 255)
                        cr = round(min(1.0, max(0.0, ((cargb >> 16) & 255) / 255.0 * fx)) * 255)
                        cg = round(min(1.0, max(0.0, ((cargb >> 8) & 255) / 255.0 * fy)) * 255)
                        cb = round(min(1.0, max(0.0, (cargb & 255) / 255.0 * fz)) * 255)
                        if info['list'] == WLIST_OPAQUE:
                            ca = 255
                        base = (ca << 24) | (cr << 16) | (cg << 8) | cb
                        tri_v.append(_light_vertex((vx, vy, vz), (nx, ny, nz), u, v,
                                                   base, lx, ly, lz, ambient, intensity,
                                                   info['unlit']))
                    tri = tuple(tri_v)
                    if _tri_normal_area(tri)[1] > 0.0:
                        lit_by_mat[mid].append(tri)
        return mat_infos, lit_by_mat, list(scene.external_inputs)
    except (AttributeError, KeyError, TypeError, OverflowError, struct.error) as exc:
        raise ValueError(f'invalid glTF data ({exc})') from exc


def _segments_intersect(a, b, c, d):
    def orient(p, q, r):
        return (q[0] - p[0]) * (r[1] - p[1]) - (q[1] - p[1]) * (r[0] - p[0])

    o1 = orient(a, b, c)
    o2 = orient(a, b, d)
    o3 = orient(c, d, a)
    o4 = orient(c, d, b)
    return (o1 * o2 < -1e-10) and (o3 * o4 < -1e-10)


def _triangulate_obj_face(positions, verts):
    """Triangulate an OBJ face in 2D via ear clipping, preserving winding."""
    if len(verts) == 3:
        return [(verts[0], verts[1], verts[2])]
    pts = [positions[v[0]] for v in verts]
    nx = ny = nz = 0.0
    n = len(pts)
    for i in range(n):
        x0, y0, z0 = pts[i]
        x1, y1, z1 = pts[(i + 1) % n]
        nx += (y0 - y1) * (z0 + z1)
        ny += (z0 - z1) * (x0 + x1)
        nz += (x0 - x1) * (y0 + y1)
    nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
    if nlen < 1e-9:
        raise ValueError('degenerate or self-intersecting polygon face')
    normal = (nx / nlen, ny / nlen, nz / nlen)
    t_axis, b_axis = _plane_basis(normal)
    origin = pts[0]
    poly2d = []
    for p in pts:
        dx, dy, dz = p[0] - origin[0], p[1] - origin[1], p[2] - origin[2]
        poly2d.append((dx * t_axis[0] + dy * t_axis[1] + dz * t_axis[2],
                       dx * b_axis[0] + dy * b_axis[1] + dz * b_axis[2]))
    for i in range(n):
        a, b = poly2d[i], poly2d[(i + 1) % n]
        for j in range(i + 2, n):
            if i == 0 and j == n - 1:
                continue
            if _segments_intersect(a, b, poly2d[j], poly2d[(j + 1) % n]):
                raise ValueError('self-intersecting polygon face')
    signed = sum(poly2d[i][0] * poly2d[(i + 1) % n][1] -
                 poly2d[(i + 1) % n][0] * poly2d[i][1] for i in range(n))
    if signed < 0.0:
        poly2d = [(x, -y) for x, y in poly2d]
    tri_idxs = _ear_clip_2d(poly2d)
    if tri_idxs is None:
        raise ValueError('cannot triangulate concave or self-intersecting polygon face')
    return [(verts[ia], verts[ib], verts[ic]) for ia, ib, ic in tri_idxs]


def _tri_normal_area(tri):
    a, b, c = tri
    e1x, e1y, e1z = b[0] - a[0], b[1] - a[1], b[2] - a[2]
    e2x, e2y, e2z = c[0] - a[0], c[1] - a[1], c[2] - a[2]
    nx = e1y * e2z - e1z * e2y
    ny = e1z * e2x - e1x * e2z
    nz = e1x * e2y - e1y * e2x
    nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
    if nlen < 1e-7:
        return (0.0, 0.0, 0.0), 0.0
    return (nx / nlen, ny / nlen, nz / nlen), 0.5 * nlen


def _plane_basis(normal):
    nx, ny, nz = normal
    if abs(nx) < 0.9:
        rx, ry, rz = 1.0, 0.0, 0.0
    else:
        rx, ry, rz = 0.0, 1.0, 0.0
    tx = ry * nz - rz * ny
    ty = rz * nx - rx * nz
    tz = rx * ny - ry * nx
    tlen = math.sqrt(tx * tx + ty * ty + tz * tz)
    tx, ty, tz = tx / tlen, ty / tlen, tz / tlen
    bx = ny * tz - nz * ty
    by = nz * tx - nx * tz
    bz = nx * ty - ny * tx
    return (tx, ty, tz), (bx, by, bz)


def _fit_affine_uv(tri, origin, t_axis, b_axis):
    pts2 = []
    for v in tri:
        dx, dy, dz = v[0] - origin[0], v[1] - origin[1], v[2] - origin[2]
        s = dx * t_axis[0] + dy * t_axis[1] + dz * t_axis[2]
        t = dx * b_axis[0] + dy * b_axis[1] + dz * b_axis[2]
        pts2.append((s, t, v[3], v[4]))
    (s0, t0, u0, v0), (s1, t1, u1, v1), (s2, t2, u2, v2) = pts2
    ds1, dt1 = s1 - s0, t1 - t0
    ds2, dt2 = s2 - s0, t2 - t0
    det = ds1 * dt2 - dt1 * ds2
    if abs(det) < 1e-9:
        return None
    inv = 1.0 / det
    du_s = ((u1 - u0) * dt2 - (u2 - u0) * dt1) * inv
    du_t = (ds1 * (u2 - u0) - ds2 * (u1 - u0)) * inv
    dv_s = ((v1 - v0) * dt2 - (v2 - v0) * dt1) * inv
    dv_t = (ds1 * (v2 - v0) - ds2 * (v1 - v0)) * inv
    return (s0, t0, u0, v0, du_s, du_t, dv_s, dv_t)


def _ear_clip_2d(poly2d):
    """Triangulate a simple CCW 2D polygon into index triples."""
    n = len(poly2d)
    if n < 3:
        return None
    if n == 3:
        return [(0, 1, 2)]
    if n == 4:
        def cross(i, j, k):
            ax, ay = poly2d[i]
            bx, by = poly2d[j]
            cx, cy = poly2d[k]
            return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)

        c0a, c0b = cross(0, 1, 2), cross(0, 2, 3)
        c1a, c1b = cross(1, 2, 3), cross(1, 3, 0)
        if c0a > 1e-8 and c0b > 1e-8 and min(c0a, c0b) >= min(c1a, c1b):
            return [(0, 1, 2), (0, 2, 3)]
        if c1a > 1e-8 and c1b > 1e-8:
            return [(1, 2, 3), (1, 3, 0)]

    idxs = list(range(n))
    tris = []

    def area2(ia, ib, ic):
        ax, ay = poly2d[ia]
        bx, by = poly2d[ib]
        cx, cy = poly2d[ic]
        return (bx - ax) * (cy - ay) - (by - ay) * (cx - ax)

    def inside(ia, ib, ic, ip):
        return (area2(ia, ib, ip) >= -1e-8 and
                area2(ib, ic, ip) >= -1e-8 and
                area2(ic, ia, ip) >= -1e-8)

    guard = 0
    while len(idxs) > 3 and guard <= n:
        guard += 1
        ear_found = False
        m = len(idxs)
        for k in range(m):
            ia, ib, ic = idxs[(k - 1) % m], idxs[k], idxs[(k + 1) % m]
            if area2(ia, ib, ic) <= 1e-8:
                continue
            if any(inside(ia, ib, ic, idxs[j])
                   for j in range(m) if idxs[j] not in (ia, ib, ic)):
                continue
            tris.append((ia, ib, ic))
            del idxs[k]
            ear_found = True
            break
        if not ear_found:
            return None
    if len(idxs) != 3 or area2(idxs[0], idxs[1], idxs[2]) <= 1e-8:
        return None
    tris.append((idxs[0], idxs[1], idxs[2]))
    return tris


def simplify_coplanar_walls(lit_by_mat, mat_infos):
    """Collapse subdivided planar walls/floors with affine UVs into minimal polygons
    while locking corners and cross-material boundaries to prevent T-junctions.

    Returns dict[mid -> list[tuple(tris, is_simplified_group)]].
    """
    pos_mats = defaultdict(set)
    for mid, tris in lit_by_mat.items():
        for tri in tris:
            for v in tri:
                pos_mats[v[:3]].add(mid)
    cross_mat_locked = {p for p, ms in pos_mats.items() if len(ms) > 1}

    results = {}
    for mid, tris in lit_by_mat.items():
        if mat_infos[mid]['list'] == WLIST_TRANS:
            results[mid] = [([t], False) for t in tris]
            continue
        textured = mat_infos[mid]['textured']
        tri_norms = [_tri_normal_area(t) for t in tris]
        opp_edges = defaultdict(list)
        for ti, tri in enumerate(tris):
            for k in range(3):
                pa, pb = tri[k][:3], tri[(k + 1) % 3][:3]
                opp_edges[(pa, pb)].append((ti, k))

        claimed = [False] * len(tris)
        patches = []
        for seed in range(len(tris)):
            if claimed[seed]:
                continue
            n0, area0 = tri_norms[seed]
            if area0 <= 0.0:
                claimed[seed] = True
                continue
            t0 = tris[seed]
            argb0 = t0[0][5]
            if t0[1][5] != argb0 or t0[2][5] != argb0:
                claimed[seed] = True
                patches.append(([seed], None))
                continue

            origin = t0[0][:3]
            t_axis, b_axis = _plane_basis(n0)
            uv_fit = _fit_affine_uv(t0, origin, t_axis, b_axis) if textured else None
            if textured and uv_fit is None:
                claimed[seed] = True
                patches.append(([seed], None))
                continue

            claimed[seed] = True
            group = [seed]
            queue = [seed]
            while queue:
                cur = queue.pop()
                ct = tris[cur]
                for k in range(3):
                    va, vb = ct[k], ct[(k + 1) % 3]
                    pa, pb = va[:3], vb[:3]
                    for nti, nk in opp_edges.get((pb, pa), ()):
                        if claimed[nti]:
                            continue
                        nt = tris[nti]
                        nn, narea = tri_norms[nti]
                        if narea <= 0.0:
                            continue
                        if nn[0] * n0[0] + nn[1] * n0[1] + nn[2] * n0[2] < 1.0 - 1e-5:
                            continue
                        if nt[0][5] != argb0 or nt[1][5] != argb0 or nt[2][5] != argb0:
                            continue
                        # Shared edge corners must agree in UV.
                        nva, nvb = nt[(nk + 1) % 3], nt[nk]
                        if textured and (abs(nva[3] - va[3]) > 1e-4 or
                                         abs(nva[4] - va[4]) > 1e-4 or
                                         abs(nvb[3] - vb[3]) > 1e-4 or
                                         abs(nvb[4] - vb[4]) > 1e-4):
                            continue
                        # A shared edge can hide a change in texture scale.
                        # The third vertex must also match the seed triangle's UV map and plane.
                        vc = nt[(nk + 2) % 3]
                        dx = vc[0] - origin[0]
                        dy = vc[1] - origin[1]
                        dz = vc[2] - origin[2]
                        dist = abs(dx * n0[0] + dy * n0[1] + dz * n0[2])
                        span = max(1.0, math.sqrt(dx * dx + dy * dy + dz * dz))
                        if dist > 1e-4 * span:
                            continue
                        if textured:
                            s = dx * t_axis[0] + dy * t_axis[1] + dz * t_axis[2]
                            t = dx * b_axis[0] + dy * b_axis[1] + dz * b_axis[2]
                            s0, t0_c, u0, v0, du_s, du_t, dv_s, dv_t = uv_fit
                            up = u0 + du_s * (s - s0) + du_t * (t - t0_c)
                            vp = v0 + dv_s * (s - s0) + dv_t * (t - t0_c)
                            tol = 1e-4 * max(1.0, abs(vc[3]), abs(vc[4]))
                            if abs(vc[3] - up) > tol or abs(vc[4] - vp) > tol:
                                continue
                        claimed[nti] = True
                        group.append(nti)
                        queue.append(nti)
            patches.append((group, (origin, n0, t_axis, b_axis)))

        # Extract candidate single-loop boundaries and lock all geometric corners.
        locked = set(cross_mat_locked)
        patch_loops = []
        for group, frame in patches:
            if len(group) < 3 or frame is None:
                for ti in group:
                    for v in tris[ti]:
                        locked.add(v[:3])
                patch_loops.append(None)
                continue

            edge_counts = defaultdict(int)
            vert_attr = {}
            tri_area_sum = 0.0
            for ti in group:
                tri_area_sum += tri_norms[ti][1]
                t = tris[ti]
                for k in range(3):
                    va, vb = t[k], t[(k + 1) % 3]
                    pa, pb = va[:3], vb[:3]
                    vert_attr[pa] = va
                    if edge_counts[(pb, pa)] > 0:
                        edge_counts[(pb, pa)] -= 1
                    else:
                        edge_counts[(pa, pb)] += 1

            b_edges = [e for e, cnt in edge_counts.items() if cnt == 1]
            invalid_mult = any(cnt > 1 for cnt in edge_counts.values())
            next_v = {}
            in_deg = defaultdict(int)
            valid_loop = not invalid_mult and len(b_edges) >= 3
            if valid_loop:
                for pa, pb in b_edges:
                    if pa in next_v:
                        valid_loop = False
                        break
                    next_v[pa] = pb
                    in_deg[pb] += 1
            if valid_loop and any(in_deg[p] != 1 for p in next_v):
                valid_loop = False

            loop = []
            if valid_loop:
                start_p = b_edges[0][0]
                cur_p = start_p
                while True:
                    loop.append(cur_p)
                    cur_p = next_v[cur_p]
                    if cur_p == start_p or len(loop) > len(b_edges):
                        break
                if len(loop) != len(b_edges) or cur_p != start_p:
                    valid_loop = False

            if valid_loop:
                origin, _, t_axis, b_axis = frame
                poly2d = []
                for p in loop:
                    dx, dy, dz = p[0] - origin[0], p[1] - origin[1], p[2] - origin[2]
                    poly2d.append((dx * t_axis[0] + dy * t_axis[1] + dz * t_axis[2],
                                   dx * b_axis[0] + dy * b_axis[1] + dz * b_axis[2]))
                loop_area = 0.5 * sum(
                    poly2d[i][0] * poly2d[(i + 1) % len(poly2d)][1] -
                    poly2d[(i + 1) % len(poly2d)][0] * poly2d[i][1]
                    for i in range(len(poly2d))
                )
                # Matching signed area rules out interior holes.
                if loop_area <= 0.0 or abs(loop_area - tri_area_sum) > 1e-3 * max(1.0, tri_area_sum):
                    valid_loop = False

            if not valid_loop:
                for ti in group:
                    for v in tris[ti]:
                        locked.add(v[:3])
                patch_loops.append(None)
                continue

            # Lock true geometric turning corners along the boundary loop.
            m = len(loop)
            for i in range(m):
                x0, y0 = poly2d[(i - 1) % m]
                x1, y1 = poly2d[i]
                x2, y2 = poly2d[(i + 1) % m]
                dx1, dy1 = x1 - x0, y1 - y0
                dx2, dy2 = x2 - x1, y2 - y1
                l1 = math.hypot(dx1, dy1)
                l2 = math.hypot(dx2, dy2)
                if l1 < 1e-7 or l2 < 1e-7:
                    locked.add(loop[i])
                    continue
                sin_turn = abs(dx1 * dy2 - dy1 * dx2) / (l1 * l2)
                cos_turn = (dx1 * dx2 + dy1 * dy2) / (l1 * l2)
                if cos_turn <= 0.0 or sin_turn > 1e-4:
                    locked.add(loop[i])
            patch_loops.append((loop, poly2d, vert_attr))

        # Re-evaluate candidate patches until fallback locks converge so no T-junction forms.
        simplified = [None] * len(patches)
        changed = True
        while changed:
            changed = False
            for idx, ((group, _), info) in enumerate(zip(patches, patch_loops)):
                if info is None:
                    continue
                loop, poly2d, vert_attr = info
                loop_set = set(loop)
                # Any locked interior vertex prevents collapsing this patch.
                has_locked_interior = any(
                    v[:3] in locked and v[:3] not in loop_set
                    for ti in group for v in tris[ti]
                )
                kept_p = []
                kept_2d = []
                if not has_locked_interior:
                    for p, p2 in zip(loop, poly2d):
                        if p in locked:
                            kept_p.append(p)
                            kept_2d.append(p2)
                tri_indices = None
                if (not has_locked_interior and
                        3 <= len(kept_p) <= MAX_POS and
                        len(kept_p) - 2 < len(group)):
                    tri_indices = _ear_clip_2d(kept_2d)
                if not tri_indices or len(tri_indices) >= len(group):
                    patch_loops[idx] = None
                    simplified[idx] = None
                    for ti in group:
                        for v in tris[ti]:
                            if v[:3] not in locked:
                                locked.add(v[:3])
                                changed = True
                else:
                    simplified[idx] = [
                        (vert_attr[kept_p[ia]], vert_attr[kept_p[ib]], vert_attr[kept_p[ic]])
                        for ia, ib, ic in tri_indices
                    ]

        out_groups = []
        for idx, (group, _) in enumerate(patches):
            if simplified[idx] is None:
                for ti in group:
                    out_groups.append(([tris[ti]], False))
            else:
                out_groups.append((simplified[idx], True))
        results[mid] = out_groups
    return results


def _interp_vert(va, vb, t: float):
    x = struct.unpack('<f', struct.pack('<f', va[0] + (vb[0] - va[0]) * t))[0]
    y = struct.unpack('<f', struct.pack('<f', va[1] + (vb[1] - va[1]) * t))[0]
    z = struct.unpack('<f', struct.pack('<f', va[2] + (vb[2] - va[2]) * t))[0]
    u = struct.unpack('<f', struct.pack('<f', va[3] + (vb[3] - va[3]) * t))[0]
    v = struct.unpack('<f', struct.pack('<f', va[4] + (vb[4] - va[4]) * t))[0]
    if va[5] == vb[5]:
        argb = va[5]
    else:
        chs = []
        for sh in (24, 16, 8, 0):
            ca = (va[5] >> sh) & 255
            cb = (vb[5] >> sh) & 255
            chs.append(int(round(ca + (cb - ca) * t)) & 255)
        argb = (chs[0] << 24) | (chs[1] << 16) | (chs[2] << 8) | chs[3]
    return (x, y, z, u, v, argb)


def subdivide_diagonal_tris(tris, max_span: float):
    """Split long diagonal ribbon triangles whose AABB bloats PVR 32x32 tile binning."""
    if max_span <= 0:
        return tris
    out = []
    queue = list(tris)
    while queue:
        tri = queue.pop()
        a, b, c = tri
        xs = (a[0], b[0], c[0])
        ys = (a[1], b[1], c[1])
        zs = (a[2], b[2], c[2])
        spans = sorted((max(xs) - min(xs), max(ys) - min(ys), max(zs) - min(zs)),
                       reverse=True)
        # Subdivide thin diagonal spans where two axes exceed max_span.
        # High box-to-triangle area ratio distinguishes rails from broad walls.
        _, area = _tri_normal_area(tri)
        diag_box = spans[0] * spans[1]
        if spans[1] > max_span and area > 0.0 and diag_box > 6.0 * area:
            edges = [
                (math.dist(a[:3], b[:3]), 0),
                (math.dist(b[:3], c[:3]), 1),
                (math.dist(c[:3], a[:3]), 2),
            ]
            longest, idx = max(edges)
            if longest > max_span:
                v0, v1, v2 = tri[idx], tri[(idx + 1) % 3], tri[(idx + 2) % 3]
                vm = _interp_vert(v0, v1, 0.5)
                if vm[:3] != v0[:3] and vm[:3] != v1[:3]:
                    queue.append((v0, vm, v2))
                    queue.append((vm, v1, v2))
                    continue
        out.append(tri)
    return out


def compute_normal_cone(tris, low, high, double_sided: bool):
    if double_sided or not tris:
        return (0.0, 0.0, 0.0), -1.0, 0.0, False
    normals = []
    sx = sy = sz = 0.0
    for a, b, c in tris:
        e1x, e1y, e1z = b[0] - a[0], b[1] - a[1], b[2] - a[2]
        e2x, e2y, e2z = c[0] - a[0], c[1] - a[1], c[2] - a[2]
        nx = e1y * e2z - e1z * e2y
        ny = e1z * e2x - e1x * e2z
        nz = e1x * e2y - e1y * e2x
        nlen = math.sqrt(nx * nx + ny * ny + nz * nz)
        if nlen < 1e-6:
            return (0.0, 0.0, 0.0), -1.0, 0.0, False
        nx, ny, nz = nx / nlen, ny / nlen, nz / nlen
        normals.append((nx, ny, nz))
        sx += nx
        sy += ny
        sz += nz
    if not normals:
        return (0.0, 0.0, 0.0), -1.0, 0.0, False
    alen = math.sqrt(sx * sx + sy * sy + sz * sz)
    if alen < 1e-5:
        return (0.0, 0.0, 0.0), -1.0, 0.0, False
    ax, ay, az = shnw._f32(sx / alen), shnw._f32(sy / alen), shnw._f32(sz / alen)
    min_dot = min(nx * ax + ny * ay + nz * az for nx, ny, nz in normals)
    # Include a small angular margin so coplanar blocks keep tan_sq > 0 and
    # binary32 axis rounding cannot falsely cull grazing front-facing geometry.
    sin_half = min(1.0, math.sqrt(max(0.0, 1.0 - min_dot * min_dot)) + 1e-4)
    cos_half = math.sqrt(max(0.0, 1.0 - sin_half * sin_half))
    if cos_half <= 0.08:
        return (0.0, 0.0, 0.0), -1.0, 0.0, False
    tan_sq = (sin_half * sin_half) / (cos_half * cos_half)
    try:
        dx = shnw.half_extent(low[0], high[0])
        dy = shnw.half_extent(low[1], high[1])
        dz = shnw.half_extent(low[2], high[2])
        radius = math.sqrt(dx * dx + dy * dy + dz * dz)
        r_raw = radius / cos_half
        if not math.isfinite(r_raw) or not math.isfinite(tan_sq):
            return (0.0, 0.0, 0.0), -1.0, 0.0, False
        max_f32 = float.fromhex('0x1.fffffep127')
        if r_raw > max_f32 or tan_sq > max_f32:
            return (0.0, 0.0, 0.0), -1.0, 0.0, False
        r_over_cos = shnw._f32(r_raw)
        if r_over_cos < r_raw:
            bits = struct.unpack('<I', struct.pack('<f', r_over_cos))[0]
            if bits >= 0x7f7fffff:
                return (0.0, 0.0, 0.0), -1.0, 0.0, False
            r_over_cos = struct.unpack('<f', struct.pack('<I', bits + 1))[0]
        tan_sq_f32 = shnw._f32(tan_sq)
        if tan_sq_f32 < tan_sq:
            bits = struct.unpack('<I', struct.pack('<f', tan_sq_f32))[0]
            if bits >= 0x7f7fffff:
                return (0.0, 0.0, 0.0), -1.0, 0.0, False
            tan_sq_f32 = struct.unpack('<f', struct.pack('<I', bits + 1))[0]
    except (OverflowError, ValueError):
        return (0.0, 0.0, 0.0), -1.0, 0.0, False
    return (ax, ay, az), tan_sq_f32, r_over_cos, True


def _axial_footprint(pts):
    xs = [p[0] for p in pts]
    ys = [p[1] for p in pts]
    zs = [p[2] for p in pts]
    dx = max(xs) - min(xs)
    dy = max(ys) - min(ys)
    dz = max(zs) - min(zs)
    return dx * dy + dy * dz + dz * dx


def stripify(tris, pos_map, preserve_order: bool = False):
    # Positions can share projection work across a seam. A strip also
    # shares UVs and baked color at its connecting edge, so compare all three.
    def key(v):
        pidx = pos_map[v[:3]]
        return (pidx, v[3], v[4], v[5])

    tri_corners = []
    tri_boxes = []
    edges = defaultdict(list)
    for ti, (a, b, c) in enumerate(tris):
        ka, kb, kc = key(a), key(b), key(c)
        tri_corners.append(((ka, a), (kb, b), (kc, c)))
        tri_boxes.append(_axial_footprint((a, b, c)))
        edges[(ka, kb)].append((ti, 0))
        edges[(kb, kc)].append((ti, 1))
        edges[(kc, ka)].append((ti, 2))

    used = [False] * len(tris)

    def trial_grow(start, rot):
        t = tri_corners[start]
        taken = {start}
        k0, v0 = t[rot]
        k1, v1 = t[(rot + 1) % 3]
        k2, v2 = t[(rot + 2) % 3]
        skeys = [k0, k1, k2]
        svals = [v0, v1, v2]
        group_pts = [v0, v1, v2]
        group_count = 1
        group_foot = tri_boxes[start]
        odd = True
        while True:
            ek = (skeys[-1], skeys[-2]) if odd else (skeys[-2], skeys[-1])
            nxt = None
            for nti, ei in edges.get(ek, ()):
                if preserve_order and nti != start + len(taken):
                    continue
                if not used[nti] and nti not in taken:
                    nxt = (nti, ei)
                    break
            if nxt is None:
                break
            nti, ei = nxt
            kn, vn = tri_corners[nti][(ei + 2) % 3]
            # PowerVR2 groups strips into 6-triangle Region Array entries.
            # Break the strip when a sharp bend bloats the 6-tri tile AABB.
            if not preserve_order and 2 <= group_count < 6:
                cand_foot = _axial_footprint(group_pts + [vn])
                split_foot = group_foot + tri_boxes[nti]
                if split_foot > 1e-6 and cand_foot > 1.85 * split_foot:
                    break
            taken.add(nti)
            skeys.append(kn)
            svals.append(vn)
            if group_count == 6:
                group_pts = [svals[-3], svals[-2], vn]
                group_count = 1
                group_foot = tri_boxes[nti]
            else:
                group_pts.append(vn)
                group_count += 1
                group_foot = _axial_footprint(group_pts)
            odd = not odd
        return svals, taken

    if preserve_order:
        order = list(range(len(tris)))
    else:
        # Seed boundary/low-degree triangles first and pick longest strip rotation.
        degrees = []
        for ti, t in enumerate(tris):
            tc = tri_corners[ti]
            deg = sum(
                any(n != ti for n, _ in edges.get((tc[(r + 1) % 3][0], tc[r][0]), ()))
                for r in range(3)
            )
            degrees.append((deg, ti))
        degrees.sort()
        order = [ti for _, ti in degrees]

    strips = []
    for start in order:
        if used[start]:
            continue
        best_vals, best_taken = max(
            (trial_grow(start, r) for r in range(3)),
            key=lambda item: len(item[0])
        )
        for ti in best_taken:
            used[ti] = True
        strips.append(best_vals)
    return strips


def dominant_axis(tri) -> int:
    a, b, c = tri
    e1x, e1y, e1z = b[0] - a[0], b[1] - a[1], b[2] - a[2]
    e2x, e2y, e2z = c[0] - a[0], c[1] - a[1], c[2] - a[2]
    nx = e1y * e2z - e1z * e2y
    ny = e1z * e2x - e1x * e2z
    nz = e1x * e2y - e1y * e2x
    ax, ay, az = abs(nx), abs(ny), abs(nz)
    if ax >= ay and ax >= az:
        return 0 if nx >= 0.0 else 1
    if ay >= az:
        return 2 if ny >= 0.0 else 3
    return 4 if nz >= 0.0 else 5


def _same_path(a: Path, b: Path) -> bool:
    return (a.resolve() == b.resolve() or
            (a.exists() and b.exists() and a.samefile(b)))


def check_paths(inputs, outputs):
    """Reject output paths aliasing any input or another output."""
    out_list = list(outputs)
    in_list = list(inputs)
    for i, out in enumerate(out_list):
        for other in out_list[:i]:
            if _same_path(out, other):
                raise ValueError('choose distinct input, output and index paths')
        for inp in in_list:
            if _same_path(out, inp):
                raise ValueError('choose distinct input, output and index paths')


def replace_files(files):
    """Replace each path in files with a new file holding its data. A failed
    write leaves every path as it was. List the main output last, so that Make
    and Ninja find it no older than the rest."""
    with ExitStack() as folders:
        written = []
        for path, data in files.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            # Take only a folder from tempfile. The files it makes have mode
            # 0600, and a rename would keep that.
            folder = tempfile.TemporaryDirectory(dir=path.parent, prefix=f'.{path.name}.')
            new = Path(folders.enter_context(folder), path.name)
            new.write_bytes(data)
            written.append((new, path))
        for new, path in written:
            new.replace(path)


def _emit_cell_blocks(tris, mid, mat_info, all_blocks, cell_bounds_ci, cell_list_refs):
    textured = mat_info['textured']
    double_sided = mat_info['double_sided']
    wlist = mat_info['list']
    preserve_order = (wlist == WLIST_TRANS)

    # Group similar face directions to narrow the normal cone.
    # Pool the smaller groups to avoid many short draws.
    if not preserve_order and not double_sided and len(tris) >= 36:
        groups = defaultdict(list)
        for t in tris:
            groups[dominant_axis(t)].append(t)
        buckets, small = [], []
        for g in groups.values():
            if len(g) >= 24:
                buckets.append(g)
            else:
                small.extend(g)
        if small:
            buckets.append(small)
    else:
        buckets = [tris]

    for bucket in buckets:
        cur_tris, cur_map, cur_pos = [], {}, []

        def flush():
            if not cur_tris:
                return
            xs = [p[0] for p in cur_pos]
            ys = [p[1] for p in cur_pos]
            zs = [p[2] for p in cur_pos]
            low = (min(xs), min(ys), min(zs))
            high = (max(xs), max(ys), max(zs))
            if cell_bounds_ci is not None:
                for k in range(3):
                    cell_bounds_ci[0][k] = min(cell_bounds_ci[0][k], low[k])
                    cell_bounds_ci[1][k] = max(cell_bounds_ci[1][k], high[k])
            axis, tan_sq, r_over_cos, has_cone = compute_normal_cone(
                cur_tris, low, high, double_sided
            )
            strips = stripify(cur_tris, cur_map, preserve_order=preserve_order)
            use_uv16 = (
                all(uv16_close(v[3], v[4]) for st in strips for v in st)
                if textured else True
            )
            flags = WFLAG_TEXTURED if textured else WFLAG_PLAIN
            if use_uv16:
                flags |= WFLAG_UV16
            if double_sided:
                flags |= WFLAG_DOUBLE_SIDED
            if mat_info['receives_shadows']:
                flags |= WFLAG_RECEIVE_SHADOW
            if not mat_info['fog']:
                flags |= WFLAG_NO_FOG
            if has_cone:
                flags |= WFLAG_HAS_CONE
            # Keep positions in strip order, so a block that repeats none is linear.
            positions = {}
            corners = []
            for st in strips:
                for i, v in enumerate(st):
                    pidx = positions.setdefault(v[:3], len(positions))
                    corners.append((pidx << CORNER_POS_SHIFT,
                                    CORNER_EOL if i == len(st) - 1 else 0,
                                    v[3], v[4], v[5]))
            # The renderer's assembly takes only these two corner forms.
            corner_mode = CORNER_INDEXED if use_uv16 else CORNER_UV32
            if len(positions) == len(corners):
                corner_mode |= BLOCK_LINEAR
            if not has_cone:
                corner_mode |= BLOCK_EXTENTS
            # The renderer takes occluders only from two-sided opaque surfaces.
            if wlist != WLIST_OPAQUE or not double_sided:
                corner_mode |= BLOCK_NO_WALL | BLOCK_NO_GROUND
            bi = len(all_blocks)
            all_blocks.append({
                'low': low, 'high': high, 'positions': list(positions),
                'corners': corners, 'mat_id': mid, 'flags': flags,
                'corner_mode': corner_mode, 'list': wlist,
                'axis': axis, 'tan_sq': tan_sq, 'r_over_cos': r_over_cos,
            })
            cell_list_refs[wlist].append(bi)

        for tri in bucket:
            needed = []
            for v in tri:
                pk = v[:3]
                if pk not in cur_map and pk not in needed:
                    needed.append(pk)
            if len(cur_pos) + len(needed) > MAX_POS or len(cur_tris) >= 256:
                flush()
                cur_tris, cur_map, cur_pos = [], {}, []
            for v in tri:
                pk = v[:3]
                if pk not in cur_map:
                    cur_map[pk] = len(cur_pos)
                    cur_pos.append((v[0], v[1], v[2]))
            cur_tris.append(tri)
        flush()


def make_rules(output: Path, inputs) -> bytes:
    """Return output's rule for Make. Each input also gets an empty rule, so
    that make bakes again when one is gone instead of stopping."""
    def esc(p: Path) -> str:
        # Make halves the backslashes before a space, a # or the end of a name.
        name = re.sub(r'(\\+)(?=[ #]|$)', r'\1\1', p.as_posix())
        return re.sub(r'([ #])', r'\\\1', name).replace('$', '$$')
    names = list(dict.fromkeys(map(esc, inputs)))
    rules = [f'{esc(output)}: {" ".join(names)}', *(f'{name}:' for name in names)]
    return ('\n'.join(rules) + '\n').encode('utf-8')


def compile_world(source_path: Path, out_path: Path, sun_dir, intensity: float,
                  ambient: float, cell_size: float, double_sided: bool,
                  report: bool, index_path: Path | None = None,
                  simplify: bool = True, max_diagonal: float = 0.0,
                  build_lod: bool = False, depfile: Path | None = None,
                  fog: bool = False, receive_shadows: bool = False):
    outputs = [out_path] + ([index_path] if index_path else []) + ([depfile] if depfile else [])
    check_paths([source_path], outputs)
    if not math.isfinite(cell_size) or cell_size <= 0:
        raise ValueError('cell size must be positive and finite')
    if not math.isfinite(max_diagonal) or max_diagonal < 0:
        raise ValueError('diagonal threshold must be non-negative and finite')
    if len(sun_dir) != 3 or not all(map(math.isfinite, (*sun_dir, intensity, ambient))):
        raise ValueError('supply three finite sun coordinates and finite lighting values')
    sun_scale = max(abs(c) for c in sun_dir)
    if not sun_scale:
        raise ValueError('sun direction cannot be zero')

    sx_u, sy_u, sz_u = (c / sun_scale for c in sun_dir)
    slen = math.hypot(sx_u, sy_u, sz_u)
    lx, ly, lz = (-sx_u / slen, -sy_u / slen, -sz_u / slen)

    ext_inputs = []
    suffix = source_path.suffix.lower()
    if suffix in ('.gltf', '.glb'):
        mat_infos, lit_by_mat, ext_inputs = load_gltf_lit(
            source_path, lx, ly, lz, intensity, ambient, double_sided
        )
        check_paths([source_path, *ext_inputs], outputs)
    else:
        positions, texcoords, normals, mat_infos, tris_by_mat = parse_obj(source_path)
        lit_by_mat = defaultdict(list)
        for mid, tris in tris_by_mat.items():
            mat_infos[mid]['double_sided'] = double_sided
            for v0, v1, v2 in tris:
                p0, p1, p2 = positions[v0[0]], positions[v1[0]], positions[v2[0]]
                e1x, e1y, e1z = p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2]
                e2x, e2y, e2z = p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2]
                fnx = e1y * e2z - e1z * e2y
                fny = e1z * e2x - e1x * e2z
                fnz = e1x * e2y - e1y * e2x
                flen = math.sqrt(fnx * fnx + fny * fny + fnz * fnz)
                if flen < 1e-7:
                    continue
                fn = (fnx / flen, fny / flen, fnz / flen)

                out_v = []
                for vi, ti, ni in (v0, v1, v2):
                    p = positions[vi]
                    if ti is not None:
                        u, v = texcoords[ti]
                        mat_infos[mid]['textured'] = True
                    else:
                        u, v = 0.0, 0.0
                    n = normals[ni] if ni is not None else fn
                    out_v.append(_light_vertex(p, n, u, v, 0xFFFFFFFF,
                                               lx, ly, lz, ambient, intensity, False))
                lit_by_mat[mid].append(tuple(out_v))

    for info in mat_infos:
        info['fog'] = fog
        # shine_material refuses shadows on cutouts too.
        info['receives_shadows'] = receive_shadows and info['list'] != WLIST_PUNCH

    input_tri_count = sum(len(t) for t in lit_by_mat.values())
    if not input_tri_count:
        raise ValueError('no non-degenerate faces')

    if simplify:
        grouped_by_mat = simplify_coplanar_walls(lit_by_mat, mat_infos)
    else:
        grouped_by_mat = {
            mid: [([t], False) for t in tris] for mid, tris in lit_by_mat.items()
        }

    # Optional diagonal ribbon subdivision and spatial cell assignment.
    cell_mat_tris = defaultdict(list)
    output_tri_count = 0
    for mid, groups in grouped_by_mat.items():
        for g_tris, was_simplified in groups:
            if max_diagonal > 0.0:
                g_tris = subdivide_diagonal_tris(g_tris, max_diagonal)
            output_tri_count += len(g_tris)

            # Keep a compact simplified planar polygon together in its mean cell
            # unless it exceeds 1.5x cell_size across XZ.
            if was_simplified and len(g_tris) <= 8:
                xs = [v[0] for t in g_tris for v in t]
                zs = [v[2] for t in g_tris for v in t]
                if (max(xs) - min(xs) <= 1.5 * cell_size and
                        max(zs) - min(zs) <= 1.5 * cell_size):
                    mx = sum(xs) / len(xs)
                    mz = sum(zs) / len(zs)
                    cid = (int(math.floor(mx / cell_size)),
                           int(math.floor(mz / cell_size)))
                    cell_mat_tris[(cid, mid)].extend(g_tris)
                    continue

            for t in g_tris:
                cx = (t[0][0] + t[1][0] + t[2][0]) / 3.0
                cz = (t[0][2] + t[1][2] + t[2][2]) / 3.0
                cid = (int(math.floor(cx / cell_size)),
                       int(math.floor(cz / cell_size)))
                cell_mat_tris[(cid, mid)].append(t)

    if not cell_mat_tris:
        raise ValueError('no non-degenerate faces')

    all_blocks = []
    cell_keys = sorted({k[0] for k in cell_mat_tris})
    cell_index = {ck: i for i, ck in enumerate(cell_keys)}
    cell_refs = [([], [], []) for _ in cell_keys]
    cell_bounds = [[[math.inf] * 3, [-math.inf] * 3] for _ in cell_keys]
    cell_tris_by_mid = [defaultdict(list) for _ in cell_keys] if build_lod else None

    for (ck, mid), tris in sorted(cell_mat_tris.items()):
        ci = cell_index[ck]
        if cell_tris_by_mid is not None:
            cell_tris_by_mid[ci][mid].extend(tris)
        _emit_cell_blocks(tris, mid, mat_infos[mid], all_blocks,
                          cell_bounds[ci], cell_refs[ci])

    cells = [(refs, 0, 0) for refs in cell_refs]

    # Optional coarse LOD substitute cells via boundary-locked vertex clustering.
    lod_cells_built = 0
    if build_lod:
        for ci, mid_map in enumerate(cell_tris_by_mid):
            total_cell_tris = sum(len(ts) for ts in mid_map.values())
            if total_cell_tris < 8:
                continue
            c_lo, c_hi = cell_bounds[ci]
            c_span = max(c_hi[0] - c_lo[0], c_hi[1] - c_lo[1], c_hi[2] - c_lo[2])
            cluster_step = max(1e-3, min(cell_size, c_span) / 6.0)

            # Neighboring cells can switch detail independently. Cancel
            # matching edges and pin the remaining boundary and material seams.
            pos_mids = defaultdict(set)
            locked_pos = set()
            for mid, ts in mid_map.items():
                edge_balance = defaultdict(int)
                for t in ts:
                    for k in range(3):
                        pa, pb = t[k][:3], t[(k + 1) % 3][:3]
                        pos_mids[pa].add(mid)
                        if edge_balance[(pb, pa)] > 0:
                            edge_balance[(pb, pa)] -= 1
                        else:
                            edge_balance[(pa, pb)] += 1
                for (pa, pb), cnt in edge_balance.items():
                    if cnt > 0:
                        locked_pos.add(pa)
                        locked_pos.add(pb)
            for p, ms in pos_mids.items():
                if len(ms) > 1:
                    locked_pos.add(p)

            cluster_pts = defaultdict(list)
            for mid, ts in mid_map.items():
                for t in ts:
                    for v in t:
                        p = v[:3]
                        if p not in locked_pos:
                            gk = (mid,
                                  int(math.floor(p[0] / cluster_step)),
                                  int(math.floor(p[1] / cluster_step)),
                                  int(math.floor(p[2] / cluster_step)))
                            cluster_pts[gk].append(v)

            cluster_rep = {}
            for gk, vs in cluster_pts.items():
                inv_n = 1.0 / len(vs)
                mx = struct.unpack('<f', struct.pack('<f', sum(v[0] for v in vs) * inv_n))[0]
                my = struct.unpack('<f', struct.pack('<f', sum(v[1] for v in vs) * inv_n))[0]
                mz = struct.unpack('<f', struct.pack('<f', sum(v[2] for v in vs) * inv_n))[0]
                ma = int(round(sum((v[5] >> 24) & 255 for v in vs) * inv_n)) & 255
                mr = int(round(sum((v[5] >> 16) & 255 for v in vs) * inv_n)) & 255
                mg = int(round(sum((v[5] >> 8) & 255 for v in vs) * inv_n)) & 255
                mb = int(round(sum(v[5] & 255 for v in vs) * inv_n)) & 255
                cluster_rep[gk] = (mx, my, mz, (ma << 24) | (mr << 16) | (mg << 8) | mb)

            coarse_by_mid = defaultdict(list)
            kept = 0
            for mid, ts in mid_map.items():
                for t in ts:
                    orig_n, orig_area = _tri_normal_area(t)
                    mapped = []
                    for v in t:
                        p = v[:3]
                        if p in locked_pos:
                            mapped.append(v)
                        else:
                            gk = (mid,
                                  int(math.floor(p[0] / cluster_step)),
                                  int(math.floor(p[1] / cluster_step)),
                                  int(math.floor(p[2] / cluster_step)))
                            rep = cluster_rep[gk]
                            # Keep each corner's UVs across texture seams,
                            # even when its position and color now match the cluster.
                            mapped.append((rep[0], rep[1], rep[2], v[3], v[4], rep[3]))
                    p0, p1, p2 = mapped[0][:3], mapped[1][:3], mapped[2][:3]
                    if p0 == p1 or p1 == p2 or p2 == p0:
                        continue
                    new_n, new_area = _tri_normal_area(mapped)
                    if new_area <= 1e-7:
                        continue
                    if orig_area > 0.0 and (orig_n[0] * new_n[0] +
                                            orig_n[1] * new_n[1] +
                                            orig_n[2] * new_n[2]) <= 0.0:
                        continue
                    coarse_by_mid[mid].append(tuple(mapped))
                    kept += 1

            # Store an extra cell only if it saves at least 15% of the triangles.
            if not (0 < kept <= int(0.85 * total_cell_tris)):
                continue
            coarse_refs = ([], [], [])
            for mid, ctris in sorted(coarse_by_mid.items()):
                _emit_cell_blocks(ctris, mid, mat_infos[mid], all_blocks,
                                  None, coarse_refs)
            coarse_cid = len(cells)
            cells.append((coarse_refs, STAGE_LOD_VARIANT, ci))
            fine_refs, fine_var, _ = cells[ci]
            cells[ci] = (fine_refs, fine_var, STAGE_LOD_TAG | coarse_cid)
            lod_cells_built += 1

    materials = []
    by_format = {}
    pcw_lists = {
        WLIST_OPAQUE: PCW_LIST_OPAQUE,
        WLIST_PUNCH:  PCW_LIST_PUNCH,
        WLIST_TRANS:  PCW_LIST_TRANS,
    }
    for block in all_blocks:
        mid = block['mat_id']
        info = mat_infos[mid]
        tex = info['textured']
        if tex and mid >= WORLD_NO_TEX:
            raise ValueError(f'textured material slot {mid} exceeds 16-bit texture slot limit')
        wlist = block['list']
        dbl = info['double_sided']
        short = tex and (block['flags'] & WFLAG_UV16) != 0
        key = (mid, short, wlist, dbl)
        if key not in by_format:
            pcw = (PCW_POLY | pcw_lists[wlist] | PCW_GROUP_STRIP_6 |
                   PCW_GOURAUD | (PCW_TEXTURE if tex else 0) |
                   (PCW_SHADOW if info['receives_shadows'] else 0))
            isp = (ISP_DEPTH_GE |
                   (ISP_CULL_SMALL if dbl else ISP_CULL_CW) |
                   ISP_GOURAUD | (ISP_TEXTURE if tex else 0))
            blend_tsp = TSP_OP_BLEND if wlist == WLIST_OPAQUE else TSP_ALPHA_BLEND
            shade_tsp = TSP_MODULATE if wlist == WLIST_OPAQUE else TSP_MODULATE_ALPHA
            tsp = (blend_tsp | (0 if info['fog'] else TSP_NO_FOG) |
                   (TSP_BILINEAR | shade_tsp if tex else 0))
            by_format[key] = len(materials)
            materials.append((pcw | (PCW_UV16 if short else 0),
                              isp | (ISP_UV16 if short else 0),
                              tsp, 0, 0 if tex else WORLD_NO_TEX,
                              mid if tex else WORLD_NO_TEX,
                              0, wlist, block['flags'] & ~WFLAG_HAS_CONE))
        block['mat_id'] = by_format[key]

    max_stage_cells = 32768
    if len(cells) > max_stage_cells:
        raise ValueError(
            f'stage has {len(cells)} cells ({lod_cells_built} LOD); '
            f'ShineStage supports at most {max_stage_cells}'
        )

    blob = encode(all_blocks, materials, cells, pack_uv16)
    files = {}
    mat_names = [m['name'] for m in mat_infos]
    if index_path is not None:
        index = dict(materials=mat_names, header_count=len(materials),
                     stamp_count=len(all_blocks), cell_size=cell_size,
                     lod_cells=lod_cells_built,
                     cells=[dict(grid=key, low=lo, high=hi)
                            for key, (lo, hi) in zip(cell_keys, cell_bounds)])
        files[index_path] = (json.dumps(index, indent=2) + '\n').encode('utf-8')
    if depfile is not None:
        files[depfile] = make_rules(out_path, [source_path, *ext_inputs])
    files[out_path] = blob
    replace_files(files)
    total_size = len(blob)

    if report:
        cones = sum(1 for b in all_blocks if b['flags'] & WFLAG_HAS_CONE)
        total_pos = sum(len(b['positions']) for b in all_blocks)
        total_cor = sum(len(b['corners']) for b in all_blocks)
        ta_bytes = 32 * (len(all_blocks) + total_cor)
        print(f'SHNW emitted: {out_path} ({total_size:,} bytes)')
        print(f'  triangles={input_tri_count:,}->{output_tri_count:,} '
              f'blocks={len(all_blocks)} (cones={cones}) materials={len(materials)} '
              f'cells={len(cell_keys)} (+{lod_cells_built} lod) '
              f'positions={total_pos:,} corners={total_cor:,} ta_input={ta_bytes:,} B')
        cutouts = sorted({mat_infos[mid]['name'] for _, mid in cell_mat_tris
                          if mat_infos[mid]['list'] == WLIST_PUNCH})
        if receive_shadows and cutouts:
            print(f'  cutouts without shadows: {", ".join(cutouts)}')


def add_options(parser):
    group = parser.add_argument_group('Stage / world compiler')
    group.add_argument('--sun', help='direction x,y,z (default -1,-0.71,-1)')
    group.add_argument('--intensity', type=float)
    group.add_argument('--ambient', type=float)
    group.add_argument('--cell-size', type=float, help='XZ grid spacing (default 128)')
    group.add_argument('--double-sided', action='store_true')
    group.add_argument('--no-simplify', action='store_true',
                       help='disable coplanar planar-UV wall collapse')
    group.add_argument('--subdivide-diagonals', type=float, metavar='SPAN',
                       help='split thin diagonal triangles spanning > SPAN on two axes')
    group.add_argument('--lod', action='store_true',
                       help='bake coarse LOD substitute cells for distant stage views')
    group.add_argument('--fog', action='store_true',
                       help='apply the PowerVR fog table to every surface')
    group.add_argument('--receive-shadows', action='store_true',
                       help='let shadow volumes darken opaque and blended surfaces, never '
                            'cutouts; shine_draw_shadow alone darkens only opaque ones')
    group.add_argument('--index', type=Path,
                       help='write cell bounds and texture slot names as JSON')


def bake(args, source, output):
    sun = tuple(map(float, args.sun.split(','))) if args.sun is not None else (-1, -0.71, -1)
    compile_world(source, output, sun,
                  0.95 if args.intensity is None else args.intensity,
                  0.47 if args.ambient is None else args.ambient,
                  128 if args.cell_size is None else args.cell_size,
                  args.double_sided, args.report, args.index,
                  simplify=not getattr(args, 'no_simplify', False),
                  max_diagonal=0.0 if getattr(args, 'subdivide_diagonals', None) is None
                               else args.subdivide_diagonals,
                  build_lod=getattr(args, 'lod', False),
                  depfile=getattr(args, 'depfile', None),
                  fog=args.fog, receive_shadows=args.receive_shadows)


def main():
    parser = argparse.ArgumentParser(description='Compile an OBJ or glTF static stage to Shine SHNW.')
    parser.add_argument('input', type=Path)
    parser.add_argument('-o', '--output', type=Path, required=True)
    parser.add_argument('--report', action='store_true')
    add_options(parser)
    args = parser.parse_args()
    try:
        bake(args, args.input, args.output)
    except (OSError, ValueError, OverflowError, struct.error) as error:
        parser.exit(1, f'{args.input}: {error}\n')


if __name__ == '__main__':
    main()
