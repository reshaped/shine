"""Round-trip generated art through the baker and the public C runtime."""
from __future__ import annotations

import argparse
import base64
import importlib.util
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
from urllib.parse import quote

ROOT = Path(__file__).resolve().parents[1]
BAKER = ROOT / 'tools/shine-bake'


def shared_streams():
    sys.path.insert(0, str(ROOT / 'tools'))
    import shnw
    points = [(0, 0, 2), (1, 0, 2), (0, 1, 2)]

    def block(x, color):
        return dict(mat_id=0, list=0, low=(0, 0, 2), high=(1, 1, 2),
                    axis=(0, 0, 0), tan_sq=0, r_over_cos=0,
                    flags=shnw.WFLAG_UV16 | shnw.WFLAG_TEXTURED,
                    positions=[(x, 0, 2), *points[1:]],
                    corner_mode=shnw.CORNER_INDEXED,
                    corners=[(i << 4, shnw.CORNER_EOL if i == 2 else 0, 0, 0, color)
                             for i in range(3)])

    blocks = [block(0, 1), block(0, 2), block(-0.0, 1), block(0, 1)]
    data = shnw.encode(blocks, [(0,) * 9], [(([0, 1, 2, 3], [], []), 0, 0)],
                       lambda u, v: 0)
    start = shnw.HEADER.unpack_from(data)[8]
    runs = [shnw.BLOCK.unpack_from(data, start + i*shnw.BLOCK.size)[11:13]
            for i in range(4)]
    (pos, corners), (same, palette), (zero, shared), duplicate = runs
    assert (pos, corners) == duplicate and same == pos and shared == corners
    assert palette != corners and zero != pos
    assert struct.unpack_from('<I', data, zero)[0] == 0x80000000
    assert struct.unpack_from('<I', data, palette + 28)[0] == 2
    for size, flag, code in [(3, 0, shnw.BLOCK_WHOLE_FAR),
                             (3, shnw.BLOCK_NO_GROUND, shnw.BLOCK_WHOLE),
                             (96, 0, shnw.BLOCK_WHOLE), (99, 0, 0)]:
        b = block(0, 1)
        b['corner_mode'] |= shnw.BLOCK_EXTENTS | shnw.BLOCK_NO_WALL | flag
        b['corners'] *= size // 3
        packed = shnw.encode([b], [(0,) * 9], [(([0], [], []), 0, 0)], lambda u, v: 0)
        mode = shnw.BLOCK.unpack_from(packed, shnw.HEADER.size)[-1]
        assert mode == b['corner_mode'] | code



def bake(source, *options, fail=False):
    result = subprocess.run([sys.executable, BAKER, source, *options],
                            capture_output=True, text=True)
    if fail:
        assert result.returncode and 'Traceback' not in result.stderr, result.stderr
    elif result.returncode:
        raise RuntimeError(result.stderr)
    return result.stdout


