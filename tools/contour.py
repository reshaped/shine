"""Bake directed face adjacency for closed shadow strip meshes."""

MAX_POINTS = 32
MAX_FACES = 64


def compile_contour(points, words, strip_count):
    """Return (a, b, c, cb, ba, ac) tuples with opposite-face indices.

    Every directed edge must occur exactly once in each direction. Retain
    source order for cap and silhouette emission.
    Return None to select ordinary volume construction for other topologies.
    """
    if not 0 < points <= MAX_POINTS or strip_count <= 0:
        return None
    triangles = []
    owners = {}
    at = 0
    for _ in range(strip_count):
        if at >= len(words):
            return None
        signed = words[at]
        count = abs(signed)
        at += 1
        if not 3 <= count <= len(words) - at or len(triangles) + count - 2 > MAX_FACES:
            return None
        for first in range(count - 2):
            a, b, c = words[at+first:at+first+3]
            # Adjacent strip triangles reverse winding. A negative count
            # also reverses the first triangle, so the two flips can cancel.
            if (signed < 0) ^ bool(first & 1):
                b, c = c, b
            if min(a, b, c) < 0 or max(a, b, c) >= points or len({a, b, c}) != 3:
                return None
            for pair in ((a, b), (b, c), (c, a)):
                if pair in owners:
                    return None
                owners[pair] = len(triangles)
            triangles.append((a, b, c))
        at += count
    if len(words) - at > 1 or any((b, a) not in owners for a, b in owners):
        return None

    return tuple((a, b, c, owners[c, b], owners[b, a], owners[a, c])
                 for a, b, c in triangles)
