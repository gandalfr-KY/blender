"""Standard-library PNG and image/geometry equivalence checks."""

from dataclasses import dataclass
import hashlib
import math
from pathlib import Path
import struct
import zlib


SIGNATURE = b"\x89PNG\r\n\x1a\n"
COLOR_CHANNELS = {0: 1, 2: 3, 6: 4}
COLOR_CHUNKS = {b"gAMA": 4, b"cHRM": 32, b"sRGB": 1, b"iCCP": None}
BEFORE_IDAT = {b"bKGD", b"hIST", b"pHYs", b"sBIT", b"sPLT", b"eXIf"}
MAX_RASTER_BYTES = 256 * 1024 ** 2


@dataclass(frozen=True)
class PNG:
    width: int
    height: int
    channels: int
    pixels: bytes
    color_profile: tuple = ()


def _paeth(left, up, diagonal):
    predictor = left + up - diagonal
    distances = (abs(predictor - left), abs(predictor - up), abs(predictor - diagonal))
    return (left, up, diagonal)[distances.index(min(distances))]


def _predict(filter_type, row, previous, index, channels):
    left = row[index - channels] if index >= channels else 0
    up = previous[index]
    if filter_type == 1:
        return left
    if filter_type == 2:
        return up
    if filter_type == 3:
        return (left + up) // 2
    diagonal = previous[index - channels] if index >= channels else 0
    return _paeth(left, up, diagonal)


def _chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


def encode_png(width, height, channels, pixels, filter_type=0):
    """Encode non-interlaced 8-bit grayscale, RGB or RGBA pixels."""
    stride = width * channels
    if (
        width <= 0 or height <= 0 or len(pixels) != stride * height
        or channels not in (1, 3, 4) or filter_type not in range(5)
    ):
        raise ValueError("Invalid PNG dimensions, pixel data or filter")
    rows = bytearray()
    previous = bytes(stride)
    for start in range(0, len(pixels), stride):
        row = pixels[start:start + stride]
        rows.append(filter_type)
        if filter_type:
            rows.extend(
                (value - _predict(filter_type, row, previous, index, channels)) & 255
                for index, value in enumerate(row)
            )
        else:
            rows.extend(row)
        previous = row
    color_type = {1: 0, 3: 2, 4: 6}[channels]
    header = struct.pack(">IIBBBBB", width, height, 8, color_type, 0, 0, 0)
    return SIGNATURE + _chunk(b"IHDR", header) + _chunk(b"IDAT", zlib.compress(rows)) + _chunk(b"IEND", b"")


def decode_png(data):
    if not data.startswith(SIGNATURE):
        raise ValueError("Invalid PNG signature")
    position = len(SIGNATURE)
    header, compressed, profile = None, [], {}
    ended = palette = after_idat = False
    seen = set()
    while position + 12 <= len(data):
        length, kind = struct.unpack_from(">I4s", data, position)
        start = position + 8
        stop = start + length
        if stop + 4 > len(data):
            raise ValueError("Truncated PNG chunk")
        if not all(65 <= byte <= 90 or 97 <= byte <= 122 for byte in kind) or kind[2] & 32:
            raise ValueError("Invalid PNG chunk name")
        payload = data[start:stop]
        if zlib.crc32(kind + payload) != struct.unpack_from(">I", data, stop)[0]:
            raise ValueError("Invalid PNG chunk CRC")
        position = stop + 4
        if header is None and kind != b"IHDR":
            raise ValueError("IHDR must be the first PNG chunk")
        if compressed and kind != b"IDAT":
            after_idat = True
        if kind == b"IHDR":
            if length != 13 or header is not None:
                raise ValueError("Invalid PNG header")
            header = struct.unpack(">IIBBBBB", payload)
        elif kind == b"IDAT":
            if after_idat:
                raise ValueError("PNG IDAT chunks must be consecutive")
            compressed.append(payload)
        elif kind == b"IEND":
            if length or position != len(data):
                raise ValueError("Invalid PNG IEND or trailing data")
            ended = True
            break
        elif kind == b"PLTE":
            if palette or compressed or header[3] == 0 or not 3 <= length <= 768 or length % 3:
                raise ValueError("Invalid PNG palette")
            palette = True
        elif kind in BEFORE_IDAT:
            if compressed or (kind in seen and kind != b"sPLT") or (kind == b"sBIT" and palette):
                raise ValueError(f"Invalid PNG chunk order or duplicate {kind.decode('ascii')}")
            if kind == b"hIST" and not palette:
                raise ValueError("PNG hIST requires a preceding PLTE")
            seen.add(kind)
        elif kind in COLOR_CHUNKS:
            expected = COLOR_CHUNKS[kind]
            if palette or compressed or kind in profile or (expected is not None and length != expected):
                raise ValueError("Invalid PNG color profile chunk")
            if kind == b"sRGB" and payload[0] > 3:
                raise ValueError("Invalid PNG sRGB rendering intent")
            if kind == b"gAMA" and not any(payload):
                raise ValueError("Invalid PNG gamma")
            if kind == b"iCCP":
                name, separator, encoded = payload.partition(b"\0")
                if not separator or not 1 <= len(name) <= 79 or len(encoded) < 2 or encoded[0] != 0:
                    raise ValueError("Invalid PNG ICC profile")
            profile[kind] = payload
        elif kind in {b"tRNS", b"acTL", b"fcTL", b"fdAT", b"cICP", b"mDCV", b"cLLI"} or not kind[0] & 32:
            raise ValueError(f"Unsupported PNG chunk {kind.decode('ascii')}")
    if not header or not compressed or not ended:
        raise ValueError("Incomplete PNG")
    if b"iCCP" in profile and b"sRGB" in profile:
        raise ValueError("PNG cannot contain both iCCP and sRGB")
    width, height, depth, color, compression, filtering, interlace = header
    if not width or not height or depth != 8 or color not in COLOR_CHANNELS or any(
        (compression, filtering, interlace)
    ):
        raise ValueError("Expected non-interlaced 8-bit grayscale, RGB or RGBA PNG")
    channels = COLOR_CHANNELS[color]
    stride = width * channels
    expected = (stride + 1) * height
    if expected > MAX_RASTER_BYTES:
        raise ValueError("PNG raster exceeds decoder limit")
    decoder = zlib.decompressobj()
    rows = decoder.decompress(b"".join(compressed), expected + 1)
    if len(rows) != expected or not decoder.eof or decoder.unused_data or decoder.unconsumed_tail:
        raise ValueError("Invalid decompressed PNG length or stream")
    previous = bytes(stride)
    pixels = bytearray()
    for start in range(0, len(rows), stride + 1):
        filter_type = rows[start]
        row = bytearray(rows[start + 1:start + 1 + stride])
        if filter_type not in range(5):
            raise ValueError(f"Unsupported PNG filter {filter_type}")
        if filter_type:
            for index, value in enumerate(row):
                row[index] = (value + _predict(filter_type, row, previous, index, channels)) & 255
        pixels.extend(row)
        previous = row
    return PNG(width, height, channels, bytes(pixels), tuple(sorted(profile.items())))


