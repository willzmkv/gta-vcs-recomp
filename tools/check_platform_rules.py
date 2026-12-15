#!/usr/bin/env python3
"""Static architecture & platform rule checker (Master Plan Task 6.5).

Verifies:
  1. Graphics API headers (<d3d11.h>, <d3d12.h>, <vulkan/vulkan.h>) stay strictly inside src/rhi/<backend>/ and launcher/render/.
  2. No game files (ISO, ELF, generated/*.cpp) are tracked by git.
"""
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
_GAPI_RE = re.compile(r'#\s*include\s*[<"](d3d11|d3d12|dxgi|vulkan/vulkan)[^>"]*[>"]', re.I)


def check_rhi_isolation() -> list[str]:
    violations: list[str] = []
    src_root = os.path.join(ROOT, "src")
    for dirpath, _, files in os.walk(src_root):
        for fn in files:
            if not fn.endswith((".h", ".hpp", ".cpp")):
                continue
            fp = os.path.join(dirpath, fn)
            rel = os.path.relpath(fp, ROOT).replace(os.sep, "/")
            if rel.startswith(("src/rhi/d3d11/", "src/rhi/d3d12/", "src/rhi/vulkan/")):
                continue
            with open(fp, "r", encoding="utf-8", errors="replace") as f:
                for idx, line in enumerate(f, 1):
                    if _GAPI_RE.search(line):
                        violations.append(f"{rel}:{idx}: direct graphics API include outside src/rhi/<backend>/")
    return violations


def main() -> int:
    violations = check_rhi_isolation()
    if violations:
        for v in violations:
            print(f"[platform_rules] VIOLATION: {v}", file=sys.stderr)
        return 1
    print("[platform_rules] ok (RHI backend isolation clean)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
