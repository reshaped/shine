"""Bake a glTF scene into a SHN1 mesh. The caller supplies materials at draw time.

The directory follows the header and optional grid. Each block stores vertices,
optional reuse maps and strips with byte-sized indices. Each stream starts on
a cache line.
"""
from __future__ import annotations

import base64
import json
import math
from collections import defaultdict
from pathlib import Path
from struct import Struct, error as StructError
from urllib.parse import unquote, urlsplit

HEADER = Struct('<4s4I12x')
COMPACT = 1
GRID = Struct('<10f24x')
BLOCK = Struct('<6f2I3H2B6f')
VERTEX = Struct('<8fI')
PACKED_VERTEX = Struct('<3h3bB2hH')
FLOAT = Struct('<f')
MAX_FLOAT = float.fromhex('0x1.fffffep127')
BLOCK_VERTICES = 128
BLOCK_TRIANGLES = 256
CACHE_LINE_BYTES = 32
MAX_MATERIALS = 65536
TRIANGLES_MODE = 4
GLB_HEADER_SIZE = 12
GLB_VERSION = 2
GLB_ALIGN = 4
MORTON_BITS = 10
MORTON_MAX = (1 << MORTON_BITS) - 1
CONE_EPSILON = 1e-4
REUSE_NUMERATOR = 3
REUSE_DENOMINATOR = 4
UINT32_RESTART_MAX = 0xffffffff

CHUNK = Struct('<I4s')
COMPONENTS = {5120: 'b', 5121: 'B', 5122: 'h', 5123: 'H', 5125: 'I', 5126: 'f'}
WIDTHS = {'SCALAR': 1, 'VEC2': 2, 'VEC3': 3, 'VEC4': 4}


def _document(path):
    raw = path.read_bytes()
    if raw[:4] != b'glTF':
        return json.loads(raw), None
    if len(raw) < GLB_HEADER_SIZE or Struct('<II').unpack_from(raw, 4) != (GLB_VERSION, len(raw)):
        raise ValueError('expected a complete GLB version 2 file')
    json_chunk = None
    bin_chunk = None
    offset = GLB_HEADER_SIZE
    ordinal = 0
    while offset < len(raw):
        if len(raw) - offset < CHUNK.size:
            raise ValueError('truncated GLB chunk header')
        size, kind = CHUNK.unpack_from(raw, offset)
        offset += CHUNK.size
        if size % GLB_ALIGN or size > len(raw) - offset:
            raise ValueError(f'invalid GLB chunk {kind!r}')
        payload = raw[offset:offset + size]
        offset += size
        if ordinal == 0:
            if kind != b'JSON':
                raise ValueError('GLB must start with a JSON chunk')
            json_chunk = payload
        elif kind == b'JSON':
            raise ValueError('duplicate GLB JSON chunk')
        elif kind == b'BIN\0':
            if ordinal != 1 or bin_chunk is not None:
                raise ValueError('GLB BIN chunk must immediately follow JSON')
            bin_chunk = payload
        ordinal += 1
    if json_chunk is None:
        raise ValueError('GLB must start with a JSON chunk')
    return json.loads(json_chunk), bin_chunk


def _load_buffer(folder, entry, binary):
    uri = entry.get('uri')
    external = None
    if uri is None:
        data = binary
    elif uri.startswith('data:'):
        head, _, payload = uri.partition(',')
        if not head.endswith(';base64'):
            raise ValueError('glTF data buffers must be base64 encoded')
        data = base64.b64decode(unquote(payload), validate=True)
    else:
        url = urlsplit(uri)
        path = Path(unquote(url.path))
        if url.scheme or url.netloc or path.is_absolute() or path.anchor:
            raise ValueError('use a relative path for glTF buffers')
        external = folder / path
        data = external.read_bytes()
    length = entry['byteLength']
    if type(length) is not int or data is None or length < 0 or len(data) < length:
        raise ValueError('missing or truncated glTF buffer')
    return memoryview(data)[:length], external


def _item(items, index, name):
    if type(index) is not int or not 0 <= index < len(items):
        raise ValueError(f'invalid glTF {name} index {index!r}')
    return items[index]