def obj(root, world):
    source = root / 'triangle.obj'
    plain = root / 'triangle.shnw'
    source.write_text('v 0 0 2\nv 0 1 2\nv 1 0 2\nf 1 2 3\n')
    original = source.read_bytes()
    bake(source, '-o', source, fail=True)
    alias = root / 'alias.obj'
    os.link(source, alias)
    bake(source, '--index', alias, fail=True)
    assert source.read_bytes() == original
    bake(source, '--cell-size', '0', fail=True)
    bake(source, '--sun', '1,2', fail=True)
    bake(source, '--index', plain, fail=True)
    for options in (['--fog', '--receive-shadows'], []):
        bake(source, *options)
        subprocess.run([world, plain], check=True)

    index = root / 'index.json'
    # The first two points are closer than the old 0.001 position grid.
    vertices = 'v 0 0 2\nv 0 0.0004 2\nv 1 0 2\nvt 0.50390625 1\n'
    source.write_text(vertices + 'usemtl ice\nf -3/1 -2/1 -1/1 # relative\n')
    bake(source, '--index', index, '--double-sided', '--report')
    info = json.loads(index.read_text())
    assert info['header_count'] == info['stamp_count'] == 1
    assert info['materials'] == ['ice'] and info['cells'][0]['grid'] == [0, 0]
    data = plain.read_bytes()
    block, material = struct.unpack_from('<II', data, 32)
    assert struct.unpack_from('<H', data, block + 24)[0] == 3
    assert struct.unpack_from('<H', data, material + 18)[0] == 0
    assert struct.unpack_from('<I', data, material)[0] & 9 == 9
    subprocess.run([world, plain], check=True)
    for face in ('0 2 3', '-4 2 3', '1 2 4', '1/2 2 3', '1//1 2 3', '1 1 1'):
        source.write_text(vertices + f'f {face}\n')
        bake(source, fail=True)
        assert plain.read_bytes() == data

    court = root / 'courtyard.shnw'
    bake(ROOT / 'examples/courtyard.obj', '-o', court, '--index', index, '--double-sided')
    info = json.loads(index.read_text())
    assert info['header_count'] == 1 and info['stamp_count'] == len(info['cells']) == 2

    # An 8x8 planar wall (81 vertices, 128 triangles) must collapse to 4 corners.
    # One header plus 4 corners totals 160 B of TA input.
    wall_obj = root / 'wall8x8.obj'
    lines = []
    for iy in range(9):
        for ix in range(9):
            lines.append(f'v {ix + 1.0} {iy + 1.0} 10.0')
            lines.append(f'vt {ix / 8.0} {iy / 8.0}')
    lines.append('usemtl brick')
    for iy in range(8):
        for ix in range(8):
            a = iy * 9 + ix + 1
            b = a + 1
            c = a + 10
            d = a + 9
            lines.append(f'f {a}/{a} {b}/{b} {c}/{c}')
            lines.append(f'f {a}/{a} {c}/{c} {d}/{d}')
    wall_obj.write_text('\n'.join(lines) + '\n')

    unsimp = root / 'wall_unsimp.shnw'
    bake(wall_obj, '-o', unsimp, '--no-simplify')
    ub = unsimp.read_bytes()
    ub_off = struct.unpack_from('<I', ub, 32)[0]
    assert struct.unpack_from('<H', ub, ub_off + 24)[0] == 81

    simp = root / 'wall_simp.shnw'
    bake(wall_obj, '-o', simp, '--report')
    sb = simp.read_bytes()
    sb_blk, _, sb_cnt = struct.unpack_from('<III', sb, 16)
    sb_off = struct.unpack_from('<I', sb, 32)[0]
    pos_cnt, cor_cnt = struct.unpack_from('<HH', sb, sb_off + 24)
    assert sb_blk == 1 and sb_cnt == 1 and pos_cnt == 4 and cor_cnt == 4
    assert 32 * (sb_blk + cor_cnt) == 160

    # Diagonal railing subdivision test (--subdivide-diagonals)
    rail_obj = root / 'rail.obj'
    rail_obj.write_text(
        'v 0 0 10\nv 100 100 10\nv 100 101 10\nv 0 1 10\n'
        'f 1 2 3\nf 1 3 4\n'
    )
    rail_shnw = root / 'rail.shnw'
    bake(rail_obj, '-o', rail_shnw, '--subdivide-diagonals', '30')
    rb = rail_shnw.read_bytes()
    rb_off = struct.unpack_from('<I', rb, 32)[0]
    assert struct.unpack_from('<H', rb, rb_off + 26)[0] > 4

    # A 24-gon coplanar fan (> 21 boundary corners) must simplify cleanly.
    poly_lines = ['v 50 50 10']
    n_sides = 24
    import math
    for i in range(n_sides):
        ang = 2.0 * math.pi * i / n_sides
        ang2 = 2.0 * math.pi * (i + 1) / n_sides
        x1 = struct.unpack('<f', struct.pack('<f', 50.0 + 10.0 * math.cos(ang)))[0]
        y1 = struct.unpack('<f', struct.pack('<f', 50.0 + 10.0 * math.sin(ang)))[0]
        x2 = struct.unpack('<f', struct.pack('<f', 50.0 + 10.0 * math.cos(ang2)))[0]
        y2 = struct.unpack('<f', struct.pack('<f', 50.0 + 10.0 * math.sin(ang2)))[0]
        poly_lines.append(f'v {x1!r} {y1!r} 10.0')
        poly_lines.append(f'v {0.5 * (x1 + x2)!r} {0.5 * (y1 + y2)!r} 10.0')
    for i in range(2 * n_sides):
        a = 2 + i
        b = 2 + (i + 1) % (2 * n_sides)
        poly_lines.append(f'f 1 {a} {b}')
    poly_obj = root / 'poly24.obj'
    poly_obj.write_text('\n'.join(poly_lines) + '\n')
    poly_shnw = root / 'poly24.shnw'
    bake(poly_obj, '-o', poly_shnw)
    pb = poly_shnw.read_bytes()
    pb_off = struct.unpack_from('<I', pb, 32)[0]
    # 48 fan triangles and their center collapse to 24 boundary positions.
    assert struct.unpack_from('<H', pb, pb_off + 24)[0] == n_sides

    # Coarse LOD cell: boundary-locked clustering decimates the floor without deleting it.
    lod_lines = ['v 0 0 20\nv 60 0 20\nv 60 60 20\nv 0 60 20\nf 1 2 3\nf 1 3 4']
    base_v = 5
    grid_n = 16
    for iz in range(grid_n + 1):
        for ix in range(grid_n + 1):
            y_val = 0.5 * math.sin(ix * 0.7) * math.cos(iz * 0.6)
            lod_lines.append(f'v {ix * 2.0:.4f} {y_val:.4f} {iz * 2.0:.4f}')
    for iz in range(grid_n):
        for ix in range(grid_n):
            a = base_v + iz * (grid_n + 1) + ix
            b = a + 1
            c = a + (grid_n + 2)
            d = a + (grid_n + 1)
            lod_lines.append(f'f {a} {d} {c}')
            lod_lines.append(f'f {a} {c} {b}')
    lod_obj = root / 'lod_floor.obj'
    lod_obj.write_text('\n'.join(lod_lines) + '\n')
    lod_idx = root / 'lod_index.json'
    bake(lod_obj, '-o', root / 'lod_floor.shnw', '--lod', '--index', lod_idx)
    lod_meta = json.loads(lod_idx.read_text())
    assert lod_meta['lod_cells'] == 1
    lb = (root / 'lod_floor.shnw').read_bytes()
    lb_blk_cnt, _, lb_cell_cnt = struct.unpack_from('<III', lb, 16)
    assert lb_cell_cnt == 2 and lb_blk_cnt >= 2

    # Concave U-shaped OBJ face must ear-clip without filling the notch.
    u_obj = root / 'u_notch.obj'
    u_obj.write_text(
        'v 0 0 10\nv 10 0 10\nv 10 10 10\nv 7 10 10\n'
        'v 7 4 10\nv 3 4 10\nv 3 10 10\nv 0 10 10\n'
        'f 1 2 3 4 5 6 7 8\n'
    )
    u_shnw = root / 'u_notch.shnw'
    bake(u_obj, '-o', u_shnw, '--no-simplify')
    ub = u_shnw.read_bytes()
    ub_off = struct.unpack_from('<I', ub, 32)[0]
    u_pos_cnt = struct.unpack_from('<H', ub, ub_off + 24)[0]
    u_pos_off = struct.unpack_from('<I', ub, ub_off + 32)[0]
    u_cor_off = struct.unpack_from('<I', ub, ub_off + 36)[0]
    u_cor_cnt = struct.unpack_from('<H', ub, ub_off + 26)[0]
    pts = [struct.unpack_from('<3f', ub, u_pos_off + 12 * i) for i in range(u_pos_cnt)]
    strip = []
    area_sum = 0.0
    for i in range(u_cor_cnt):
        pf = struct.unpack_from('<H', ub, u_cor_off + 8 * i)[0]
        strip.append((pf & 0x0ff0) >> 4)
        if pf & 0x1000:
            for k in range(len(strip) - 2):
                a, b, c = (pts[strip[k]], pts[strip[k + 1]], pts[strip[k + 2]])
                area_sum += 0.5 * abs((b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0]))
            strip = []
    # U-shape area is 10x10 - 4x6 = 76 (fan triangulation across notch gives > 76).
    assert abs(area_sum - 76.0) < 1e-3

    # Bow-tie quad must be rejected instead of fan-triangulated.
    bow_obj = root / 'bowtie.obj'
    bow_obj.write_text('v 0 0 10\nv 10 10 10\nv 10 0 10\nv 0 10 10\nf 1 2 3 4\n')
    bake(bow_obj, '-o', root / 'bowtie.shnw', fail=True)

    # Diagonal subdivision with tiny span on large coords must terminate (float32 midpoint).
    tiny_obj = root / 'tiny_diag.obj'
    tiny_obj.write_text('v 1e7 1e7 10\nv 1e7 10000001 10\nv 10000001 10000001 10\nf 1 2 3\n')
    bake(tiny_obj, '-o', root / 'tiny_diag.shnw', '--subdivide-diagonals', '0.001')

    return plain, court


