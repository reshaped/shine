"""Bake PNG images into native twiddled PowerVR textures (SHT1) and palettes."""
from __future__ import annotations

from heapq import heappop, heappush
import json
import math
from pathlib import Path
from struct import Struct
import sys


# PowerVR pixel format codes (matching ShineTextureFormat / CLX2 TCW bits 27..29).
_CODES = {
    "argb1555": 0,
    "rgb565":   1,
    "argb4444": 2,
    "yuv422":   3,
    "bump":     4,
    "pal4":     5,
    "pal8":     6,
}

# Direct 16-bit RGBA bitfield layouts: code followed by R/G/B/A (bits, shift) pairs.
_LAYOUTS = {
    "argb1555": (0, (5, 10), (5, 5), (5, 0), (1, 15)),
    "rgb565":   (1, (5, 11), (6, 5), (5, 0), (0, 0)),
    "argb4444": (2, (4, 8), (4, 4), (4, 0), (4, 12)),
}
FORMATS = tuple(_CODES)
_HEADER = Struct("<4sHHBBB21x")
_PAL_HEADER = Struct("<4sHH24x")
_PIXEL = Struct("<H")
_F32 = Struct("<f")
_BOOK_ENTRIES = 256
_BLOCK_BYTES = 8
_MIN_DIM = 8
_MAX_DIM = 1024
_TRANSFER_ALIGN = 32
_PAL_MAX_ENTRIES = 1024
_PAL_FORMAT_ARGB8888 = 3
_ATLAS_MAX_UV16_ERR_PX = 0.25


def read_header(data: bytes) -> tuple[int, int, int, int, int]:
    """Unpack (width, height, format_code, levels, vq) from an SHT1 blob."""
    if len(data) < _HEADER.size:
        raise ValueError("truncated SHT1 header")
    magic, width, height, code, levels, vq = _HEADER.unpack_from(data, 0)
    if magic != b"SHT1":
        raise ValueError("invalid SHT1 magic")
    return width, height, code, levels, vq