class _Scene:
    def __init__(self, path):
        doc, binary = _document(path)
        if doc['asset']['version'] != '2.0':
            raise ValueError('expected glTF 2.0')
        required = set(doc.get('extensionsRequired', ()))
        unsupported = required - {'KHR_mesh_quantization', 'KHR_materials_unlit'}
        if unsupported:
            raise ValueError(f'unsupported glTF extensions: {sorted(unsupported)}')
        self.doc = doc
        self.buffers = []
        self.external_inputs = []
        for i, entry in enumerate(doc['buffers']):
            buf, ext = _load_buffer(path.parent, entry, binary if i == 0 else None)
            self.buffers.append(buf)
            if ext is not None:
                self.external_inputs.append(ext)

    def read(self, index, *shapes, allowed_components=None, require_normalized_int=False):
        a = _item(self.doc['accessors'], index, 'accessor')
        if 'sparse' in a or 'bufferView' not in a:
            raise ValueError(f'accessor {index} needs a dense buffer view')
        shape = a['type']
        component = COMPONENTS.get(a['componentType'])
        if shape not in shapes or not component:
            raise ValueError(f'unexpected format for accessor {index}')
        if allowed_components is not None and component not in allowed_components:
            raise ValueError(f'unexpected component type for accessor {index}')
        if shape == 'SCALAR' and (component not in 'BHI' or a.get('normalized')):
            raise ValueError('indices must be unsigned integers')
        view = _item(self.doc['bufferViews'], a['bufferView'], 'buffer view')
        buffer = _item(self.buffers, view['buffer'], 'buffer')
        value = Struct('<' + component * WIDTHS[shape])
        start, length = view.get('byteOffset', 0), view['byteLength']
        first, count = a.get('byteOffset', 0), a['count']
        stride = view.get('byteStride', value.size)
        if any(type(v) is not int for v in (start, length, first, count, stride)):
            raise ValueError(f'non-integer layout in accessor {index}')
        if (start < 0 or start + length > len(buffer) or first < 0 or count <= 0
                or stride < value.size or first + (count - 1) * stride + value.size > length):
            raise ValueError(f'accessor {index} exceeds its buffer view')
        rows = [value.unpack_from(buffer, start + first + i * stride) for i in range(count)]
        if shape == 'SCALAR' and component == 'I' and any(r[0] == UINT32_RESTART_MAX for r in rows):
            raise ValueError(f'reserved primitive restart index in accessor {index}')
        if a.get('normalized'):
            scale = {'b': 127, 'B': 255, 'h': 32767, 'H': 65535}.get(component)
            if not scale:
                raise ValueError(f'invalid normalized accessor {index}')
            rows = [tuple(max(-1, x / scale) for x in row) for row in rows]
        elif require_normalized_int and component != 'f':
            raise ValueError(f'integer accessor {index} must be normalized')
        if component == 'f' and not all(math.isfinite(x) for row in rows for x in row):
            raise ValueError(f'non-finite value in accessor {index}')
        return rows

    def instances(self):
        nodes = self.doc.get('nodes', [])
        scenes = self.doc.get('scenes', [])
        has_scenes = bool(scenes)
        if has_scenes:
            scene = _item(scenes, self.doc.get('scene', 0), 'scene')
            roots = scene.get('nodes', [])
        elif nodes:
            children = {i for node in nodes for i in node.get('children', [])}
            roots = [i for i in range(len(nodes)) if i not in children]
        else:
            for mesh in self.doc['meshes']:
                yield mesh, IDENTITY
            return

        pending = [(i, IDENTITY) for i in reversed(roots)]
        visited = set()
        while pending:
            index, parent = pending.pop()
            node = _item(nodes, index, 'node')
            if index in visited:
                raise ValueError(f'node {index} occurs twice in the scene')
            visited.add(index)
            if 'skin' in node or 'weights' in node:
                raise ValueError(f'node {index} must have a static pose')
            world = _multiply(parent, _matrix(node))
            if 'mesh' in node:
                yield _item(self.doc['meshes'], node['mesh'], 'mesh'), world
            pending.extend((i, world) for i in reversed(node.get('children', [])))
        if not has_scenes and len(visited) != len(nodes):
            raise ValueError('cyclic node hierarchy')


# Row vectors of an affine transform, applied to column vectors.
IDENTITY = ((1, 0, 0, 0), (0, 1, 0, 0), (0, 0, 1, 0), (0, 0, 0, 1))


def _dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def _cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])