def surfaces(root):
    """Bake opaque, cutout and blended grids with a coarse cell. The fog and
    shadow options must set their own bits and change nothing else."""
    import shnw
    import world
    n = 16
    points = b''.join(struct.pack('<5f', x, 0, z, x, z)
                      for z in range(n + 1) for x in range(n + 1))
    corners = [z * (n + 1) + x + corner for z in range(n) for x in range(n)
               for corner in (0, n + 1, n + 2, 0, n + 2, 1)]
    indices = struct.pack(f'<{len(corners)}H', *corners)
    uri = 'data:application/octet-stream;base64,' + base64.b64encode(points + indices).decode()
    document = dict(
        asset={'version': '2.0'}, scene=0, scenes=[dict(nodes=[0, 1, 2])],
        nodes=[dict(mesh=i, translation=[0, i, 0]) for i in range(3)],
        meshes=[dict(primitives=[dict(attributes={'POSITION': 0, 'TEXCOORD_0': 1},
                                      indices=2, material=i)]) for i in range(3)],
        materials=[dict(name=name, alphaMode=mode,
                        pbrMetallicRoughness=dict(baseColorTexture=dict(index=0)))
                   for name, mode in (('ground', 'OPAQUE'), ('fence', 'MASK'), ('glass', 'BLEND'))],
        textures=[{}],
        buffers=[dict(byteLength=len(points + indices), uri=uri)],
        bufferViews=[dict(buffer=0, byteLength=len(points), byteStride=20),
                     dict(buffer=0, byteOffset=len(points), byteLength=len(indices))],
        accessors=[dict(bufferView=0, componentType=5126, count=(n + 1) ** 2, type='VEC3',
                        min=[0, 0, 0], max=[n, 0, n]),
                   dict(bufferView=0, byteOffset=12, componentType=5126, count=(n + 1) ** 2,
                        type='VEC2'),
                   dict(bufferView=1, componentType=5123, count=len(corners), type='SCALAR')])
    source, stage = root / 'surfaces.gltf', root / 'surfaces.shnw'
    source.write_text(json.dumps(document))

    cleared = set()
    for fog, shadows in ((False, False), (True, False), (False, True), (True, True)):
        options = ['--fog'] * fog + ['--receive-shadows'] * shadows
        report = bake(source, '--stage', '--lod', '--report', '-o', stage, *options)
        assert ('  cutouts without shadows: fence\n' in report) == shadows
        data = bytearray(stage.read_bytes())
        header = shnw.HEADER.unpack_from(data)
        block_count, material_count, cell_count = header[4:7]
        blocks, materials, cells = header[8:11]
        # The second cell is the coarse one, with blocks on all three lists.
        coarse = shnw.CELL.unpack_from(data, cells + shnw.CELL.size)
        assert cell_count == 2 and coarse[6] == world.STAGE_LOD_VARIANT and all(coarse[3:6])
        # In both records the list is one byte and the flags are the next.
        list_flags = [blocks + i * shnw.BLOCK.size + 30 for i in range(block_count)]
        for at in range(materials, materials + material_count * shnw.MATERIAL.size,
                        shnw.MATERIAL.size):
            list_flags.append(at + 22)
            pcw, _, tsp = struct.unpack_from('<3I', data, at)
            assert pcw >> 7 & 1 == (shadows and data[at + 22] != world.WLIST_PUNCH)
            assert tsp >> 22 & 3 == (0 if fog else 2)
            struct.pack_into('<I', data, at, pcw & ~(1 << 7))
            struct.pack_into('<I', data, at + 8, tsp & ~(3 << 22))
        for at in list_flags:
            receives = bool(data[at + 1] & shnw.WFLAG_RECEIVE_SHADOW)
            assert receives == (shadows and data[at] != world.WLIST_PUNCH)
            assert bool(data[at + 1] & shnw.WFLAG_NO_FOG) != fog
            data[at + 1] &= ~(shnw.WFLAG_RECEIVE_SHADOW | shnw.WFLAG_NO_FOG)
        cleared.add(bytes(data))
    assert len(cleared) == 1
    return source


