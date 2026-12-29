"""SHNW v1 wire format shared by the OBJ and district compilers."""
from struct import Struct, pack
import math

MAGIC = 0x574e4853
VERSION = 1
MAX_POS = 128
LIST_COUNT = 3
MAX_IDS = 65536
MAX_CELL_REFS = 65535
MAX_CORNERS = 65535
MAX_U32 = 0xffffffff
MIN_STRIP_CORNERS = 3

# Textured blocks draw fastest with CORNER_INDEXED or CORNER_UV32, which have
# assembly loops.
CORNER_UV32 = 0
CORNER_UV16 = 1
CORNER_COMPACT = 2
CORNER_INDEXED = 3
CORNER_MODE_MASK = 0xff
CORNER_POS_MASK = 0x07f0
CORNER_POS_SHIFT = 4
CORNER_EOL = 0x1000
CORNER_NO_GROUND = 0x2000
BLOCK_NO_WALL = 0x100
BLOCK_EXTENTS = 0x200
BLOCK_LINEAR = 0x400
BLOCK_NO_GROUND = 0x800
BLOCK_WHOLE = 1 << 16
BLOCK_WHOLE_FAR = 2 << 16
WORLD_NO_TEX = 0xffff

WFLAG_TEXTURED = 1 << 0
WFLAG_UV16 = 1 << 1
WFLAG_DOUBLE_SIDED = 1 << 2
WFLAG_FLAT = 1 << 3
WFLAG_RECEIVE_SHADOW = 1 << 4
WFLAG_NO_FOG = 1 << 5
WFLAG_HAS_CONE = 1 << 6
WFLAG_PLAIN = 1 << 7

HEADER = Struct('<16I')
BLOCK = Struct('<6f3H2B2I5fI')
MATERIAL = Struct('<4I3H2B2I')
CELL = Struct('<3I4HI')


_F32 = Struct('<f')


def _f32(value):
    return _F32.unpack(_F32.pack(value))[0]


def half_extent(low, high):
    """Match the single-precision endpoint test in the runtime frustum path."""
    lo, hi = _f32(low), _f32(high)
    if not math.isfinite(lo) or not math.isfinite(hi) or lo > hi:
        raise ValueError('invalid SHNW bounds')
    # The SH-4 adds the two bounds, then halves the sum. Rounding can move
    # that center closer to one endpoint, so measure both distances from it.
    center = _f32(_f32(lo + hi) * .5)
    extent = _f32(max(hi - center, center - lo))
    return _f32(extent * (1.0 + 2**-21))