def _unit(v):
    length = math.hypot(*v)
    if not length or not math.isfinite(length):
        raise ValueError('expected a finite, nonzero direction')
    return tuple(x / length for x in v)


def _matrix(node):
    if 'matrix' in node:
        m = node['matrix']
        if len(m) != 16 or m[3::4] != [0, 0, 0, 1]:
            raise ValueError('expected a 4x4 affine node transform')
        return tuple(tuple(m[i::4]) for i in range(4))
    tx, ty, tz = node.get('translation', (0, 0, 0))
    sx, sy, sz = node.get('scale', (1, 1, 1))
    x, y, z, w = _unit(node.get('rotation', (0, 0, 0, 1)))
    return (
        (sx * (1 - 2*(y*y + z*z)), sy * 2*(x*y - z*w), sz * 2*(x*z + y*w), tx),
        (sx * 2*(x*y + z*w), sy * (1 - 2*(x*x + z*z)), sz * 2*(y*z - x*w), ty),
        (sx * 2*(x*z - y*w), sy * 2*(y*z + x*w), sz * (1 - 2*(x*x + y*y)), tz),
        (0, 0, 0, 1),
    )


def _multiply(a, b):
    columns = tuple(zip(*b))
    return tuple(tuple(_dot(row, col) for col in columns) for row in a)


def _normal_matrix(world):
    # The cofactor matrix is the inverse transpose times the determinant.
    # Normalizing removes its magnitude. A reflection also reverses winding.
    a, b, c = (row[:3] for row in world[:3])
    rows = _cross(b, c), _cross(c, a), _cross(a, b)
    det = _dot(a, rows[0])
    if not math.isfinite(det) or not all(math.isfinite(x) for row in world for x in row):
        raise ValueError('non-finite mesh transform')
    if not det:
        return None, False
    if det < 0:
        rows = tuple(tuple(-x for x in row) for row in rows)
    return rows, det < 0


def _argb(color):
    r, g, b, a = [round(min(1, max(0, x)) * 255) for x in (*color, 1)[:4]]
    return a << 24 | r << 16 | g << 8 | b


def _geometry(scene, primitive, world):
    if primitive.get('mode', TRIANGLES_MODE) != TRIANGLES_MODE or primitive.get('targets'):
        raise ValueError('supply static glTF TRIANGLES primitives')
    attrs = primitive['attributes']
    quantized = 'KHR_mesh_quantization' in scene.doc.get('extensionsUsed', ())
    pos_types = 'bBhHf' if quantized else 'f'
    norm_types = 'bhf' if quantized else 'f'
    uv_types = 'bBhHf' if quantized else 'BHf'
    positions = scene.read(attrs['POSITION'], 'VEC3', allowed_components=pos_types)
    count = len(positions)

    def attribute(name, default, *shapes, allowed=None, require_normalized_int=False):
        if name not in attrs:
            return [default] * count
        values = scene.read(attrs[name], *shapes, allowed_components=allowed,
                            require_normalized_int=require_normalized_int)
        if len(values) != count:
            raise ValueError(f'{name} count differs from POSITION count')
        return values

    raw_normals = attribute('NORMAL', None, 'VEC3', allowed=norm_types,
                            require_normalized_int=True)
    texcoords = attribute('TEXCOORD_0', (0, 0), 'VEC2', allowed=uv_types,
                          require_normalized_int=not quantized)
    colors = [_argb(c) for c in attribute('COLOR_0', (1, 1, 1), 'VEC3', 'VEC4',
                                          allowed='BHf', require_normalized_int=True)]
    normal_matrix, mirrored = _normal_matrix(world)
    if normal_matrix is None:
        return [], []
    points = [tuple(_dot(row, (*p, 1)) for row in world[:3]) for p in positions]
    if not all(math.isfinite(x) for p in points for x in p):
        raise ValueError('non-finite transformed position')
    if 'indices' in primitive:
        indices = [i for i, in scene.read(primitive['indices'], 'SCALAR')]
    else:
        indices = range(count)
    if len(indices) % 3 or max(indices) >= count:
        raise ValueError('invalid triangle indices')

    faces = []
    vertices = {}
    has_normals = 'NORMAL' in attrs
    transformed_normals = {}
    for start in range(0, len(indices), 3):
        a, b, c = indices[start:start + 3]
        if mirrored:
            b, c = c, b
        face = _face_normal(points, (a, b, c))
        if not any(face):
            continue
        face_unit = None
        ids = []
        for i in (a, b, c):
            norm = None
            if has_normals:
                if i not in transformed_normals:
                    tn = tuple(_dot(row, raw_normals[i]) for row in normal_matrix)
                    if not all(math.isfinite(x) for x in tn):
                        raise ValueError('non-finite normal')
                    transformed_normals[i] = _unit(tn) if math.hypot(*tn) else None
                norm = transformed_normals[i]
            if norm is None:
                if face_unit is None:
                    face_unit = _unit(face)
                norm = face_unit
            vertex = (*points[i], *norm, *texcoords[i], colors[i])
            ids.append(vertices.setdefault(vertex, len(vertices)))
        faces.append(tuple(ids))
    return list(vertices), faces