def forms(root, surfaces):
    """Blocks must carry each hint that is true of them, and no other. Their
    corners must be indexed, with exact colors, wherever UVs fit in 16 bits."""
    import shnw
    import world
    source, stage = root / 'forms.obj', root / 'forms.shnw'
    quad = ('v 0 0 2\nv 0 1 2\nv 1 1 2\nv 1 0 2\n'
            'vt 0 0\nvt 0 1\nvt 1 1\nvt 1 0\nf 1/1 2/2 3/3 4/4\n')
    back = 'f 4/4 3/3 2/2 1/1\n'
    no_occluder = shnw.BLOCK_NO_WALL | shnw.BLOCK_NO_GROUND

    def blocks():
        data = stage.read_bytes()
        header = shnw.HEADER.unpack_from(data)
        for i in range(header[4]):
            block = shnw.BLOCK.unpack_from(data, header[8] + i * shnw.BLOCK.size)
            yield data, block[7], block[9], block[12], block[-1]

    # One face has a normal cone. Two back to back have none and share positions.
    for text, options, expected in (
            (quad, [], shnw.CORNER_INDEXED | shnw.BLOCK_LINEAR | no_occluder),
            (quad, ['--double-sided'],
             shnw.CORNER_INDEXED | shnw.BLOCK_LINEAR | shnw.BLOCK_EXTENTS),
            (quad + back, [], shnw.CORNER_INDEXED | shnw.BLOCK_EXTENTS | no_occluder |
             shnw.BLOCK_WHOLE),
            (quad.replace('vt 1', 'vt 1.00390625'), [],
             shnw.CORNER_UV32 | shnw.BLOCK_LINEAR | no_occluder)):
        source.write_text(text)
        bake(source, '--intensity', '0', *options)
        (data, count, _, corners, mode), = blocks()
        assert mode == expected, (options, hex(mode), hex(expected))
        if mode & shnw.CORNER_MODE_MASK == shnw.CORNER_INDEXED:
            # The default ambient light of 0.47 leaves white at 120 of 255.
            assert struct.unpack_from('<2I', data, corners + 8 * count) == (1, 0xff787878)

    # The runtime halves the sum of two bounds, so that sum mustn't overflow.
    source.write_text(quad.replace(' 2\n', ' 2e38\n'))
    for options in ([], ['--double-sided']):
        bake(source, *options, fail=True)

    bake(surfaces, '--stage', '--double-sided', '-o', stage)
    modes = {(polygon_list, mode & (shnw.CORNER_MODE_MASK | no_occluder))
             for _, _, polygon_list, _, mode in blocks()}
    assert modes == {(world.WLIST_OPAQUE, shnw.CORNER_INDEXED),
                     (world.WLIST_PUNCH, shnw.CORNER_INDEXED | no_occluder),
                     (world.WLIST_TRANS, shnw.CORNER_INDEXED | no_occluder)}


def replace(folder):
    """A baked file must have the mode of any other new file. A bake that can't
    write all its files must leave the old ones intact and nothing beside them."""
    folder.mkdir()
    source, stage, new = ROOT / 'examples/courtyard.obj', folder / 'stage.shnw', folder / 'new'
    umask = os.umask(0)
    for mask in (0o022, 0o077):
        os.umask(mask)
        bake(source, '-o', stage)
        new.touch()
        assert stage.stat().st_mode == new.stat().st_mode
        new.unlink()
    os.umask(umask)

    try:
        import resource
    except ImportError:
        print('Skipping failed writes (this system has no file size limit)')
        return
    index = folder / 'index.json'
    bake(source, '-o', stage, '--index', index)
    old = {path: path.read_bytes() for path in (stage, index)}
    # Under this limit the new index still fits, but the new stage doesn't.
    limits = resource.getrlimit(resource.RLIMIT_FSIZE)
    resource.setrlimit(resource.RLIMIT_FSIZE, (len(old[stage]) - 1, limits[1]))
    bake(source, '-o', stage, '--index', index, '--cell-size', '64', fail=True)
    resource.setrlimit(resource.RLIMIT_FSIZE, limits)
    assert {path: path.read_bytes() for path in folder.iterdir()} == old