@dataclass(frozen=True)
class Tolerances:
    psnr_db: float = 40.0
    ssim: float = 0.995
    max_abs_diff: int = 8
    numeric_rel: float = 1e-6
    numeric_abs: float = 1e-7
    bit_exact: bool = False


def compare_images(baseline, candidate, tolerances=Tolerances()):
    left, right = Path(baseline).read_bytes(), Path(candidate).read_bytes()
    left_hash, right_hash = (hashlib.sha256(data).hexdigest() for data in (left, right))
    result = {
        "sha256_baseline": left_hash,
        "sha256_candidate": right_hash,
        "bit_exact": left_hash == right_hash,
    }
    a = decode_png(left)
    b = a if left == right else decode_png(right)
    if (a.width, a.height, a.channels) != (b.width, b.height, b.channels):
        return result | {"equivalent": False, "reason": "Image dimensions or channel counts differ"}
    if a.color_profile != b.color_profile:
        return result | {"equivalent": False, "reason": "PNG color profile chunks differ"}
    if a.pixels == b.pixels:
        return result | {
            "equivalent": result["bit_exact"] or not tolerances.bit_exact,
            "psnr_db": None, "ssim": 1.0, "max_abs_diff": 0, "mean_abs_diff": 0.0,
        }
    maximum = total = squared = 0
    for x, y in zip(a.pixels, b.pixels):
        difference = abs(x - y)
        maximum = max(maximum, difference)
        total += difference
        squared += difference * difference
    count = len(a.pixels)
    psnr = 10 * math.log10(255 ** 2 * count / squared)
    ssim = _global_ssim(a, b)
    return result | {
        "equivalent": result["bit_exact"] if tolerances.bit_exact else (
            psnr >= tolerances.psnr_db and ssim >= tolerances.ssim
            and maximum <= tolerances.max_abs_diff
        ),
        "psnr_db": psnr,
        "ssim": ssim,
        "max_abs_diff": maximum,
        "mean_abs_diff": total / count,
    }


def _global_ssim(a, b):
    """Population-statistic SSIM per channel over the full image, averaged across channels."""
    scores = []
    c1, c2 = (0.01 * 255) ** 2, (0.03 * 255) ** 2
    count = a.width * a.height
    for channel in range(a.channels):
        left = a.pixels[channel::a.channels]
        right = b.pixels[channel::a.channels]
        mean_left, mean_right = sum(left) / count, sum(right) / count
        var_left = sum(x * x for x in left) / count - mean_left ** 2
        var_right = sum(y * y for y in right) / count - mean_right ** 2
        covariance = sum(x * y for x, y in zip(left, right)) / count - mean_left * mean_right
        scores.append(
            (2 * mean_left * mean_right + c1) * (2 * covariance + c2)
            / ((mean_left ** 2 + mean_right ** 2 + c1) * (var_left + var_right + c2))
        )
    return sum(scores) / len(scores)


def compare_numeric(baseline, candidate, tolerances=Tolerances()):
    """Return paths to differences. Counts, identifiers and hashes are exact."""
    differences = []

    def visit(left, right, path):
        if isinstance(left, dict) and isinstance(right, dict):
            for key in sorted(left.keys() | right.keys()):
                key_path = f"{path}.{key}" if path else key
                if key in left and key in right:
                    visit(left[key], right[key], key_path)
                else:
                    differences.append(key_path)
        elif isinstance(left, (list, tuple)) and isinstance(right, (list, tuple)):
            if len(left) != len(right):
                differences.append(path)
            else:
                for index, (a, b) in enumerate(zip(left, right)):
                    visit(a, b, f"{path}[{index}]")
        elif type(left) in (int, float) and type(right) in (int, float) and (
            isinstance(left, float) or isinstance(right, float)
        ):
            if not math.isclose(left, right, rel_tol=tolerances.numeric_rel, abs_tol=tolerances.numeric_abs):
                differences.append(path)
        elif type(left) is not type(right) or left != right:
            differences.append(path)

    visit(baseline, candidate, "")
    return differences