def _spatial_order(vertices, faces):
    # Interleave the ten most significant bits of each centroid coordinate.
    # Consecutive faces in this order tend to share a compact bounding box.
    axes = tuple(zip(*(v[:3] for v in vertices)))
    low = tuple(map(min, axes))
    scale = [MORTON_MAX / (max(axis) - lo) if max(axis) > lo else 0 for axis, lo in zip(axes, low)]

    def key(face):
        morton = 0
        for k in range(3):
            center = sum(vertices[i][k] for i in face) / 3
            q = round((center - low[k]) * scale[k])
            for bit in range(MORTON_BITS):
                morton |= ((q >> bit) & 1) << (3 * bit + k)
        return morton

    faces.sort(key=key)


def _strips(faces, ordered):
    # Index all cyclic rotations by their first directed edge. Every odd
    # triangle reverses the edge of the previous two strip vertices.
    edges = defaultdict(list)
    for i, (a, b, c) in enumerate(faces):
        edges[a, b].append((i, c))
        edges[b, c].append((i, a))
        edges[c, a].append((i, b))

    used = set()

    def grow(seed, triangle):
        strip = list(triangle)
        taken = {seed}
        while len(strip) < BLOCK_VERTICES:
            a, b = strip[-2:]
            edge = (b, a) if len(strip) & 1 else (a, b)
            for i, c in edges.get(edge, ()):
                if ordered and i != seed + len(taken):
                    continue
                if i not in used and i not in taken:
                    strip.append(c)
                    taken.add(i)
                    break
            else:
                break
        return strip, taken

    stream = bytearray()
    for i, face in enumerate(faces):
        if i in used:
            continue
        choices = (grow(i, face[k:] + face[:k]) for k in range(3))
        strip, taken = max(choices, key=lambda choice: len(choice[0]))
        used.update(taken)
        stream.append(len(strip))
        stream.extend(strip)
    return stream


def _blocks(vertices, faces, ordered):
    if not ordered and (len(vertices) > BLOCK_VERTICES or len(faces) > BLOCK_TRIANGLES):
        _spatial_order(vertices, faces)
    local, batch = {}, []
    for face in faces:
        added = sum(i not in local for i in face)
        if len(local) + added > BLOCK_VERTICES or len(batch) == BLOCK_TRIANGLES:
            yield [vertices[i] for i in local], batch
            local, batch = {}, []
        batch.append(tuple(local.setdefault(i, len(local)) for i in face))
    if batch:
        yield [vertices[i] for i in local], batch


def _face_normal(points, face):
    a, b, c = (points[i] for i in face)
    ab = tuple(b[k] - a[k] for k in range(3))
    ac = tuple(c[k] - a[k] for k in range(3))
    return _cross(ab, ac)


def _cone(points, faces, low, high):
    """Bound every triangle's facing with one axis and two plane offsets."""
    disabled = (0, 0, 0, -1, 0, 0)
    center = tuple((a + b) * 0.5 for a, b in zip(low, high))
    normals, offsets = [], []
    for face in faces:
        normal = _face_normal(points, face)
        if not any(normal):
            return disabled
        n = _unit(normal)
        normals.append(n)
        a = points[face[0]]
        offsets.append(_dot(n, tuple(x - y for x, y in zip(a, center))))

    # For each face normal n, n·eye differs from axis·eye by at most
    # |n - axis| * |eye|. Wide cones can never usefully reject a block.
    if not normals:
        return disabled
    total = tuple(map(sum, zip(*normals)))
    if not any(total):
        return disabled
    axis = _unit(total)
    spread = max(math.dist(n, axis) for n in normals) + CONE_EPSILON
    if spread >= 1:
        return disabled
    margin = CONE_EPSILON * max(1, *map(abs, low), *map(abs, high))
    return (*axis, spread * spread, min(offsets) - margin, max(offsets) + margin)