def encode(blocks, materials, cells, pack_uv16):
    """Each cell supplies three lists of block IDs, variant and application data."""
    if max(len(blocks), len(cells), len(materials)) > MAX_IDS:
        raise ValueError('SHNW exceeds 16-bit block, cell or material IDs')
    for i, b in enumerate(blocks):
        if not 0 <= b['mat_id'] < len(materials):
            raise ValueError(f'block {i} references out-of-range material {b["mat_id"]}')
        if not 0 <= b['list'] < LIST_COUNT:
            raise ValueError(f'block {i} references out-of-range list {b["list"]}')
        if len(b['low']) != 3 or len(b['high']) != 3 or len(b['axis']) != 3:
            raise ValueError(f'block {i} requires 3-component bounds and axis')

    # Cell starts count 16-bit references. The file header and block
    # directory use byte offsets from the beginning of the blob.
    refs = []
    spans = bytearray()
    for lists, variant, tag in cells:
        if len(lists) != LIST_COUNT or any(len(ids) > MAX_CELL_REFS for ids in lists):
            raise ValueError('each SHNW cell needs three lists of at most 65535 blocks')
        starts = []
        for list_idx, ids in enumerate(lists):
            for bid in ids:
                if not 0 <= bid < len(blocks):
                    raise ValueError(f'cell references out-of-range block {bid}')
                if blocks[bid]['list'] != list_idx:
                    raise ValueError(f'cell list {list_idx} references block {bid} on list {blocks[bid]["list"]}')
            starts.append(len(refs))
            refs.extend(ids)
        spans.extend(CELL.pack(*starts, *map(len, lists), variant, tag))
    if len(refs) > MAX_U32:
        raise ValueError('SHNW reference table exceeds 32-bit count')

    bo = HEADER.size
    mo = bo + len(blocks) * BLOCK.size
    co = mo + len(materials) * MATERIAL.size
    ro = co + len(spans)
    start = (ro + len(refs) * 2 + 3) & ~3
    out = bytearray(start)
    out[co:ro] = spans
    out[ro:ro + len(refs) * 2] = pack(f'<{len(refs)}H', *refs)
    for i, material in enumerate(materials):
        MATERIAL.pack_into(out, mo + MATERIAL.size * i, *material, 0, 0)

    # A block owns its bounds, material and strip order. The two streams
    # are immutable and independently addressed. Compare their actual
    # wire bytes, including indexed palettes, signed zeros and EOL bits.
    positions_at, corners_at = {}, {}

    def share(start, seen):
        offset = seen.setdefault(bytes(out[start:]), start)
        if offset != start:
            del out[start:]
        return offset

    for i, b in enumerate(blocks):
        pos = len(out)
        positions = b['positions']
        if not 0 < len(positions) <= MAX_POS:
            raise ValueError('position scratchpad overflow')
        for p in positions:
            if len(p) != 3:
                raise ValueError('SHNW positions must have 3 components')
            out.extend(pack('<3f', *p))
        pos = share(pos, positions_at)
        corners = len(out)
        raw_mode = b['corner_mode']
        mode = raw_mode & CORNER_MODE_MASK
        hints = BLOCK_NO_WALL | BLOCK_EXTENTS | BLOCK_LINEAR | BLOCK_NO_GROUND
        if (raw_mode & ~(CORNER_MODE_MASK | hints)) or mode > CORNER_INDEXED:
            raise ValueError('invalid corner mode or flags')
        axis = b['axis']
        # Check every block: the runtime refuses bounds whose sum overflows.
        extents = tuple(map(half_extent, b['low'], b['high']))
        if raw_mode & BLOCK_EXTENTS:
            if b['flags'] & WFLAG_HAS_CONE:
                raise ValueError('SHNW extents and normal cone share the same fields')
            axis = extents
        corner_list = b['corners']
        if not MIN_STRIP_CORNERS <= len(corner_list) <= MAX_CORNERS:
            raise ValueError('block corner count out of range')
        # Resolve this once. Small ground candidates still need the full
        # classification until they are beyond the receiver search depth.
        if raw_mode & BLOCK_EXTENTS and raw_mode & BLOCK_NO_WALL and len(corner_list) <= 96:
            ground = len(corner_list) <= 16 and not raw_mode & BLOCK_NO_GROUND
            raw_mode |= BLOCK_WHOLE_FAR if ground else BLOCK_WHOLE
        if raw_mode & BLOCK_LINEAR and (len(positions) != len(corner_list) or
                                       any(c[0] != i << CORNER_POS_SHIFT
                                           for i, c in enumerate(corner_list))):
            raise ValueError('linear block requires consecutive positions')
        # Corners address projected 16-byte records. The packed XYZ triples
        # in the file occupy only 12 bytes each.
        pos_limit = len(positions) << CORNER_POS_SHIFT
        palette = {}
        strip_len = 0
        for offset, flags, u, v, argb in corner_list:
            if (offset & ~CORNER_POS_MASK) or offset >= pos_limit:
                raise ValueError('corner position offset out of range')
            if flags & ~(CORNER_EOL | CORNER_NO_GROUND):
                raise ValueError('invalid corner flags')
            strip_len += 1
            if flags & CORNER_EOL:
                if strip_len < MIN_STRIP_CORNERS:
                    raise ValueError('strip has fewer than 3 corners')
                strip_len = 0
            if mode == CORNER_INDEXED:
                index = palette.setdefault(argb, len(palette))
                out.extend(pack('<HHI', offset | flags, index, pack_uv16(u, v)))
            elif mode == CORNER_COMPACT:
                if argb >> 24 != 255:
                    raise ValueError('compact RGB565 cannot represent alpha')
                rgb = ((argb >> 8) & 0xf800) | ((argb >> 5) & 0x7e0) | ((argb >> 3) & 31)
                out.extend(pack('<HHI', offset | flags, rgb, pack_uv16(u, v)))
            elif mode == CORNER_UV16:
                out.extend(pack('<HHII', offset, flags, pack_uv16(u, v), argb))
            else:
                out.extend(pack('<HHffI', offset, flags, u, v, argb))
        if strip_len != 0:
            raise ValueError('last corner must carry CORNER_EOL')
        if mode == CORNER_INDEXED:
            if len(palette) > MAX_CORNERS:
                raise ValueError('indexed corner palette exceeds 16-bit indices')
            out.extend(pack(f'<I{len(palette)}I', len(palette), *palette))
        corners = share(corners, corners_at)
        BLOCK.pack_into(out, bo + BLOCK.size * i, *b['low'], *b['high'],
                        len(positions), len(corner_list), b['mat_id'],
                        b['list'], b['flags'], pos, corners, *axis,
                        b['tan_sq'], b['r_over_cos'], raw_mode)
    if len(out) > MAX_U32:
        raise ValueError('SHNW output exceeds 4 GiB wire limit')
    HEADER.pack_into(out, 0, MAGIC, VERSION, len(out), 0, len(blocks),
                     len(materials), len(cells), len(refs), bo, mo, co, ro, start, 0, 0, 0)
    return out
