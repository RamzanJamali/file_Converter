#!/usr/bin/env python3
"""Render assets/icon/file-converter.svg to PNGs and assemble the ICO.

Usage:
    python tools/make-icon.py [--svg PATH] [--out-ico PATH]
                              [--out-256 PATH] [--preview-dir DIR]
                              [--resvg-dll PATH] [--resvg-cli PATH]

Outputs (defaults relative to the repository root):
    assets/fileconverter.ico       multi-resolution ICO (16..256)
    assets/icon/icon-256.png       256x256 PNG of the artwork

Rendering backend priority:
    1. cairosvg, if importable (its PNG bytes are used as-is).
    2. resvg shared library via ctypes, searched in order:
       $RESVG_DLL, --resvg-dll, %USERPROFILE%\\spike-src\\resvg-target\\
       *\\release\\resvg.dll, then PATH. Uses the resvg C API
       (options_create / parse_tree_from_data / get_image_size /
       render / tree_destroy / options_destroy); the premultiplied
       RGBA buffer is un-premultiplied before encoding.
    3. resvg CLI executable (PATH or --resvg-cli), scaled with
       -w/-h.

PNG encoding for backends 2-3 is pure stdlib (zlib + struct,
8-bit RGBA, filter-0 rows, fixed compression level, no time
chunks), so output bytes are deterministic for a given input.

Stdlib only -- no third-party Python packages required.
"""

import argparse
import ctypes
import glob
import os
import pathlib
import shutil
import struct
import subprocess
import sys
import zlib

REPO = pathlib.Path(__file__).resolve().parent.parent
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]


# ---------------------------------------------------------------- PNG encode

