#!/usr/bin/env python3
"""HLSL -> SPIR-V for the Vulkan RHI backend (src/render/CMakeLists.txt runs it at build time) and the launcher's
Vulkan renderer (launcher/CMakeLists.txt). Standard library only.

    python tools/hlsl_spirv.py --glslang PATH --stage vert|frag|comp --entry vs_main --name kGsDrawVS_spv
                               --out gs_draw_vs.spv.h [-D NAME=VALUE ...] [--target-env vulkan1.1] SOURCE.hlsl

The same HLSL as fxc's DXBC (one source, docs/NATIVE_RENDERER.md). glslang compiles it; bindings follow the D3D
registers (src/rhi/vulkan/rhi_vulkan.cpp has the layout): cbuffer bN -> N, Texture2D tN -> 16 + N, SamplerState
sN -> 32 + N, StructuredBuffer/ByteAddressBuffer (tN/uN) -> 40 + N (u0..u3 -> 40..43, t8..t11 -> 48..51),
RWTexture2D uN -> 48 + N (u8..u11 -> 56..59), in Set 0 or Set 1. Set 1 descriptor array accesses with dynamic indices
are decorated with OpDecorate NonUniform.

Dual-source blending: D3D11 takes SV_Target1 as the second source of target 0; Vulkan wants Location 0 Index 1, and
glslang ignores [[vk::index(1)]] in HLSL. The output variable `@entryPointOutput.blend` (PSOut.blend in gs_draw.hlsl)
is moved to Location 0 Index 1 here.

VCS_SPIRV=1 is defined for the HLSL (Vulkan-only parts: the point size).

The header holds `static const unsigned char <name>[]` (the words little-endian, as the device reads them).
"""
import argparse
import os
import struct
import subprocess
import sys
import tempfile

SPIRV_MAGIC = 0x07230203
OP_NAME = 5
OP_EXTENSION = 10
OP_CAPABILITY = 17
OP_TYPE_ARRAY = 28
OP_TYPE_RUNTIME_ARRAY = 29
OP_TYPE_POINTER = 32
CONST_OPS = frozenset((41, 42, 43, 44, 45, 46, 48, 49, 50, 51, 52))
OP_VARIABLE = 59
OP_LOAD = 61
OP_ACCESS_CHAIN = 65
OP_IN_BOUNDS_ACCESS_CHAIN = 66
OP_DECORATE = 71
OP_COPY_OBJECT = 83
OP_SAMPLED_IMAGE = 86
DECORATION_LOCATION = 30
DECORATION_INDEX = 32
DECORATION_DESCRIPTOR_SET = 34
DECORATION_NON_UNIFORM = 5300
CAP_SHADER_NON_UNIFORM = 5301
CAP_SAMPLED_IMAGE_ARRAY_NON_UNIFORM_INDEXING = 5307
STORAGE_CLASS_UNIFORM_CONSTANT = 0
DUAL_SOURCE_OUTPUT = "@entryPointOutput.blend"