def _float32(x):
    return FLOAT.unpack(FLOAT.pack(x))[0]


def _grid_axis(low, high, uv):
    center = _float32((low + high) * 0.5)
    if low == high:
        return center, 0
    radius = max(high - center, center - low)
    step = max(radius / 32767, 2.0**-126)
    if uv:
        # Place integral texture repeats on the grid. Rounding the center
        # to a grid point can put one extreme a step beyond signed range.
        step = 2.0 ** math.ceil(math.log2(step))
        while True:
            origin = _float32(round(center / step) * step)
            if max(high - origin, origin - low) <= 32767 * step:
                return origin, step
            step *= 2
    return center, _float32(step)


class _Grid:
    """Quantize every occurrence of a shared corner on the same grid."""

    def __init__(self, blocks):
        low, high = [math.inf] * 5, [-math.inf] * 5
        for _, batch, _, _ in blocks:
            for vertex in batch:
                for k, x in enumerate(vertex[:3] + vertex[6:8]):
                    x = _float32(x)
                    low[k] = min(low[k], x)
                    high[k] = max(high[k], x)
        axes = [_grid_axis(low[k], high[k], k >= 3) for k in range(5)]
        # Even a flat mesh needs an invertible camera for the cone test.
        fallback = max(step for _, step in axes[:3]) or 1.0
        self.origin = [center for center, _ in axes]
        self.scale = [step or (fallback if k < 3 else 1.0)
                      for k, (_, step) in enumerate(axes)]
        for center, step in zip(self.origin, self.scale):
            if abs(center) + 32767 * step > MAX_FLOAT:
                raise ValueError('compact grid exceeds the float range')

    def write(self, output):
        GRID.pack_into(output, HEADER.size, *self.origin[:3], *self.scale[:3],
                       *self.origin[3:], *self.scale[3:])

    def pack(self, vertex):
        values = vertex[:3] + vertex[6:8]
        q = [round((_float32(x) - center) / step)
             for x, center, step in zip(values, self.origin, self.scale)]
        normals = [round(c * 127) for c in vertex[3:6]]
        color = vertex[8]
        red = (((color >> 16) & 255) * 31 + 127) // 255
        green = (((color >> 8) & 255) * 63 + 127) // 255
        blue = ((color & 255) * 31 + 127) // 255
        return PACKED_VERTEX.pack(*q[:3], *normals, color >> 24, *q[3:],
                                  red << 11 | green << 5 | blue)

    def check_winding(self, source, points, faces):
        for face in faces:
            before = _face_normal(source, face)
            after = _face_normal(points, face)
            # The inverse transpose takes the quantized face normal back
            # to model space. Only the sign of the dot product matters.
            if sum(a * b / s for a, b, s in zip(before, after, self.scale)) <= 0:
                raise ValueError('compact grid collapses or flips a triangle. '
                                 'Split the mesh or omit --compact')


def _pad(data):
    data.extend(bytes(-len(data) % CACHE_LINE_BYTES))


def _write_map(out, start, vertices, field, size):
    # Compare the bytes the SH-4 sees. A UV seam can share a position even
    # when neither the normal nor the color agrees.
    first, indices = {}, bytearray()
    for i, vertex in enumerate(vertices):
        key = vertex[field:field + size]
        indices.append(first.setdefault(key, i))
    if REUSE_DENOMINATOR * len(first) > REUSE_NUMERATOR * len(vertices):
        return 0
    line = (len(out) - start) // CACHE_LINE_BYTES
    out.extend(indices)
    _pad(out)
    return line