def _channel(bits, shift):
    """Round eight-bit samples to the closest representable channel value."""
    if not bits:
        return [0] * 256
    maximum = (1 << bits) - 1
    return [((sample * maximum + 127) // 255) << shift for sample in range(256)]


def _offsets(length, side, lane):
    # Rectangles are consecutive square tiles. Inside each tile, Y occupies
    # the even address bits and X the odd bits.
    offsets = []
    for position in range(length):
        tile, local = divmod(position, side)
        offset = tile * side * side
        bit = 1 << lane
        while local:
            if local & 1:
                offset |= bit
            local >>= 1
            bit <<= 2
        offsets.append(offset)
    return offsets


def _twiddle_coords(width, height):
    side = min(width, height)
    columns = _offsets(width, side, 1)
    rows = _offsets(height, side, 0)
    return rows, columns


def _twiddle(image, channels):
    width, height = image.size
    rows, columns = _twiddle_coords(width, height)
    red, green, blue, alpha = channels
    pixels = image.load()
    data = bytearray(width * height * 2)
    for y, row in enumerate(rows):
        for x, column in enumerate(columns):
            r, g, b, a = pixels[x, y]
            pixel = red[r] | green[g] | blue[b] | alpha[a]
            _PIXEL.pack_into(data, 2 * (row + column), pixel)
    return data


def _clamp8(v):
    iv = int(round(v))
    return 0 if iv < 0 else (255 if iv > 255 else iv)


def _twiddle_yuv422(image):
    """Encode RGBA image into twiddled PowerVR2 YUV422 (16-bit UY/VY pairs).
    CLX2 decodes the 1x1 mipmap tail as RGB565 because YUV422 needs pairs."""
    width, height = image.size
    pixels = image.load()
    if width == 1 and height == 1:
        r, g, b, _ = pixels[0, 0]
        r5 = (r * 31 + 127) // 255
        g6 = (g * 63 + 127) // 255
        b5 = (b * 31 + 127) // 255
        data = bytearray(2)
        _PIXEL.pack_into(data, 0, (r5 << 11) | (g6 << 5) | b5)
        return data

    rows, columns = _twiddle_coords(width, height)
    data = bytearray(width * height * 2)
    for y, row in enumerate(rows):
        for x0 in range(0, width, 2):
            r0, g0, b0, _ = pixels[x0, y]
            r1, g1, b1, _ = pixels[x0 + 1, y]
            y0 = _clamp8(0.299 * r0 + 0.587 * g0 + 0.114 * b0)
            y1 = _clamp8(0.299 * r1 + 0.587 * g1 + 0.114 * b1)
            rm = 0.5 * (r0 + r1)
            gm = 0.5 * (g0 + g1)
            bm = 0.5 * (b0 + b1)
            u = _clamp8(-0.168736 * rm - 0.331264 * gm + 0.5 * bm + 128.0)
            v = _clamp8(0.5 * rm - 0.418688 * gm - 0.081312 * bm + 128.0)
            _PIXEL.pack_into(data, 2 * (row + columns[x0]), (y0 << 8) | u)
            _PIXEL.pack_into(data, 2 * (row + columns[x0 + 1]), (y1 << 8) | v)
    return data


def _twiddle_bump(image):
    """Encode tangent-space RGB normal map into twiddled CLX2 spherical (S, R)."""
    width, height = image.size
    rows, columns = _twiddle_coords(width, height)
    pixels = image.load()
    data = bytearray(width * height * 2)
    two_pi = 2.0 * math.pi
    half_pi = 0.5 * math.pi
    for y, row in enumerate(rows):
        for x, column in enumerate(columns):
            r, g, b, _ = pixels[x, y]
            nx = (r - 127.5) / 127.5
            ny = (g - 127.5) / 127.5
            nz = max(0.0, (b - 127.5) / 127.5)
            length = math.sqrt(nx * nx + ny * ny + nz * nz)
            if length > 1e-6:
                nx, ny, nz = nx / length, ny / length, nz / length
            else:
                nx, ny, nz = 0.0, 0.0, 1.0
            elev = math.asin(min(1.0, max(0.0, nz))) / half_pi
            azim = (math.atan2(ny, nx) % two_pi) / two_pi
            s_byte = _clamp8(elev * 255.0)
            r_byte = int(round(azim * 256.0)) & 0xFF
            _PIXEL.pack_into(data, 2 * (row + column), (s_byte << 8) | r_byte)
    return data


def _build_palette(image, max_colors):
    """Extract or quantize an RGBA palette of at most max_colors ARGB8888 entries."""
    from PIL import Image

    raw = image.tobytes()
    unique = {}
    for i in range(0, len(raw), 4):
        rgba = (raw[i], raw[i + 1], raw[i + 2], raw[i + 3])
        if rgba not in unique:
            if len(unique) == max_colors:
                unique = None
                break
            unique[rgba] = len(unique)

    if unique is not None:
        entries = [a << 24 | r << 16 | g << 8 | b for (r, g, b, a) in unique]
        return entries, unique, None

    # Quantize with Pillow fast octree to preserve RGBA alpha cleanly.
    quantized = image.quantize(colors=max_colors, method=Image.Quantize.FASTOCTREE)
    pal_rgb = quantized.getpalette("RGBA") if "A" in quantized.palette.mode else None
    entries = []
    if pal_rgb is not None:
        count = min(max_colors, len(pal_rgb) // 4)
        for i in range(count):
            r, g, b, a = pal_rgb[4 * i:4 * i + 4]
            entries.append(a << 24 | r << 16 | g << 8 | b)
    else:
        pal3 = quantized.getpalette() or []
        count = min(max_colors, len(pal3) // 3)
        for i in range(count):
            r, g, b = pal3[3 * i:3 * i + 3]
            entries.append(0xFF000000 | r << 16 | g << 8 | b)
    if not entries:
        entries = [0xFF000000]
    return entries, None, quantized


def _nearest_palette_index(rgba, entries, cache, max_colors, admit_new=False):
    idx = cache.get(rgba)
    if idx is not None:
        return idx
    if admit_new and len(entries) < max_colors:
        r, g, b, a = rgba
        idx = len(entries)
        entries.append((a << 24) | (r << 16) | (g << 8) | b)
        cache[rgba] = idx
        return idx
    r, g, b, a = rgba
    best_i = 0
    best_d = 1 << 30
    for i, argb in enumerate(entries):
        pa = (argb >> 24) & 255
        pr = (argb >> 16) & 255
        pg = (argb >> 8) & 255
        pb = argb & 255
        da = a - pa
        dr = r - pr
        dg = g - pg
        db = b - pb
        d = 4 * da * da + 2 * dr * dr + 3 * dg * dg + 2 * db * db
        if d < best_d:
            best_d = d
            best_i = i
            if d == 0:
                break
    cache[rgba] = best_i
    return best_i


def _twiddle_paletted(image, bits, entries, exact_map, quantized=None):
    width, height = image.size
    max_colors = 1 << bits
    rows, columns = _twiddle_coords(width, height)
    twiddled = bytearray(width * height)
    if quantized is not None:
        qpx = quantized.load()
        for y, row in enumerate(rows):
            for x, column in enumerate(columns):
                twiddled[row + column] = qpx[x, y]
    else:
        pixels = image.load()
        cache = exact_map if exact_map is not None else {}
        admit_new = exact_map is not None
        for y, row in enumerate(rows):
            for x, column in enumerate(columns):
                twiddled[row + column] = _nearest_palette_index(
                    pixels[x, y], entries, cache, max_colors, admit_new=admit_new
                )
    if bits == 8:
        return twiddled
    if width == 1 and height == 1:
        v = twiddled[0] & 0x0F
        return bytearray([(v << 4) | v])
    packed = bytearray(len(twiddled) // 2)
    for i in range(0, len(twiddled), 2):
        packed[i // 2] = (twiddled[i] & 0x0F) | ((twiddled[i + 1] & 0x0F) << 4)
    return packed


def _rgba(source):
    if not source.mode.startswith("I"):
        return source.convert("RGBA")

    from PIL import Image

    # Pillow clips integer grayscale at 255. Scale the original 16-bit
    # samples instead, comparing the transparency key at full precision.
    transparent = source.info.get("transparency")
    samples = source.load()
    image = Image.new("RGBA", source.size)
    pixels = image.load()
    for y in range(source.height):
        for x in range(source.width):
            value = samples[x, y]
            gray = (value + 128) // 257
            pixels[x, y] = (gray, gray, gray, 0 if value == transparent else 255)
    return image


def _quantize(data, fields, mipmaps, fmt=""):
    """Fit a frequency-weighted codebook for images with over 256 blocks."""
    try:
        import numpy as np
    except ImportError as exc:
        raise ValueError("VQ with more than 256 distinct blocks requires NumPy") from exc

    # Preserve the 1x1, 2x2, and 4x4 mip levels.
    # Those six blocks carry little frequency weight yet cover distant objects.
    reserved = 6 if mipmaps else 0
    start = reserved * _BLOCK_BYTES
    blocks = np.frombuffer(data, dtype="<u8", offset=start)
    unique, inverse, counts = np.unique(blocks, return_inverse=True, return_counts=True)
    pixels = unique.view("<u2").reshape(-1, 4)

    if fmt == "bump":
        # Measure normal-map VQ error in 3D unit-vector space so azimuth wraps cleanly.
        elev = ((pixels >> 8) & 0xFF).astype(np.float32) * (0.5 * math.pi / 255.0)
        azim = (pixels & 0xFF).astype(np.float32) * (2.0 * math.pi / 256.0)
        cos_e = np.cos(elev)
        points = np.concatenate(
            [cos_e * np.cos(azim), cos_e * np.sin(azim), np.sin(elev)],
            axis=1,
        ).astype(np.float32)
    else:
        # Compare the four pixels in a common eight-bit range. Give the most
        # weight to alpha edges and green, where errors are most visible.
        channels = []
        for (bits, shift), weight in zip(fields, (2, 3, 2, 4)):
            if bits:
                mask = (1 << bits) - 1
                samples = (pixels >> shift) & mask
                channels.append(((samples * 255 + mask // 2) // mask) * weight)
        points = np.concatenate(channels, axis=1).astype(np.float32)

    groups = []

    def add_group(ids):
        values = points[ids].astype(np.float64)
        weights = counts[ids]
        mean = np.average(values, axis=0, weights=weights)
        squared = (values - mean) ** 2
        error = (squared * weights[:, None]).sum(axis=0)
        axis = error.argmax()
        # A mean can fall between encodable values. Pick the closest
        # source block so the codebook contains valid packed texels.
        representative = ids[squared.sum(axis=1).argmin()]
        heappush(groups, (-error.sum(), representative, ids, axis, mean[axis]))

    add_group(np.arange(len(unique)))
    while len(groups) < _BOOK_ENTRIES - reserved:
        _, _, ids, axis, threshold = heappop(groups)
        lower = points[ids, axis].astype(np.float64) < threshold
        add_group(ids[lower])
        add_group(ids[~lower])

    # After splitting, another group's representative may be closer.
    # Compare all centers, dropping the sample's squared length since it cancels.
    representatives = sorted(group[1] for group in groups)
    centers = points[representatives]
    lengths = (centers * centers).sum(axis=1)
    labels = np.empty(len(unique), dtype=np.uint8)
    batch = 4096
    for first in range(0, len(unique), batch):
        dots = points[first:first + batch] @ centers.T
        labels[first:first + batch] = reserved + (lengths - 2 * dots).argmin(axis=1)

    book = bytes(data[:start]) + unique[representatives].tobytes()
    indices = bytes(range(reserved)) + labels[inverse.ravel()].tobytes()
    return book + indices


def _vq(data, fields, mipmaps, fmt=""):
    # Twiddling puts every 2x2 block in eight consecutive bytes. Preserve
    # exact blocks in first-use order whenever they fit in the codebook.
    entries = {}
    indices = bytearray()
    for offset in range(0, len(data), _BLOCK_BYTES):
        block = bytes(data[offset:offset + _BLOCK_BYTES])
        index = entries.setdefault(block, len(entries))
        if index == _BOOK_ENTRIES:
            return _quantize(data, fields, mipmaps, fmt=fmt)
        indices.append(index)
    book = b"".join(entries).ljust(_BOOK_ENTRIES * _BLOCK_BYTES, b"\0")
    return book + bytes(indices)


def encode_palette_blob(entries):
    """Pack ARGB8888 palette entries into SHP1 binary format."""
    if not 0 < len(entries) <= _PAL_MAX_ENTRIES:
        raise ValueError("palette must have between 1 and 1024 entries")
    header = _PAL_HEADER.pack(b"SHP1", len(entries), _PAL_FORMAT_ARGB8888)
    body = Struct(f"<{len(entries)}I").pack(*entries)
    return header + body


def snap_uv16(value: float) -> float:
    """Snap a float UV to an exact PowerVR2 16-bit sprite/polygon UV float."""
    bits = Struct("<I").unpack(Struct("<f").pack(float(value)))[0]
    exp = (bits >> 23) & 0xFF
    if exp != 0xFF:
        # Round the upper half to nearest. On a tie the retained low
        # bit supplies the carry only when the result would otherwise be odd.
        bits = (bits + 0x7FFF + ((bits >> 16) & 1)) & 0xFFFF0000
    else:
        bits &= 0xFFFF0000
    return Struct("<f").unpack(Struct("<I").pack(bits))[0]


def _atlas_number(box, key):
    if key not in box:
        raise ValueError(f"atlas region missing {key!r}")
    value = box[key]
    if (
        isinstance(value, bool)
        or not isinstance(value, (int, float))
        or not (-sys.float_info.max <= value <= sys.float_info.max)
    ):
        raise ValueError(f"atlas region {key!r} must be a finite number")
    return value


def compile_atlas_meta(width: int, height: int, source_json: Path | None = None) -> dict:
    """Emit or snap sprite atlas metadata, falling back to float UVs if UV16 drifts > 0.25 px."""
    if width <= 0 or height <= 0:
        raise ValueError("atlas dimensions must be positive")
    regions = {}
    all_snapped = True
    if source_json is not None:
        if not source_json.exists():
            raise ValueError(f"atlas manifest not found: {source_json}")
        raw = json.loads(source_json.read_text(encoding="utf-8"))
        if not isinstance(raw, dict):
            raise ValueError("atlas manifest must be a JSON object")
        items = raw.get("regions", raw)
        if not isinstance(items, dict):
            raise ValueError("atlas regions must be a JSON object")
        for name, box in items.items():
            if not isinstance(box, dict):
                raise ValueError(f"atlas region {name!r} must be an object")
            x = _atlas_number(box, "x")
            y = _atlas_number(box, "y")
            rw = _atlas_number(box, "width")
            rh = _atlas_number(box, "height")
            if rw <= 0 or rh <= 0 or x < 0 or y < 0 or x + rw > width or y + rh > height:
                raise ValueError(f"atlas region {name!r} is empty or outside {width}x{height}")
            eu0, ev0 = x / width, y / height
            eu1, ev1 = (x + rw) / width, (y + rh) / height
            su0, sv0 = snap_uv16(eu0), snap_uv16(ev0)
            su1, sv1 = snap_uv16(eu1), snap_uv16(ev1)
            err_px = max(
                abs(su0 * width - x),
                abs(sv0 * height - y),
                abs(su1 * width - (x + rw)),
                abs(sv1 * height - (y + rh)),
            )
            non_empty = su1 > su0 and sv1 > sv0
            if err_px <= _ATLAS_MAX_UV16_ERR_PX and non_empty:
                u0, v0, u1, v1, hw = su0, sv0, su1, sv1, True
            else:
                f_u0, f_u1 = _F32.unpack(_F32.pack(eu0))[0], _F32.unpack(_F32.pack(eu1))[0]
                f_v0, f_v1 = _F32.unpack(_F32.pack(ev0))[0], _F32.unpack(_F32.pack(ev1))[0]
                if not (f_u1 > f_u0 and f_v1 > f_v0):
                    raise ValueError(
                        f"atlas region {name!r} collapses to zero size in float32 UVs"
                    )
                u0, v0, u1, v1, hw = eu0, ev0, eu1, ev1, False
                all_snapped = False
            regions[name] = {
                "x": x, "y": y, "width": rw, "height": rh,
                "u0": u0, "v0": v0, "u1": u1, "v1": v1,
                "hardware_sprite": hw,
            }
    else:
        regions["full"] = {
            "x": 0, "y": 0, "width": width, "height": height,
            "u0": 0.0, "v0": 0.0, "u1": 1.0, "v1": 1.0,
            "hardware_sprite": True,
        }
    return {"width": width, "height": height, "uv16_snapped": all_snapped, "regions": regions}


def encode_ex(path, format="rgb565", mipmaps=False, vq=False, warn_vq=False):
    """Return (sht_bytes, palette_entries_or_None)."""
    try:
        from PIL import Image
        from PIL.Image import Resampling
    except ImportError as exc:
        raise ValueError("PNG conversion requires Pillow 9.1 or newer") from exc

    if format not in FORMATS:
        raise ValueError(f"unknown texture format {format!r}")
    if not isinstance(vq, bool):
        raise ValueError("vq must be a boolean")
    if vq and format in ("pal4", "pal8"):
        raise ValueError("palettized textures cannot use VQ compression")

    try:
        with Image.open(path, formats=["PNG"]) as source:
            width, height = source.size
            if any(n < _MIN_DIM or n > _MAX_DIM or n & (n - 1) for n in source.size):
                raise ValueError("PNG dimensions must be powers of two from 8 to 1024")
            if mipmaps and width != height:
                raise ValueError("PowerVR mipmaps require a square PNG")
            if source.is_animated:
                raise ValueError("expected a single PNG image")
            if (format not in ("rgb565", "yuv422", "bump")
                    and "transparency" in source.info
                    and source.mode == "RGB"
                    and getattr(source, "fp", None) is not None):
                pos = source.fp.tell()
                source.fp.seek(0)
                ihdr = source.fp.read(26)
                source.fp.seek(pos)
                if len(ihdr) == 26 and ihdr[12:16] == b"IHDR" and ihdr[24] == 16 and ihdr[25] == 2:
                    raise ValueError("16-bit truecolor PNG with transparency requires RGBA")
            image = _rgba(source)
    except Image.DecompressionBombError as exc:
        raise ValueError("PNG dimensions exceed the 1024 pixel limit") from exc

    if format in ("rgb565", "yuv422", "bump"):
        image.putalpha(255)

    code = _CODES[format]
    levels = width.bit_length() if mipmaps else 1
    data = bytearray()
    palette_entries = None

    if format in ("pal4", "pal8"):
        bits = 4 if format == "pal4" else 8
        palette_entries, exact_map, quantized = _build_palette(image, 1 << bits)
        for shift in reversed(range(levels)):
            level = image
            if shift:
                size = (width >> shift, height >> shift)
                level = image.resize(size, Resampling.BOX)
            pixels = _twiddle_paletted(
                level, bits, palette_entries, exact_map,
                quantized=quantized if shift == 0 else None,
            )
            if level.width == 1:
                # CLX2 places 1x1 PAL8 at 0x0b (2x2 at 0x0c) and 1x1 PAL4 at 0x15 (2x2 at 0x16).
                data.extend(pixels * (11 if bits == 8 else 21))
            data.extend(pixels)
    else:
        if format in _LAYOUTS:
            _, *fields = _LAYOUTS[format]
            channels = [_channel(*field) for field in fields]
        else:
            # 2x8-bit byte lanes for VQ distance weighting on YUV422.
            fields = [(8, 8), (8, 0), (0, 0), (0, 0)]
            channels = None

        for shift in reversed(range(levels)):
            level = image
            if shift:
                size = (width >> shift, height >> shift)
                level = image.resize(size, Resampling.BOX)
            if format == "yuv422":
                pixels = _twiddle_yuv422(level)
            elif format == "bump":
                pixels = _twiddle_bump(level)
            else:
                pixels = _twiddle(level, channels)
            if level.width == 1:
                # The 1x1 mip occupies the last texel of the first 2x2 block.
                data.extend(pixels * 3)
            data.extend(pixels)

        raw_vram = len(data) + (-len(data) % _TRANSFER_ALIGN)
        if vq:
            data = _vq(data, fields, mipmaps, fmt=format)
            vq_vram = len(data) + (-len(data) % _TRANSFER_ALIGN)
            if warn_vq and vq_vram >= raw_vram:
                print(f"note: {path}: VQ texture ({vq_vram:,} B including the 2 KiB codebook) "
                      f"is no smaller than uncompressed {format} ({raw_vram:,} B)", file=sys.stderr)

    header = _HEADER.pack(b"SHT1", width, height, code, levels, int(vq))
    return header + bytes(data) + bytes(-len(data) % _TRANSFER_ALIGN), palette_entries


def encode(path, format="rgb565", mipmaps=False, vq=False):
    """Return SHT1 bytes. RGB565, YUV422 and BUMP discard alpha before filtering."""
    blob, _ = encode_ex(path, format=format, mipmaps=mipmaps, vq=vq)
    return blob