def words_of(data):
    if len(data) % 4:
        raise ValueError("SPIR-V size is not a whole number of words")
    words = list(struct.unpack("<%dI" % (len(data) // 4), data))
    if words[0] != SPIRV_MAGIC:
        raise ValueError("not SPIR-V (magic %08x)" % words[0])
    return words


def instructions(words):
    """(position, opcode, word count) of each instruction after the 5-word header."""
    pos = 5
    while pos < len(words):
        count, opcode = words[pos] >> 16, words[pos] & 0xFFFF
        if count == 0:
            raise ValueError("SPIR-V instruction with no words at %d" % pos)
        yield pos, opcode, count
        pos += count


def literal_string(words, start, end):
    raw = struct.pack("<%dI" % (end - start), *words[start:end])
    return raw.split(b"\0", 1)[0].decode("utf-8", "replace")


def patch_dual_source(words):
    """Moves the second colour output to Location 0 Index 1. Returns the patched words (unchanged without one)."""
    target = None
    for pos, opcode, count in instructions(words):
        if opcode == OP_NAME and literal_string(words, pos + 2, pos + count) == DUAL_SOURCE_OUTPUT:
            target = words[pos + 1]
            break
    if target is None:
        return words
    for pos, opcode, count in instructions(words):
        if opcode == OP_DECORATE and count == 4 and words[pos + 1] == target and words[pos + 2] == DECORATION_LOCATION:
            words = list(words)
            words[pos + 3] = 0
            index = [(4 << 16) | OP_DECORATE, target, DECORATION_INDEX, 1]
            return words[:pos + count] + index + words[pos + count:]
    raise ValueError(DUAL_SOURCE_OUTPUT + " has no Location decoration")


def patch_nonuniform_indexing(words):
    """Decorate Set 1 descriptor array AccessChains, loads, SampledImage combines, copies, and
    non-constant indices with OpDecorate <id> NonUniform (SPV_EXT_descriptor_indexing / SPIR-V 1.5+)."""
    if len(words) < 5 or words[0] != SPIRV_MAGIC:
        return words

    arr_types, ptr_to_arr, const_ids = set(), set(), set()
    var_desc_set, set1_vars, already_decorated = {}, set(), set()
    nonuniform_ac, nonuniform_loads, nonuniform_targets = set(), set(), set()
    has_ext = has_cap_nu = has_cap_si = False
    first_non_cap_pos = first_non_ext_pos = first_dec_pos = None

    for pos, op, wc in instructions(words):
        if op != OP_CAPABILITY and first_non_cap_pos is None:
            first_non_cap_pos = pos
        if op not in (OP_CAPABILITY, OP_EXTENSION) and first_non_ext_pos is None:
            first_non_ext_pos = pos
        if op == OP_EXTENSION and wc > 1:
            if literal_string(words, pos + 1, pos + wc) == "SPV_EXT_descriptor_indexing":
                has_ext = True
        elif op == OP_CAPABILITY and wc >= 2:
            if words[pos + 1] == CAP_SHADER_NON_UNIFORM:
                has_cap_nu = True
            elif words[pos + 1] == CAP_SAMPLED_IMAGE_ARRAY_NON_UNIFORM_INDEXING:
                has_cap_si = True
        elif op in (OP_TYPE_ARRAY, OP_TYPE_RUNTIME_ARRAY) and wc >= 2:
            arr_types.add(words[pos + 1])
        elif op == OP_TYPE_POINTER and wc >= 4:
            if words[pos + 2] == STORAGE_CLASS_UNIFORM_CONSTANT and words[pos + 3] in arr_types:
                ptr_to_arr.add(words[pos + 1])
        elif op in CONST_OPS and wc >= 3:
            const_ids.add(words[pos + 2])
        elif op == OP_DECORATE and wc >= 3:
            if first_dec_pos is None:
                first_dec_pos = pos
            if words[pos + 2] == DECORATION_DESCRIPTOR_SET and wc >= 4:
                var_desc_set[words[pos + 1]] = words[pos + 3]
            elif words[pos + 2] == DECORATION_NON_UNIFORM:
                already_decorated.add(words[pos + 1])
        elif op == OP_VARIABLE and wc >= 4:
            if var_desc_set.get(words[pos + 2]) == 1 and words[pos + 1] in ptr_to_arr:
                set1_vars.add(words[pos + 2])
        elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and wc >= 5:
            if words[pos + 3] in set1_vars:
                dyn_indices = [idx for idx in words[pos + 4 : pos + wc] if idx not in const_ids]
                if dyn_indices:
                    nonuniform_ac.add(words[pos + 2])
                    nonuniform_targets.add(words[pos + 2])
                    nonuniform_targets.update(dyn_indices)
        elif op == OP_LOAD and wc >= 4:
            if words[pos + 3] in nonuniform_ac:
                nonuniform_loads.add(words[pos + 2])
                nonuniform_targets.add(words[pos + 2])
        elif op == OP_SAMPLED_IMAGE and wc >= 5:
            if words[pos + 3] in nonuniform_loads or words[pos + 4] in nonuniform_loads:
                nonuniform_loads.add(words[pos + 2])
                nonuniform_targets.add(words[pos + 2])
        elif op == OP_COPY_OBJECT and wc >= 4:
            if words[pos + 3] in nonuniform_ac:
                nonuniform_ac.add(words[pos + 2])
                nonuniform_targets.add(words[pos + 2])
            elif words[pos + 3] in nonuniform_loads:
                nonuniform_loads.add(words[pos + 2])
                nonuniform_targets.add(words[pos + 2])

    dec_words = []
    for tid in sorted(nonuniform_targets):
        if tid not in already_decorated:
            dec_words += [(3 << 16) | OP_DECORATE, tid, DECORATION_NON_UNIFORM]
            already_decorated.add(tid)
    if not dec_words or first_dec_pos is None:
        return words

    cap_words = []
    if not has_cap_nu:
        cap_words += [(2 << 16) | OP_CAPABILITY, CAP_SHADER_NON_UNIFORM]
    if not has_cap_si:
        cap_words += [(2 << 16) | OP_CAPABILITY, CAP_SAMPLED_IMAGE_ARRAY_NON_UNIFORM_INDEXING]
    ext_words = []
    if words[1] < 0x00010500 and not has_ext:
        b = b"SPV_EXT_descriptor_indexing\x00"
        b += b"\x00" * ((4 - len(b) % 4) % 4)
        ext_words = [((1 + len(b) // 4) << 16) | OP_EXTENSION] + [
            int.from_bytes(b[k : k + 4], "little") for k in range(0, len(b), 4)
        ]

    cap_insert = first_non_cap_pos if first_non_cap_pos is not None else first_dec_pos
    ext_insert = first_non_ext_pos if first_non_ext_pos is not None else first_dec_pos
    return (
        words[:cap_insert]
        + cap_words
        + words[cap_insert:ext_insert]
        + ext_words
        + words[ext_insert:first_dec_pos]
        + dec_words
        + words[first_dec_pos:]
    )


def write_header(path, name, words, source):
    data = struct.pack("<%dI" % len(words), *words)
    lines = ["// Generated by tools/hlsl_spirv.py from %s - do not edit." % os.path.basename(source),
             "#pragma once", "static const unsigned char %s[] = {" % name]
    for i in range(0, len(data), 24):
        lines.append("    " + ", ".join("0x%02x" % b for b in data[i:i + 24]) + ",")
    lines.append("};")
    tmp = path + ".tmp"
    with open(tmp, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    os.replace(tmp, path)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--glslang", default="glslangValidator")
    ap.add_argument("--target-env", default="vulkan1.3", help="vulkan1.1 for the launcher (older drivers)")
    ap.add_argument("--stage", required=True, choices=("vert", "frag", "comp"))
    ap.add_argument("--entry", required=True)
    ap.add_argument("--name", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("-D", dest="defines", action="append", default=[])
    ap.add_argument("source")
    a = ap.parse_args()

    fd, spv = tempfile.mkstemp(suffix=".spv", dir=os.path.dirname(os.path.abspath(a.out)))
    os.close(fd)
    try:
        cmd = [a.glslang, "-D", "-V", "--target-env", a.target_env, "--shift-texture-binding", "16",
               "--shift-sampler-binding", "32", "--shift-ssbo-binding", "40", "--shift-image-binding", "48"]
        cmd += ["-DVCS_SPIRV=1"] + ["-D" + d for d in a.defines]
        # the entry point is called "main" in every module (the device needs no name per shader)
        cmd += ["-S", a.stage, "-e", "main", "--source-entrypoint", a.entry, "-o", spv, a.source]
        result = subprocess.run(cmd, capture_output=True, text=True)
        if result.returncode != 0:
            sys.stderr.write(result.stdout + result.stderr)
            sys.exit("hlsl_spirv: glslang failed on %s %s" % (a.source, a.entry))
        with open(spv, "rb") as f:
            words = patch_nonuniform_indexing(patch_dual_source(words_of(f.read())))
    finally:
        os.remove(spv)
    write_header(a.out, a.name, words, a.source)


if __name__ == "__main__":
    main()
