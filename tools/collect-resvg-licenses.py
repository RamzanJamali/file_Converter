#!/usr/bin/env python3
"""Collect license texts for the resvg-capi dependency closure.

Usage:
    cargo metadata --format-version 1 --locked \
        --manifest-path <resvg-src>/crates/c-api/Cargo.toml > resvg-metadata.json
    python tools/collect-resvg-licenses.py resvg-metadata.json ^
        third_party/resvg-cargo-licenses.txt ^
        [--resvg-src <path-to-resvg-clone>] [--cargo-home <path>]

Reads cargo metadata JSON (UTF-8 or UTF-16), computes the
normal+build dependency closure of the resvg-capi package
(dev-dependencies excluded), and emits a concatenated appendix:
per crate a header "name version [SPDX license]" followed by the
crate's license text(s) found locally (workspace crate dirs and
the root of --resvg-src for workspace members; the cargo registry
src tree for registry crates). Crates whose texts are not found
locally get a placeholder pointing at their repository URL.

Stdlib only. Cargo binary expected at %USERPROFILE%\\.cargo\\bin\\cargo.exe.
"""

import argparse
import json
import pathlib
import re
import sys

MAX_TEXT = 65536  # truncate absurdly large license files with a note
FLAG_RE = re.compile(r"GPL|AGPL|LGPL|MPL|EPL|SSPL|BSL", re.IGNORECASE)
LICENSE_PREFIXES = ("license", "licence", "copying", "unlicense", "notice")


def read_metadata(path: pathlib.Path):
    raw = path.read_bytes()
    for enc in ("utf-8-sig", "utf-16", "utf-8"):
        try:
            return json.loads(raw.decode(enc))
        except (UnicodeDecodeError, json.JSONDecodeError):
            continue
    raise SystemExit(f"cannot decode metadata JSON: {path}")


def closure(meta, root_name="resvg-capi"):
    pkgs = {p["id"]: p for p in meta["packages"]}
    nodes = {n["id"]: n for n in meta["resolve"]["nodes"]}
    root_ids = [pid for pid, p in pkgs.items() if p["name"] == root_name]
    if not root_ids:
        raise SystemExit(f"package {root_name} not in metadata")
    root_id = meta["resolve"].get("root") or root_ids[0]

    def deps_of(nid):
        node = nodes[nid]
        kinds = {}
        for d in node.get("deps", []):
            kinds[d.get("pkg") or d.get("dep")] = d.get("dep_kinds", [])
        out = []
        for dep_id in node.get("dependencies", []):
            dk = kinds.get(dep_id, [])
            if not dk or any(k.get("kind") != "dev" for k in dk):
                out.append(dep_id)
        return out

    seen = set()
    stack = [root_id]
    while stack:
        cur = stack.pop()
        if cur in seen:
            continue
        seen.add(cur)
        stack.extend(deps_of(cur))
    crates = [pkgs[i] for i in seen if pkgs[i]["name"] != root_name]
    crates.sort(key=lambda p: (p["name"], p["version"]))
    return crates


def license_files_in(directory: pathlib.Path):
    if not directory.is_dir():
        return []
    out = []
    for f in sorted(directory.iterdir()):
        if f.is_file() and f.name.lower().startswith(LICENSE_PREFIXES):
            out.append(f)
    return out


def collect_texts(pkg, cargo_home, workspace_root):
    """Yield (filename, text) license files for one crate package."""
    manifest = pathlib.Path(pkg.get("manifest_path", ""))
    dirs = []
    if manifest.parent.is_dir():
        dirs.append(manifest.parent)
    source = pkg.get("source") or ""
    if source.startswith("registry+"):
        base = cargo_home / "registry" / "src"
        if base.is_dir():
            for cand in sorted(base.glob(f"{pkg['name']}-{pkg['version']}")):
                dirs.append(cand)
    if workspace_root is not None and not source:
        dirs.append(workspace_root)
    seen_names = set()
    for d in dirs:
        for f in license_files_in(d):
            if f.name in seen_names:
                continue
            seen_names.add(f.name)
            try:
                text = f.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            if len(text) > MAX_TEXT:
                text = text[:MAX_TEXT] + "\n[truncated by collect-resvg-licenses.py]\n"
            yield f.name, text


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("metadata_json")
    ap.add_argument("output_txt")
    ap.add_argument("--resvg-src", default=None,
                    help="resvg clone root (for workspace crate licenses)")
    ap.add_argument("--cargo-home", default=None,
                    help="cargo home (default: %USERPROFILE%\\.cargo)")
    args = ap.parse_args(argv)

    meta = read_metadata(pathlib.Path(args.metadata_json))
    cargo_home = pathlib.Path(args.cargo_home) if args.cargo_home else (
        pathlib.Path.home() / ".cargo")
    workspace_root = None
    if args.resvg_src:
        ws = pathlib.Path(args.resvg_src)
        if ws.is_dir():
            workspace_root = ws
    elif meta.get("workspace_root"):
        workspace_root = pathlib.Path(meta["workspace_root"])

    crates = closure(meta)
    sep = "=" * 80
    lines = []
    lines.append("resvg-capi dependency closure license texts")
    lines.append("Generated by tools/collect-resvg-licenses.py from")
    lines.append("`cargo metadata` of the pinned resvg v0.51.0 workspace")
    lines.append("(crates/c-api). Normal+build dependencies only; the")
    lines.append("resvg-capi package itself is covered by the resvg section")
    lines.append("in LICENSES (Apache-2.0 OR MIT).")
    lines.append("")

    missing = []
    flagged = []
    for pkg in crates:
        lic = pkg.get("license") or "Unknown (no license field)"
        lines.append(sep)
        lines.append(f"{pkg['name']} {pkg['version']} [{lic}]")
        repo = pkg.get("repository") or ""
        if repo:
            lines.append(f"repository: {repo}")
        authors = pkg.get("authors") or []
        if authors:
            lines.append("authors: " + ", ".join(authors))
        lines.append(sep)
        lines.append("")
        texts = list(collect_texts(pkg, cargo_home, workspace_root))
        if not texts:
            missing.append((pkg["name"], pkg["version"], repo))
            lines.append("[license text not found locally"
                         + (f"; see {repo}" if repo else "") + "]")
        for fname, text in texts:
            lines.append(f"-- {fname} --")
            lines.append(text.rstrip())
            lines.append("")
        if FLAG_RE.search(pkg.get("license") or "") or not pkg.get("license"):
            flagged.append((pkg["name"], pkg["version"], pkg.get("license")))
        lines.append("")

    out_path = pathlib.Path(args.output_txt)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    print(f"crates: {len(crates)}")
    print(f"unique licenses: {sorted({(p.get('license') or 'Unknown') for p in crates})}")
    print(f"missing texts: {len(missing)}")
    for m in missing:
        print(f"  MISSING {m[0]} {m[1]} repo={m[2]}")
    print(f"flagged (copyleft/unknown): {len(flagged)}")
    for f in flagged:
        print(f"  FLAGGED {f[0]} {f[1]} license={f[2]!r}")
    print(f"wrote {out_path} ({out_path.stat().st_size} bytes)")
    return 1 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