def png_encode_rgba(width, height, rgba):
    """8-bit RGBA PNG bytes (filter 0 rows, zlib level 9)."""
    def chunk(tag, data):
        c = struct.pack(">I", len(data)) + tag + data
        return c + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    stride = width * 4
    raw = bytearray()
    for y in range(height):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]
    idat = zlib.compress(bytes(raw), 9)
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def unpremultiply(rgba):
    out = bytearray(len(rgba))
    for i in range(0, len(rgba), 4):
        a = rgba[i + 3]
        if a == 0:
            continue
        if a == 255:
            out[i:i + 4] = rgba[i:i + 4]
        else:
            out[i] = min(255, (rgba[i] * 255 + a // 2) // a)
            out[i + 1] = min(255, (rgba[i + 1] * 255 + a // 2) // a)
            out[i + 2] = min(255, (rgba[i + 2] * 255 + a // 2) // a)
            out[i + 3] = a
    return bytes(out)


# ------------------------------------------------------------------- backends

def render_via_cairosvg(svg_bytes, size):
    import cairosvg  # optional; ImportError handled by caller

    return cairosvg.svg2png(bytestring=svg_bytes, output_width=size, output_height=size)


class ResvgSize(ctypes.Structure):
    _fields_ = [("width", ctypes.c_float), ("height", ctypes.c_float)]


class ResvgTransform(ctypes.Structure):
    _fields_ = [(n, ctypes.c_float) for n in "abcdef"]


def find_resvg_dll(explicit):
    candidates = []
    if explicit:
        candidates.append(explicit)
    env = os.environ.get("RESVG_DLL")
    if env:
        candidates.append(env)
    home = pathlib.Path.home()
    candidates += sorted(glob.glob(str(
        home / "spike-src" / "resvg-target" / "*" / "release" / "resvg.dll")))
    for cand in candidates:
        if cand and pathlib.Path(cand).is_file():
            return cand
    try:
        return ctypes.util.find_library("resvg")  # type: ignore[attr-defined]
    except Exception:
        return None


def render_via_dll(dll_path, svg_bytes, size):
    lib = ctypes.CDLL(dll_path)
    lib.resvg_options_create.restype = ctypes.c_void_p
    lib.resvg_options_destroy.argtypes = [ctypes.c_void_p]
    lib.resvg_options_set_dpi.argtypes = [ctypes.c_void_p, ctypes.c_float]
    lib.resvg_parse_tree_from_data.argtypes = [
        ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_void_p)]
    lib.resvg_parse_tree_from_data.restype = ctypes.c_int32
    lib.resvg_get_image_size.argtypes = [ctypes.c_void_p]
    lib.resvg_get_image_size.restype = ResvgSize
    lib.resvg_render.argtypes = [
        ctypes.c_void_p, ResvgTransform, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.c_char_p]
    lib.resvg_tree_destroy.argtypes = [ctypes.c_void_p]

    options = lib.resvg_options_create()
    if not options:
        raise RuntimeError("resvg_options_create failed")
    try:
        lib.resvg_options_set_dpi(options, 72.0)
        tree = ctypes.c_void_p(None)
        rc = lib.resvg_parse_tree_from_data(
            svg_bytes, len(svg_bytes), options, ctypes.byref(tree))
        if rc != 0 or not tree:
            raise RuntimeError(f"resvg_parse_tree_from_data rc={rc}")
        try:
            native = lib.resvg_get_image_size(tree)
            scale = size / float(native.width) if native.width > 0 else 1.0
            buf = ctypes.create_string_buffer(size * size * 4)
            transform = ResvgTransform(scale, 0.0, 0.0, scale, 0.0, 0.0)
            lib.resvg_render(tree, transform, size, size, buf)
            rgba = unpremultiply(buf.raw)
        finally:
            lib.resvg_tree_destroy(tree)
    finally:
        lib.resvg_options_destroy(options)
    return png_encode_rgba(size, size, rgba)


def render_via_cli(cli, svg_path, size, tmp_png):
    subprocess.run([cli, "-w", str(size), "-h", str(size), str(svg_path),
                    "-o", str(tmp_png)], check=True, capture_output=True)
    return pathlib.Path(tmp_png).read_bytes()


def render_all(svg_path, args):
    svg_bytes = svg_path.read_bytes()
    # Backend 1: cairosvg
    try:
        import cairosvg  # noqa: F401
        print("backend: cairosvg")
        return {s: render_via_cairosvg(svg_bytes, s) for s in SIZES}
    except ImportError:
        pass
    # Backend 2: resvg shared library via ctypes
    dll = find_resvg_dll(args.resvg_dll)
    if dll:
        print(f"backend: resvg DLL ({dll})")
        return {s: render_via_dll(dll, svg_bytes, s) for s in SIZES}
    # Backend 3: resvg CLI
    cli = args.resvg_cli or shutil.which("resvg")
    if cli:
        print(f"backend: resvg CLI ({cli})")
        import tempfile
        out = {}
        with tempfile.TemporaryDirectory() as td:
            tmp = pathlib.Path(td) / "one.png"
            for s in SIZES:
                out[s] = render_via_cli(cli, svg_path, s, tmp)
        return out
    raise SystemExit(
        "no rendering backend available: install cairosvg, provide resvg.dll "
        "(--resvg-dll / $RESVG_DLL / spike-src glob / PATH), or put the resvg "
        "CLI on PATH (or pass --resvg-cli)")


def assemble_ico(png_by_size):
    entries = []
    blob = bytearray()
    header = struct.pack("<HHH", 0, 1, len(SIZES))
    offset = len(header) + 16 * len(SIZES)
    for s in SIZES:
        data = png_by_size[s]
        dim = 0 if s >= 256 else s
        entries.append(struct.pack(
            "<BBBBHHII", dim, dim, 0, 0, 1, 32, len(data), offset))
        blob += data
        offset += len(data)
    return header + b"".join(entries) + bytes(blob)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--svg", default=str(REPO / "assets" / "icon" / "file-converter.svg"))
    ap.add_argument("--out-ico", default=str(REPO / "assets" / "fileconverter.ico"))
    ap.add_argument("--out-256", default=str(REPO / "assets" / "icon" / "icon-256.png"))
    ap.add_argument("--preview-dir", default=None,
                    help="also write icon-<size>.png previews to this directory")
    ap.add_argument("--resvg-dll", default=None)
    ap.add_argument("--resvg-cli", default=None)
    args = ap.parse_args(argv)

    svg_path = pathlib.Path(args.svg)
    if not svg_path.is_file():
        raise SystemExit(f"SVG not found: {svg_path}")
    pngs = render_all(svg_path, args)

    ico_path = pathlib.Path(args.out_ico)
    ico_path.parent.mkdir(parents=True, exist_ok=True)
    ico_path.write_bytes(assemble_ico(pngs))
    out256 = pathlib.Path(args.out_256)
    out256.parent.mkdir(parents=True, exist_ok=True)
    out256.write_bytes(pngs[256])
    if args.preview_dir:
        pd = pathlib.Path(args.preview_dir)
        pd.mkdir(parents=True, exist_ok=True)
        for s, data in pngs.items():
            (pd / f"icon-{s}.png").write_bytes(data)
    print(f"wrote {ico_path} ({ico_path.stat().st_size} bytes)")
    print(f"wrote {out256} ({out256.stat().st_size} bytes)")
    print("sizes:", ", ".join(str(s) for s in SIZES))
    return 0


if __name__ == "__main__":
    sys.exit(main())
