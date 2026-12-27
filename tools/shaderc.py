#!/usr/bin/env python3
"""Compile and validate every VCS shader (game + launcher) across DXBC and SPIR-V (Master Plan Task 6.4).

    python tools/shaderc.py --list
    python tools/shaderc.py --check [--backend dxbc,spirv] [--only WORD] [-j N]
    python tools/shaderc.py --compare BUILD_DIR
"""
import argparse
import concurrent.futures
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RENDER_CMAKE = os.path.join(ROOT, "src", "render", "CMakeLists.txt")
LAUNCHER_UI = os.path.join(ROOT, "launcher", "render", "d3d11", "ui.hlsl")
IS_WINDOWS = sys.platform == "win32"


class Shader:
    def __init__(self, source, entry, profile, name, header, defines, group="render"):
        self.source = source
        self.entry = entry
        self.profile = profile
        self.name = name
        self.header = header
        self.defines = list(defines)
        self.group = group
        if profile.startswith("vs"):
            self.stage = "vert"
        elif profile.startswith("cs"):
            self.stage = "comp"
        else:
            self.stage = "frag"

    def label(self):
        rel = os.path.relpath(self.source, ROOT).replace(os.sep, "/")
        return f"{self.group} {rel} {self.entry} ({self.profile})" + ("".join(" " + d for d in self.defines))


def _strip_comments(text: str) -> str:
    return "\n".join(line.split("#", 1)[0] for line in text.splitlines())


def render_shaders(cmake_path: str = RENDER_CMAKE) -> list[Shader]:
    with open(cmake_path, encoding="utf-8") as f:
        text = _strip_comments(f.read())
    base = os.path.dirname(cmake_path)
    out: list[Shader] = []
    pos = 0
    loop_re = re.compile(r"foreach\(\s*(\w+)\s+RANGE\s+(\d+)\s+(\d+)\s*\)(.*?)endforeach\(\s*\)", re.S)
    call_re = re.compile(r"(?<![\w])vcs_shader\(([^)]*)\)")

    def parse_calls(body: str, env: dict[str, int]) -> None:
        for m in call_re.finditer(body):
            args = m.group(1).split()
            for var, val in env.items():
                args = [a.replace(f"${{{var}}}", str(val)) for a in args]
            if len(args) < 5 or any("${" in a for a in args):
                continue
            src, entry, profile, name, header = args[:5]
            defines = []
            i = 5
            while i < len(args):
                if args[i] in ("STAGE", "SM"):
                    i += 2
                    continue
                defines.append(args[i])
                i += 1
            out.append(Shader(os.path.join(base, src), entry, profile, name, header, defines))

    for m in loop_re.finditer(text):
        parse_calls(text[pos:m.start()], {})
        for v in range(int(m.group(2)), int(m.group(3)) + 1):
            parse_calls(m.group(4), {m.group(1): v})
        pos = m.end()
    parse_calls(text[pos:], {})
    return out


def launcher_shaders() -> list[Shader]:
    return [
        Shader(LAUNCHER_UI, "vs_main", "vs_4_0", "g_ui_vs", "ui_vs.h", [], group="launcher"),
        Shader(LAUNCHER_UI, "ps_main", "ps_4_0", "g_ui_ps", "ui_ps.h", [], group="launcher"),
    ]


def all_shaders() -> list[Shader]:
    return render_shaders() + launcher_shaders()


def find_glslang() -> str | None:
    if env := os.environ.get("VCS_GLSLANG"):
        return env
    for cand in ("glslangValidator", "glslang"):
        if p := shutil.which(cand):
            return p
    if sdk := os.environ.get("VULKAN_SDK"):
        for cand in ("glslangValidator.exe", "glslangValidator"):
            p = os.path.join(sdk, "bin", cand)
            if os.path.isfile(p):
                return p
    return None