def _encode(scene, compact):
    materials = scene.doc.get('materials', [])
    slots = len(materials)
    blocks = []
    for mesh, world in scene.instances():
        for primitive in mesh['primitives']:
            if 'material' in primitive:
                slot = primitive['material']
                material = _item(materials, slot, 'material')
                # Blending depends on draw order. Only consecutive faces
                # can share a strip, and block construction must skip the spatial sort.
                ordered = material.get('alphaMode') == 'BLEND'
            else:
                slot = len(materials)
                slots = slot + 1
                ordered = False
            vertices, faces = _geometry(scene, primitive, world)
            if not compact and faces:
                pts32 = [tuple(_float32(c) for c in v[:3]) for v in vertices]
                faces = [f for f in faces if any(_face_normal(pts32, f))]
            for batch, triangles in _blocks(vertices, faces, ordered):
                blocks.append((slot, batch, triangles, _strips(triangles, ordered)))

    if not blocks:
        raise ValueError('the scene contains no drawable triangles')
    if slots > MAX_MATERIALS:
        raise ValueError(f'a mesh supports at most {MAX_MATERIALS} material slots')
    directory = HEADER.size + (GRID.size if compact else 0)
    out = bytearray(directory + BLOCK.size * len(blocks))
    if compact:
        # Separate grids could round the same edge differently in each
        # block, leaving a crack between them.
        grid = _Grid(blocks)
        grid.write(out)
        position_bytes, normal_bytes = 6, 3
    else:
        position_bytes = normal_bytes = 12
    for i, (slot, batch, triangles, strips) in enumerate(blocks):
        vertex_offset = len(out)
        # Bounds, cones and projection all use the same coordinates. The
        # compact path has already folded the grid into the camera.
        if compact:
            packed = [grid.pack(vertex) for vertex in batch]
            points = [PACKED_VERTEX.unpack(v)[:3] for v in packed]
            grid.check_winding(batch, points, triangles)
        else:
            packed = [VERTEX.pack(*vertex) for vertex in batch]
            points = [VERTEX.unpack(v)[:3] for v in packed]
        axes = tuple(zip(*points))
        low, high = tuple(map(min, axes)), tuple(map(max, axes))
        cone = _cone(points, triangles, low, high)
        out.extend(b''.join(packed))
        _pad(out)
        positions = _write_map(out, vertex_offset, packed, 0, position_bytes)
        normals = _write_map(out, vertex_offset, packed, position_bytes, normal_bytes)
        strip_offset = len(out)
        out.extend(strips)
        _pad(out)
        BLOCK.pack_into(out, directory + i * BLOCK.size, *low, *high,
                        vertex_offset, strip_offset, len(strips), len(batch), slot,
                        positions, normals, *cone)
    HEADER.pack_into(out, 0, b'SHN1', len(out), len(blocks), slots, COMPACT if compact else 0)
    return out


def encode_with_deps(path, compact=False):
    """Return (shn1_bytes, external_input_paths) for a glTF scene."""
    try:
        scene = _Scene(Path(path))
        return bytes(_encode(scene, compact)), list(scene.external_inputs)
    except (AttributeError, KeyError, TypeError, OverflowError, StructError) as exc:
        raise ValueError(f'invalid glTF data ({exc})') from exc


def encode(path, compact=False):
    """Return the default glTF scene as SHN1 bytes. Keep UV0 and COLOR_0."""
    return encode_with_deps(path, compact=compact)[0]


def report(data):
    """Count a fully visible view with no near-plane intersections."""
    _, _, blocks, _, flags = HEADER.unpack_from(data)
    compact = flags & COMPACT
    directory = HEADER.size + (GRID.size if compact else 0)
    vertices = positions = normals = corners = strips = triangles = cones = 0
    for i in range(blocks):
        fields = BLOCK.unpack_from(data, directory + i * BLOCK.size)
        start, cursor, size, count, _, pos, normal = fields[6:13]
        cones += fields[16] >= 0

        def unique(line):
            if not line:
                return count
            offset = start + 32 * line
            return sum(data[offset + j] == j for j in range(count))

        vertices += count
        positions += unique(pos)
        normals += unique(normal)
        end = cursor + size
        while cursor < end:
            n = data[cursor]
            strips += 1
            triangles += n - 2
            corners += n
            cursor += n + 1
    layout = "16 B/vertex RGB565 + 8-bit alpha  " if compact else ""
    return (f"{layout}{blocks:,} blocks  {cones:,} cones  {vertices:,} vertices  {positions:,} positions  "
            f"{normals:,} normals  {triangles:,} triangles  {strips:,} strips  "
            f"{32 * corners:,} TA vertex bytes")