def game(folder, *files):
    """Return a function that packs files, baked through assets.mk, into a disc
    image and counts the bakes. Return None without make."""
    make = shutil.which('gmake') or shutil.which('make')
    if not make:
        print('Skipping asset rebuilds (install GNU make to enable)')
        return None
    (folder / 'assets/props').mkdir(parents=True)
    (folder / 'Makefile').write_text(f'SHINE_PYTHON := {sys.executable}\n'
                                     f'include {ROOT.as_posix()}/assets.mk\n'
                                     f'game.img: {" ".join(files)}\n'
                                     '\t@echo packed && touch $@\n')
    # Under make check, the outer make's flags and level mustn't reach this one.
    env = {name: value for name, value in os.environ.items() if not name.startswith('MAKE')}

    def bakes(*options):
        result = subprocess.run([make, *options], cwd=folder, env=env,
                                capture_output=True, text=True)
        assert result.returncode == 0, result.stderr
        count = result.stdout.count('shine-bake')
        assert count or 'packed' not in result.stdout
        return count
    return bakes


def date(path, seconds):
    """Move path's date by seconds from now."""
    os.utime(path, (time.time() + seconds,) * 2)


def rebuild_mesh(folder, document, positions, glb):
    """Bake a glTF through assets.mk as its buffer, its options and then the
    scene itself are replaced."""
    bakes = game(folder, 'romdisk/props/cone.shn')
    if not bakes:
        return
    props = folder / 'assets/props'

    def write(name):
        (props / name).write_bytes(positions)
        document['buffers'][0]['uri'] = quote(name)
        (props / 'cone.gltf').write_text(json.dumps(document))

    write('cone.bin')
    assert (bakes(), bakes()) == (1, 0)
    date(props / 'cone.bin', 60)
    assert bakes() == 1
    (props / 'cone.bin').unlink()
    write('a\\ b.bin')
    assert (bakes(), bakes()) == (1, 0)
    date(props / 'a\\ b.bin', 60)
    assert bakes() == 1
    date(props / 'a\\ b.bin', -60)

    # The depfile records the options, quotes included.
    compact = "SHINE_MESH_FLAGS=--compact '--report'"
    assert (bakes(compact), bakes(compact), bakes(), bakes()) == (1, 0, 1, 0)
    shutil.rmtree(folder / 'romdisk.d')
    assert (bakes(), bakes()) == (1, 0)

    # Each scene replaces the other, though older than the mesh.
    gltf = (props / 'cone.gltf').rename(folder / 'cone.gltf')
    date(shutil.copy(glb, props / 'cone.glb'), -60)
    assert (bakes(), bakes()) == (1, 0)
    (props / 'cone.glb').unlink()
    date(gltf.rename(props / 'cone.gltf'), -60)
    assert (bakes(), bakes()) == (1, 0)
    assert [p.name for p in (folder / 'romdisk').rglob('*') if p.is_file()] == ['cone.shn']


def rebuild_stage(folder):
    bakes = game(folder, 'romdisk/court.shnw')
    if not bakes:
        return
    shutil.copy(ROOT / 'examples/courtyard.obj', folder / 'assets/court.obj')
    for separator in (' ', '=', '  '):
        flags = f'SHINE_WORLD_FLAGS=--index{separator}court.json --double-sided'
        assert (bakes(flags), bakes(flags)) == (1, 0)
        (folder / 'court.json').unlink()
        assert (bakes(flags), bakes(flags)) == (1, 0)


def rebuild_texture(folder, image):
    """Bake a texture through assets.mk as its palettes go and its atlas changes."""
    bakes = game(folder, 'romdisk/paint.sht', 'romdisk/paint.shp')
    if not bakes:
        return
    image.save(folder / 'assets/paint.png')
    flags = 'SHINE_TEXTURE_FLAGS=--format=pal4 --atlas atlas.json'
    assert (bakes(flags), bakes(flags)) == (1, 0)
    # Timestamp order must satisfy atlas <= .sht <= .shp for both depfile and %.shp rules.
    assert ((folder / 'atlas.json').stat().st_mtime_ns
            <= (folder / 'romdisk/paint.sht').stat().st_mtime_ns
            <= (folder / 'romdisk/paint.shp').stat().st_mtime_ns)
    (folder / 'romdisk/paint.shp').unlink()
    assert (bakes(flags), bakes(flags)) == (1, 0)
    named = flags + ' --palette named.shp'
    assert (bakes(named), bakes(named)) == (1, 0)
    (folder / 'named.shp').unlink()
    assert (bakes(named), bakes(named), bakes(flags)) == (1, 0, 1)
    atlas = folder / 'atlas.json'
    atlas.write_text('{"half": {"x": 0, "y": 0, "width": 4, "height": 8}}')
    date(atlas, 60)
    assert bakes(flags) == 1
    assert json.loads(atlas.read_text())['regions']['half']['u1'] == 0.5
    assert bakes(flags) == 0
    # An atlas that is already right keeps its date.
    date(atlas, 60)
    before = atlas.stat()
    assert bakes(flags) == 1 and atlas.stat().st_mtime_ns == before.st_mtime_ns