def find_spirv_val() -> str | None:
    if env := os.environ.get("VCS_SPIRV_VAL"):
        return env
    if p := shutil.which("spirv-val"):
        return p
    if sdk := os.environ.get("VULKAN_SDK"):
        for cand in ("spirv-val.exe", "spirv-val"):
            p = os.path.join(sdk, "bin", cand)
            if os.path.isfile(p):
                return p
    return None


def compile_one(shader: Shader, backend: str, out_dir: str, glslang: str | None, spirv_val: str | None) -> tuple[bool, str]:
    out_file = os.path.join(out_dir, backend, shader.header)
    os.makedirs(os.path.dirname(out_file), exist_ok=True)
    def_args = []
    for d in shader.defines:
        def_args += ["-D", d]
    if backend == "dxbc":
        if not IS_WINDOWS:
            return True, "skipped (non-Windows)"
        cmd = [sys.executable, "-I", os.path.join(ROOT, "tools", "hlsl_dxbc.py"),
               "--profile", shader.profile, "--entry", shader.entry,
               "--name", shader.name, "--out", out_file] + def_args + [shader.source]
    else:
        if not glslang:
            return True, "skipped (no glslangValidator)"
        cmd = [sys.executable, "-I", os.path.join(ROOT, "tools", "hlsl_spirv.py"),
               "--glslang", glslang, "--stage", shader.stage, "--entry", shader.entry,
               "--name", shader.name + "_spv", "--out", out_file] + def_args + [shader.source]
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        return False, (proc.stderr or proc.stdout).strip()
    if backend == "spirv" and spirv_val:
        # Extract raw uint32 words from the generated header to validate with spirv-val.
        txt = open(out_file, encoding="utf-8").read()
        words = [int(w, 0) for w in re.findall(r"0x[0-9a-fA-F]+", txt)]
        if words:
            spv_bin = out_file + ".spv"
            with open(spv_bin, "wb") as f:
                for w in words:
                    f.write(w.to_bytes(4, "little"))
            val = subprocess.run([spirv_val, "--target-env", "vulkan1.2", spv_bin], capture_output=True, text=True)
            os.remove(spv_bin)
            if val.returncode != 0:
                return False, "spirv-val: " + (val.stderr or val.stdout).strip()
    return True, out_file


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--compare", help="Compare compiled headers against a CMake build directory")
    ap.add_argument("--backend", default="dxbc,spirv")
    ap.add_argument("--only", default="")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()

    shaders = all_shaders()
    if a.only:
        shaders = [s for s in shaders if a.only.lower() in s.label().lower()]
    if a.list:
        for s in shaders:
            print(s.label())
        print(f"[shaderc] {len(shaders)} shader entries")
        return 0

    backends = [b.strip() for b in a.backend.split(",") if b.strip() in ("dxbc", "spirv")]
    glslang = find_glslang()
    spirv_val = find_spirv_val()
    failures = 0
    with tempfile.TemporaryDirectory(prefix="vcs_shaderc_") as tmp:
        jobs = [(s, b) for s in shaders for b in backends]
        with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, a.j)) as pool:
            futs = {pool.submit(compile_one, s, b, tmp, glslang, spirv_val): (s, b) for s, b in jobs}
            for fut in concurrent.futures.as_completed(futs):
                s, b = futs[fut]
                ok, info = fut.result()
                if not ok:
                    print(f"[shaderc] FAIL [{b}] {s.label()}: {info}", file=sys.stderr)
                    failures += 1
                elif a.compare and os.path.isfile(info):
                    build_hdr = os.path.join(a.compare, "src", "render", "shaders", b, s.header)
                    if os.path.isfile(build_hdr):
                        if open(info, "rb").read() != open(build_hdr, "rb").read():
                            print(f"[shaderc] DIFF [{b}] {s.header} differs from {build_hdr}", file=sys.stderr)
                            failures += 1
    if failures:
        print(f"[shaderc] FAILED ({failures} error(s))", file=sys.stderr)
        return 1
    print(f"[shaderc] ok ({len(shaders)} shaders x {backends}, glslang={'yes' if glslang else 'no'}, spirv-val={'yes' if spirv_val else 'no'})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
