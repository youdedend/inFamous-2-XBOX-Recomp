#!/usr/bin/env python3
"""Refresh the exact asset byte/hash table without changing asset contents."""
from pathlib import Path
import hashlib

ROOT = Path(__file__).resolve().parents[1]
ASSETS = ROOT / "xbox/Assets"
PROVENANCE = ASSETS / "ASSET_PROVENANCE.md"


def description(rel: str) -> str:
    if rel.startswith("fonts/Cinzel"):
        return "SIL OFL 1.1; Google Fonts Cinzel; pinned bundle"
    if rel.startswith("fonts/SourceSans3"):
        return "SIL OFL 1.1; Google Fonts Source Sans 3; pinned bundle"
    if rel.startswith("fonts/Amiri"):
        return "SIL OFL 1.1; Amiri Project Authors 1.003; pinned bundle"
    if rel.startswith("fonts/NotoSansArabic"):
        return "SIL OFL 1.1; Noto Project Authors; pinned bundle"
    if rel == "licenses/IF2-Original-CC0.txt":
        return "Original artwork dedication; CC0 1.0"
    if rel.startswith("licenses/"):
        return "Upstream license text preserved verbatim"
    if rel.startswith("icons/"):
        return "CC0 1.0; Kenney Input Prompts 1.5A Xbox Series; pinned bundle"
    if rel == "generate_assets.py" or rel.startswith("ui/") or rel.endswith(".png"):
        return "Original procedural artwork; CC0 1.0; generate_assets.py"
    return "Bundled UI asset; see accompanying license"


def main() -> None:
    old = PROVENANCE.read_text(encoding="utf-8")
    header = old.split("## Exact file hashes", 1)[0]
    footer = "## Procedural generation" + old.split("## Procedural generation", 1)[1]
    lines = [header.rstrip(), "", "## Exact file hashes", "",
             "| File | Bytes | SHA-256 | License / origin |", "|---|---:|---|---|"]
    for path in sorted(ASSETS.rglob("*")):
        if not path.is_file() or path == PROVENANCE or "__pycache__" in path.parts:
            continue
        rel = path.relative_to(ASSETS).as_posix()
        data = path.read_bytes()
        lines.append(f"| `{rel}` | {len(data)} | `{hashlib.sha256(data).hexdigest()}` | {description(rel)} |")
    PROVENANCE.write_text("\n".join(lines) + "\n\n" + footer.lstrip(), encoding="utf-8")
    print(f"updated {PROVENANCE.relative_to(ROOT)}")


if __name__ == "__main__":
    main()