def meshes(root):
    positions = struct.pack('<9f', -0.5, -0.5, -2, 0.5, -0.5, -2, 0, 0.5, -2)
    document = dict(asset={'version': '2.0'}, scene=0, scenes=[dict(nodes=[0])],
                    nodes=[dict(mesh=0)], meshes=[dict(primitives=[dict(attributes={'POSITION': 0})])],
                    buffers=[dict(byteLength=len(positions))],
                    bufferViews=[dict(buffer=0, byteLength=len(positions))],
                    accessors=[dict(bufferView=0, componentType=5126, count=3, type='VEC3')])
    payload = json.dumps(document).encode()
    payload += b' ' * (-len(payload) % 4)
    chunks = (struct.pack('<I4s', len(payload), b'JSON') + payload +
              struct.pack('<I4s', len(positions), b'BIN\0') + positions)
    glb = root / 'float.glb'
    glb.write_bytes(struct.pack('<4sII', b'glTF', 2, 12 + len(chunks)) + chunks)
    bake(glb, '--mesh', '--report')
    for option in ('--fog', '--receive-shadows'):
        bake(glb, option, fail=True)
    gltf = root / 'packed.gltf'
    uri = 'data:application/octet-stream;base64,' + base64.b64encode(positions).decode()
    document['buffers'][0]['uri'] = uri
    gltf.write_text(json.dumps(document))
    bake(gltf, '--compact', '--report')
    # Compile glTF to SHNW (--stage), including an untextured mesh carrying UVs.
    uvs = struct.pack('<6f', 0.0, 0.0, 1.0, 0.0, 0.5, 1.0)
    uv_blob = positions + uvs
    uv_doc = dict(
        asset={'version': '2.0'}, scene=0, scenes=[dict(nodes=[0])],
        nodes=[dict(mesh=0)],
        materials=[dict(name='plain_mat', pbrMetallicRoughness=dict(baseColorFactor=[1, 0.5, 0.25, 1]))],
        meshes=[dict(primitives=[dict(attributes={'POSITION': 0, 'TEXCOORD_0': 1}, material=0)])],
        buffers=[dict(byteLength=len(uv_blob),
                      uri='data:application/octet-stream;base64,' + base64.b64encode(uv_blob).decode())],
        bufferViews=[
            dict(buffer=0, byteOffset=0, byteLength=len(positions)),
            dict(buffer=0, byteOffset=len(positions), byteLength=len(uvs)),
        ],
        accessors=[
            dict(bufferView=0, componentType=5126, count=3, type='VEC3'),
            dict(bufferView=1, componentType=5126, count=3, type='VEC2'),
        ],
    )
    uv_gltf = root / 'plain_uv.gltf'
    uv_gltf.write_text(json.dumps(uv_doc))
    bake(uv_gltf, '--stage', '-o', root / 'gltf_stage.shnw', '--report')
    gs = (root / 'gltf_stage.shnw').read_bytes()
    assert gs[:4] == b'SHNW'
    gs_mat_off = struct.unpack_from('<I', gs, 36)[0]
    # Untextured glTF materials carrying TEXCOORD_0 must keep PCW_TEXTURE cleared.
    assert (struct.unpack_from('<I', gs, gs_mat_off)[0] & (1 << 3)) == 0
    # Reject unnormalized integer COLOR_0, accept unreferenced zero NORMAL, and
    # reject glTF stages whose triangles collapse to zero area in binary32.
    bad_colors = bytes([255, 128, 1, 255] * 3)
    c_blob = positions + bad_colors
    c_doc = dict(
        asset={'version': '2.0'}, scene=0, scenes=[dict(nodes=[0])], nodes=[dict(mesh=0)],
        meshes=[dict(primitives=[dict(attributes={'POSITION': 0, 'COLOR_0': 1})])],
        buffers=[dict(byteLength=len(c_blob),
                      uri='data:application/octet-stream;base64,' + base64.b64encode(c_blob).decode())],
        bufferViews=[
            dict(buffer=0, byteOffset=0, byteLength=len(positions)),
            dict(buffer=0, byteOffset=len(positions), byteLength=len(bad_colors)),
        ],
        accessors=[
            dict(bufferView=0, componentType=5126, count=3, type='VEC3'),
            dict(bufferView=1, componentType=5121, count=3, type='VEC4'),
        ],
    )
    bad_col_gltf = root / 'unnorm_color.gltf'
    bad_col_gltf.write_text(json.dumps(c_doc))
    bake(bad_col_gltf, '--mesh', fail=True)

    pos4 = positions + struct.pack('<3f', 0.0, 0.0, 0.0)
    norm4 = struct.pack('<12f', 0, 0, 1, 0, 0, 1, 0, 0, 1, 0, 0, 0)
    idx3 = struct.pack('<3H', 0, 1, 2) + b'\x00\x00'
    pad_blob = pos4 + norm4 + idx3
    pad_doc = dict(
        asset={'version': '2.0'}, scene=0, scenes=[dict(nodes=[0])], nodes=[dict(mesh=0)],
        meshes=[dict(primitives=[dict(attributes={'POSITION': 0, 'NORMAL': 1}, indices=2)])],
        buffers=[dict(byteLength=len(pad_blob),
                      uri='data:application/octet-stream;base64,' + base64.b64encode(pad_blob).decode())],
        bufferViews=[
            dict(buffer=0, byteOffset=0, byteLength=len(pos4)),
            dict(buffer=0, byteOffset=len(pos4), byteLength=len(norm4)),
            dict(buffer=0, byteOffset=len(pos4) + len(norm4), byteLength=6),
        ],
        accessors=[
            dict(bufferView=0, componentType=5126, count=4, type='VEC3'),
            dict(bufferView=1, componentType=5126, count=4, type='VEC3'),
            dict(bufferView=2, componentType=5123, count=3, type='SCALAR'),
        ],
    )
    pad_gltf = root / 'unused_zero_norm.gltf'
    pad_gltf.write_text(json.dumps(pad_doc))
    bake(pad_gltf, '--mesh')
    bake(pad_gltf, '--stage', '-o', root / 'unused_zero_norm.shnw')

    tiny_doc = dict(
        asset={'version': '2.0'}, scene=0, scenes=[dict(nodes=[0])],
        nodes=[dict(mesh=0, scale=[1e-5, 1e-5, 1e-5])],
        meshes=[dict(primitives=[dict(attributes={'POSITION': 0})])],
        buffers=[dict(byteLength=len(positions),
                      uri='data:application/octet-stream;base64,' + base64.b64encode(positions).decode())],
        bufferViews=[dict(buffer=0, byteLength=len(positions))],
        accessors=[dict(bufferView=0, componentType=5126, count=3, type='VEC3')],
    )
    tiny_gltf = root / 'tiny_stage.gltf'
    tiny_gltf.write_text(json.dumps(tiny_doc))
    bake(tiny_gltf, '--stage', '-o', root / 'tiny_stage.shnw', fail=True)
    bake(tiny_gltf, '--stage', '--no-simplify', '-o', root / 'tiny_stage2.shnw', fail=True)

    # Coplanar stage blocks must keep tan_sq > 0; huge [0, 1e38] stage must not crash.
    coplanar_obj = root / 'coplanar.obj'
    coplanar_obj.write_text(
        'v 0 0 0\nv 16 0 0\nv 16 16 0\nv 0 16 0\nf 1 2 3\nf 1 3 4\n'
    )
    coplanar_out = root / 'coplanar.shnw'
    bake(coplanar_obj, '--stage', '-o', coplanar_out)
    cb = coplanar_out.read_bytes()
    blk_off = struct.unpack_from('<I', cb, 32)[0]
    tan_sq = struct.unpack_from('<f', cb, blk_off + 52)[0]
    assert tan_sq > 0.0

    huge_obj = root / 'huge_cone.obj'
    huge_obj.write_text(
        'v 0 0 0\nv 1e38 0 0\nv 0 1e38 0\nv 0 1e38 1e37\nf 1 2 3\nf 1 3 4\n'
    )
    bake(huge_obj, '--stage', '-o', root / 'huge_cone.shnw')

    # An output can't replace an external buffer. The depfile names the buffer.
    ext_bin = root / 'ext mesh.bin'
    ext_bin.write_bytes(positions)
    document['buffers'][0]['uri'] = 'ext%20mesh.bin'
    ext_gltf = root / 'ext_mesh.gltf'
    ext_gltf.write_text(json.dumps(document))
    bake(ext_gltf, '-o', ext_bin, fail=True)
    assert ext_bin.read_bytes() == positions
    ext_shn, depfile = root / 'ext_mesh.shn', root / 'ext_mesh.d'
    bake(ext_gltf, '-o', ext_shn, '--depfile', depfile)
    escaped = [p.as_posix().replace(' ', '\\ ') for p in (ext_shn, ext_gltf, ext_bin)]
    assert depfile.read_text() == '{0}: {1} {2}\n{1}:\n{2}:\n'.format(*escaped)
    rebuild_mesh(root / 'mesh', document, positions, glb)

    return glb.with_suffix('.shn'), gltf.with_suffix('.shn')


def textures(root):
    try:
        from PIL import Image
    except ImportError:
        print('Skipping PNG round trip (install Pillow to enable)')
        return
    source = root / 'paint.png'
    pixels = bytes(c for y in range(64) for x in range(64)
                   for c in (4*x, 4*y, (x + y) % 256, 255))
    Image.frombytes('RGBA', (64, 64), pixels).save(source)
    for vq in (False, True):
        output = root / ('vq.sht' if vq else 'plain.sht')
        if vq and not importlib.util.find_spec('numpy'):
            print('Skipping VQ round trip (install NumPy to enable)')
            continue
        bake(source, '-o', output, '--format', 'argb4444', '--mipmaps',
             *(['--vq'] if vq else []), '--report')
        assert output.read_bytes()[10] == vq
        yield output
    for option in ('--fog', '--receive-shadows'):
        bake(source, option, fail=True)
    for fmt in ('yuv422', 'bump', 'pal4', 'pal8'):
        output = root / f'{fmt}.sht'
        extra = ['--palette', root / f'{fmt}.shp'] if fmt.startswith('pal') else []
        if fmt == 'pal8':
            extra += ['--atlas', root / 'atlas.json']
        bake(source, '-o', output, '--format', fmt, '--mipmaps', *extra, '--report')
        if fmt.startswith('pal'):
            assert (root / f'{fmt}.shp').read_bytes()[:4] == b'SHP1'
        if fmt == 'pal8':
            meta = json.loads((root / 'atlas.json').read_text())
            assert meta['uv16_snapped'] and meta['regions']['full']['hardware_sprite']
        yield output

    # Check 1x1 YUV422 red encoding, automatic .shp emission, and 1-px atlas fallback.
    red_png = root / 'red8.png'
    Image.new('RGBA', (8, 8), (255, 0, 0, 255)).save(red_png)
    with Image.open(red_png) as red:
        rebuild_texture(root / 'texture', red)
    red_yuv = root / 'red8.sht'
    bake(red_png, '-o', red_yuv, '--format', 'yuv422', '--mipmaps')
    ry = red_yuv.read_bytes()
    # After the 32 B header, 3 padding texels and the 1x1 mip equal 0xf800.
    assert struct.unpack_from('<HHHH', ry, 32) == (0xF800, 0xF800, 0xF800, 0xF800)

    auto_pal_sht = root / 'autopal.sht'
    bake(red_png, '-o', auto_pal_sht, '--format', 'pal4')
    assert (root / 'autopal.shp').read_bytes()[:4] == b'SHP1'

    # CLX2 mipmap lead padding places the 8x8 top mip at +0x20 for pal4/pal8 and +0x806 for VQ; payloads pad to 32 B.
    stripe_png = root / 'mip_stripe.png'
    stripe = Image.new('RGBA', (8, 8), (0, 255, 0, 255))
    stripe.putpixel((0, 0), (255, 0, 0, 255))
    stripe.save(stripe_png)
    for fmt, extra, top_off, top_len in (
            ('pal8', [], 0x20, 64),
            ('pal4', [], 0x20, 32),
            ('rgb565', ['--vq'], 0x806, 16)):
        out = root / f'mip_{fmt}_{len(extra)}.sht'
        bake(stripe_png, '-o', out, '--format', fmt, '--mipmaps', *extra)
        payload = out.read_bytes()[32:]
        expected_len = (top_off + top_len + 31) & ~31
        assert len(payload) == expected_len
        # Top 8x8 mip must fill the entire slice with nonzero/valid data (no trailing zero smear).
        if fmt in ('pal4', 'pal8'):
            # (7,7) is green (index != index of (0,0) red) at the very last byte of the top mip.
            assert payload[top_off + top_len - 1] != payload[top_off]
        else:
            # In VQ mipmap, 1x1 sits at 0x800, 2x2 at 0x801, 4x4 at 0x802..0x805, 8x8 at 0x806..0x815.
            assert payload[0x800] == 0
            blocks = b''.join(
                payload[i * 8:(i + 1) * 8]
                for i in payload[top_off:top_off + top_len]
            )
            assert blocks == struct.pack('<64H', 0xF800, *([0x07E0] * 63))

    # CLX2 bump azimuth uses 256 periodic steps: -Y (270 deg) must encode R = 192 (0xC0).
    bump_png = root / 'bump_ny.png'
    Image.new('RGBA', (8, 8), (128, 0, 200, 255)).save(bump_png)
    bump_sht = root / 'bump_ny.sht'
    bake(bump_png, '-o', bump_sht, '--format', 'bump')
    texel = struct.unpack_from('<H', bump_sht.read_bytes(), 32)[0]
    assert (texel & 0xFF) == 192

    wide_png = root / 'wide1024.png'
    Image.new('RGBA', (1024, 8), (255, 255, 255, 255)).save(wide_png)
    atlas_in = root / 'thin_atlas.json'
    atlas_in.write_text(json.dumps({
        'regions': {
            'aligned': {'x': 0, 'y': 0, 'width': 64, 'height': 8},
            'thin_511': {'x': 511, 'y': 0, 'width': 1, 'height': 8},
        }
    }))
    bake(wide_png, '-o', root / 'wide1024.sht', '--atlas', atlas_in)
    thin_meta = json.loads(atlas_in.read_text())
    assert thin_meta['regions']['aligned']['hardware_sprite'] is True
    assert thin_meta['regions']['thin_511']['hardware_sprite'] is False
    assert thin_meta['regions']['thin_511']['u1'] > thin_meta['regions']['thin_511']['u0']

    # 16-bit truecolor PNG with tRNS must be rejected for alpha formats and accepted for RGB565.
    import zlib
    def chunk(tag, body):
        return struct.pack('>I4s', len(body), tag) + body + struct.pack('>I', zlib.crc32(tag + body) & 0xffffffff)
    ihdr = struct.pack('>IIBBBBB', 8, 8, 16, 2, 0, 0, 0)
    trns = struct.pack('>HHH', 0, 0, 0)
    raw = b''.join(b'\x00' + (b'\x00\x01\x00\x00\x00\x00' * 8) for _ in range(8))
    png16 = root / 'rgb16_trns.png'
    png16.write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', ihdr) + chunk(b'tRNS', trns) + chunk(b'IDAT', zlib.compress(raw)) + chunk(b'IEND', b''))
    bake(png16, '-o', root / 'rgb16_trns_565.sht', '--format', 'rgb565')
    bake(png16, '-o', root / 'rgb16_trns_1555.sht', '--format', 'argb1555', fail=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('world', type=Path)
    parser.add_argument('runtime', type=Path)
    args = parser.parse_args()
    shared_streams()
    with TemporaryDirectory() as folder:
        root = Path(folder)
        worlds = obj(root, args.world.resolve())
        forms(root, surfaces(root))
        replace(root / 'replace')
        rebuild_stage(root / 'stage')
        subprocess.run([args.runtime.resolve(), *meshes(root), *worlds, *textures(root)], check=True)
