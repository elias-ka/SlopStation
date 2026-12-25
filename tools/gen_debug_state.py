#!/usr/bin/env python3
"""Generate src/platform/debug_state_schema.inc from the emulator device structs.

The generator asks the installed Clang for the AST of a shim that includes
machine.h, then emits a static table of struct/field descriptors. The table is
compiled by the normal target compiler, so offsets and sizes come from the
compiler that actually builds slopstation.

Run from the repository root:
    python tools/gen_debug_state.py
    python tools/gen_debug_state.py --check
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
CORE = SRC / "core"
EMULATOR = SRC / "emulator"
PLATFORM = SRC / "platform"
DEFAULT_OUTPUT = PLATFORM / "debug_state_schema.inc"

# Every record that has a descriptor. Add a type here and the generator will
# emit it, or the completeness check will report the missing field.
TYPES = [
    "Machine",
    "Bus",
    "Region",
    "CodeCache",
    "Cpu",
    "PendingLoad",
    "Gte",
    "GteVertex",
    "GteColor",
    "Gpu",
    "GpuStats",
    "RasterState",
    "Timers",
    "TimerChannel",
    "Dma",
    "DmaChannel",
    "Interrupts",
    "Spu",
    "SpuVoice",
    "SpuSweep",
    "Cdrom",
    "CdromResponse",
    "Disc",
    "DiscFile",
    "DiscTrack",
    "DiscSector",
    "Mdec",
    "Sio0",
    "Sio0Port",
    "Sio1",
    "Pad",
    "PadState",
    "PadOutput",
    "MemoryCard",
    "SpuVoiceHot",
]

# Template instantiations embedded in a debug-visible struct. Each entry maps
# the Clang spelling of the field type to a unique generated alias; the AST
# specialization supplies its fields.
TEMPLATE_TYPES = {
    "RingBuffer<DiscSector, CDROM_XA_QUEUE_SECTORS>": {
        "alias": "DebugRingBufferDiscSector4",
        "filter": "RingBuffer",
        "using": "RingBuffer<DiscSector, CDROM_XA_QUEUE_SECTORS>",
    },
}

# Fields whose value is a host resource rather than emulated state. The whole
# field is excluded, and the mirror leaves its storage zeroed.
EXCLUDE_TYPES = {
    "FileMap": "host file mapping",
    "SpuCdSource": "host callback",
    "SpuAudioSink": "host sink",
    "PadInputFn": "host callback",
    "PadOutputFn": "host callback",
    "BusReadFn": "host callback",
    "BusWriteFn": "host callback",
    "SpuAudioFn": "host callback",
    "SpuQueuedFn": "host callback",
    "Str": "host string view",
    "FILE": "file handle",
}

# A machine field that is itself a subsystem gets a child view instead of being
# copied into the machine mirror.
CHILD_FIELDS = {
    ("Machine", "bus"): "Bus",
    ("Machine", "cpu"): "Cpu",
    ("Machine", "cache"): "Cache",
    ("Machine", "gpu"): "Gpu",
    ("Machine", "cdrom"): "Cdrom",
    ("Machine", "interrupts"): "Interrupts",
    ("Machine", "dma"): "Dma",
    ("Machine", "timers"): "Timers",
    ("Machine", "sio0"): "Sio0",
    ("Machine", "spu"): "Spu",
    ("Machine", "mdec"): "Mdec",
    ("Cpu", "gte"): "Gte",
    ("Cdrom", "disc"): "Disc",
}

SUBSYSTEMS = {
    "Machine": "Machine",
    "Bus": "Bus",
    "CodeCache": "Cache",
    "Cpu": "Cpu",
    "Gpu": "Gpu",
    "Timers": "Timers",
    "Dma": "Dma",
    "Interrupts": "Interrupts",
    "Spu": "Spu",
    "Cdrom": "Cdrom",
    "Mdec": "Mdec",
    "Sio0": "Sio0",
    "Disc": "Disc",
    "Gte": "Gte",
}

CATEGORY_TYPES = {
    "Machine": "Emulator",
    "Bus": "Emulator",
    "Region": "Emulator",
    "CodeCache": "Emulator",
    "PendingLoad": "Emulator",
}

CATEGORY_FIELDS = {
    ("Cpu", "next_pc"): "Emulator",
    ("Cpu", "current_pc"): "Emulator",
    ("Cpu", "cycles"): "Emulator",
    ("Cpu", "cycles_total"): "Emulator",
    ("Cpu", "muldiv_ready"): "Emulator",
    ("Cpu", "written_mask"): "Emulator",
    ("Cpu", "in_delay_slot"): "Emulator",
    ("Cpu", "delay_next"): "Emulator",
    ("Cpu", "exception_taken"): "Emulator",
    ("Cpu", "pending_load"): "Emulator",
    ("Cpu", "previous_load"): "Emulator",
    ("Gpu", "tag_ready"): "Emulator",
    ("Gpu", "prim_ordinal"): "Emulator",
    ("Gpu", "field_index"): "Emulator",
    ("Gpu", "trace_field"): "Emulator",
    ("Gpu", "filter_bilinear"): "Host",
    ("Cdrom", "trace"): "Host",
    ("Spu", "stage"): "Emulator",
    ("Spu", "stage_frames"): "Emulator",
    ("Spu", "cycle_accum"): "Emulator",
}

DECODERS = {
    ("Gpu", "status"): "GpuStatus",
    ("TimerChannel", "mode"): "TimerMode",
    ("DmaChannel", "chcr"): "DmaChcr",
    ("Dma", "control"): "DmaDpcr",
    ("Dma", "interrupt"): "DmaDicr",
    ("Spu", "control"): "SpuControl",
    ("Spu", "status"): "SpuStatus",
    ("SpuVoice", "adsr1_reg"): "SpuAdsr1",
    ("SpuVoice", "adsr2_reg"): "SpuAdsr2",
    ("Cdrom", "stat"): "CdromStat",
    ("Cdrom", "cause"): "CdromCause",
    ("Cdrom", "command"): "CdromCommand",
    ("Cdrom", "mode"): "CdromMode",
    ("Sio0", "control"): "Sio0Ctrl",
    ("PadState", "buttons"): "PadButtons",
    ("MemoryCard", "flag"): "MemoryCardFlag",
}

SCALAR_TYPES = {
    "u8": "U8",
    "u16": "U16",
    "u32": "U32",
    "u64": "U64",
    "s8": "I8",
    "s16": "I16",
    "s32": "I32",
    "s64": "I64",
    "iz": "I64",
    "uz": "U64",
    "bool": "Bool",
    "char": "Char",
    # Union view types over one storage word; the mirror exposes the raw word.
    "TpageBits": "U32",
    "TexWindowBits": "U32",
    "Sio0ControlBits": "U16",
    "Sio1ControlBits": "U16",
}

ENUM_TYPES = {
    "ConsoleRegion",
    "DiscRegion",
    "SpuClock",
    "DiscTrackMode",
    "Sio0Device",
    "SpuEnvPhase",
    "RegionKind",
    "PadMode",
}

ARRAY_RE = re.compile(r"\[(\d+)\]")
IDENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*")

SHIM = """#include <cstddef>
#include <version>

#if !defined(__cpp_lib_start_lifetime_as)
namespace std {
template <class T>
T* start_lifetime_as(void* p) {
    return (T*)p;
}
template <class T>
T* start_lifetime_as_array(void* p, std::size_t) {
    return (T*)p;
}
} // namespace std
#endif

#include "machine.h"
"""


def parse_concat(text: str) -> list[dict]:
    """Clang emits one JSON object per matching declaration, concatenated."""
    decoder = json.JSONDecoder()
    objects = []
    i = 0
    while i < len(text):
        while i < len(text) and text[i].isspace():
            i += 1
        if i >= len(text):
            break
        obj, i = decoder.raw_decode(text, i)
        objects.append(obj)
    return objects


def strip_qualifiers(text: str) -> str:
    text = text.strip()
    while True:
        before = text
        text = re.sub(r"^(const|volatile)\s+", "", text)
        text = re.sub(r"^(struct|class|enum)\s+", "", text)
        if text == before:
            return text


def parse_type(qual_type: str) -> dict:
    """Return {kind, base, dims} for a Clang qualType string."""
    text = qual_type.strip()
    if "(*" in text:
        return {"kind": "function", "base": "function", "dims": []}
    if "*" in text:
        base = strip_qualifiers(text.split("*")[0])
        m = IDENT_RE.match(base)
        return {"kind": "pointer", "base": m.group(0) if m else base, "dims": []}
    base = strip_qualifiers(text)
    m = IDENT_RE.match(base)
    if not m:
        return {"kind": "unknown", "base": base, "dims": []}
    name = m.group(0)
    rest = base[m.end() :].strip()
    if rest.startswith("<"):
        depth = 0
        end = -1
        for index, char in enumerate(rest):
            if char == "<":
                depth += 1
            elif char == ">":
                depth -= 1
                if depth == 0:
                    end = index
                    break
        if end < 0:
            return {"kind": "unknown", "base": base, "dims": []}
        name = name + rest[: end + 1]
        rest = rest[end + 1 :].strip()
    dims = [int(value) for value in ARRAY_RE.findall(rest)]
    if rest.strip() and not re.fullmatch(r"(\s*\[\d+\])+\s*", rest):
        return {"kind": "unknown", "base": base, "dims": []}
    return {"kind": "value", "base": name, "dims": dims}


def canonical_type(base: str) -> str:
    entry = TEMPLATE_TYPES.get(base)
    return entry["alias"] if entry is not None else base


def scalar_type(base: str) -> str:
    if base in SCALAR_TYPES:
        return SCALAR_TYPES[base]
    if base in ENUM_TYPES:
        return "Enum"
    raise RuntimeError(f"unknown scalar or enum type: {base}")


def category(type_name: str, field_name: str) -> str:
    if type_name in CATEGORY_TYPES:
        return CATEGORY_TYPES[type_name]
    return CATEGORY_FIELDS.get((type_name, field_name), "Guest")


def decoder(type_name: str, field_name: str) -> str:
    return DECODERS.get((type_name, field_name), "None")


def size_expr(type_name: str, field_name: str, rank: int) -> str:
    expr = f"sizeof((({type_name} *)0)->{field_name}"
    expr += "[0]" * rank
    expr += ")"
    return expr


def total_count_expr(type_name: str, field_name: str, rank: int) -> str:
    if rank == 0:
        return "1"
    return (
        f"sizeof((({type_name} *)0)->{field_name}) / "
        f"({size_expr(type_name, field_name, rank)})"
    )


def field_initializer(type_name: str, field: dict) -> str:
    name = field["name"]
    info = parse_type(field.get("type", {}).get("qualType", ""))
    offset = f"offsetof({type_name}, {name})"

    child = CHILD_FIELDS.get((type_name, name))
    if child is not None:
        cat = "Guest" if child in {"Gte", "Disc"} else category(type_name, name)
        return (
            f'    {{"{name}", DebugValueType::Struct, DebugFieldKind::Child, '
            f"DebugFieldCategory::{cat}, DebugDecoder::None, nullptr, {offset}, "
            f"sizeof((({type_name} *)0)->{name}), 1, 0, {{0, 0}}, nullptr, "
            f"DebugSubsystem::{child}}},"
        )

    if info["kind"] in {"pointer", "function"}:
        base = info["base"]
        if info["kind"] == "function":
            value_type = "Function"
            reason = "host callback"
        elif base == "FILE":
            value_type = "File"
            reason = "file handle"
        else:
            value_type = "Pointer"
            reason = "host pointer"
        return (
            f'    {{"{name}", DebugValueType::{value_type}, DebugFieldKind::Excluded, '
            f'DebugFieldCategory::Excluded, DebugDecoder::None, "{reason}", {offset}, '
            f"sizeof((({type_name} *)0)->{name}), 1, 0, {{0, 0}}, nullptr, "
            f"DebugSubsystem::Count}},"
        )

    base = info["base"]
    if base in EXCLUDE_TYPES:
        return (
            f'    {{"{name}", DebugValueType::Struct, DebugFieldKind::Excluded, '
            f"DebugFieldCategory::Excluded, DebugDecoder::None, "
            f'"{EXCLUDE_TYPES[base]}", {offset}, '
            f"sizeof((({type_name} *)0)->{name}), 1, 0, {{0, 0}}, nullptr, "
            f"DebugSubsystem::Count}},"
        )

    dims = info["dims"]
    rank = len(dims)

    if base in TYPES or base in TEMPLATE_TYPES:
        struct_base = canonical_type(base)
        if rank == 0:
            return (
                f'    {{"{name}", DebugValueType::Struct, DebugFieldKind::Struct, '
                f"DebugFieldCategory::{category(type_name, name)}, "
                f"DebugDecoder::None, nullptr, {offset}, "
                f"sizeof((({type_name} *)0)->{name}), 1, 0, {{0, 0}}, "
                f"&debug_struct_{struct_base}, DebugSubsystem::Count}},"
            )
        d0 = dims[0]
        d1 = dims[1] if rank > 1 else 1
        return (
            f'    {{"{name}", DebugValueType::Struct, DebugFieldKind::ArrayOfStruct, '
            f"DebugFieldCategory::{category(type_name, name)}, "
            f"DebugDecoder::None, nullptr, {offset}, "
            f"{size_expr(type_name, name, rank)}, "
            f"sizeof((({type_name} *)0)->{name}) / "
            f"({size_expr(type_name, name, rank)}), {rank}, "
            f"{{{d0}, {d1}}}, &debug_struct_{struct_base}, DebugSubsystem::Count}},"
        )

    value_type = scalar_type(base)
    dec = decoder(type_name, name)
    cat = category(type_name, name)
    if rank == 0:
        return (
            f'    {{"{name}", DebugValueType::{value_type}, DebugFieldKind::Scalar, '
            f"DebugFieldCategory::{cat}, DebugDecoder::{dec}, nullptr, {offset}, "
            f"sizeof((({type_name} *)0)->{name}), 1, 0, {{0, 0}}, nullptr, "
            f"DebugSubsystem::Count}},"
        )

    d0 = dims[0]
    d1 = dims[1] if rank > 1 else 1
    return (
        f'    {{"{name}", DebugValueType::{value_type}, DebugFieldKind::Array, '
        f"DebugFieldCategory::{cat}, DebugDecoder::{dec}, nullptr, {offset}, "
        f"{size_expr(type_name, name, rank)}, "
        f"sizeof((({type_name} *)0)->{name}) / ({size_expr(type_name, name, rank)}), "
        f"{rank}, {{{d0}, {d1}}}, nullptr, DebugSubsystem::Count}},"
    )


def all_type_names() -> list[str]:
    return TYPES + [entry["alias"] for entry in TEMPLATE_TYPES.values()]


def order_types(records: dict[str, dict]) -> list[str]:
    """Dependency order so nested DebugStructDesc references are defined first."""
    type_names = all_type_names()
    deps: dict[str, set[str]] = {name: set() for name in type_names}
    for name in type_names:
        for field in records[name]["fields"]:
            info = parse_type(field.get("type", {}).get("qualType", ""))
            if info["kind"] in {"pointer", "function"}:
                continue
            base = canonical_type(info["base"])
            if base in deps and (name, field["name"]) not in CHILD_FIELDS:
                deps[name].add(base)

    ordered: list[str] = []
    visiting: set[str] = set()
    visited: set[str] = set()

    def visit(name: str) -> None:
        if name in visited:
            return
        if name in visiting:
            raise RuntimeError(f"type cycle around {name}")
        visiting.add(name)
        for dep in sorted(deps[name]):
            visit(dep)
        visiting.remove(name)
        visited.add(name)
        ordered.append(name)

    for name in type_names:
        visit(name)
    return ordered


def collect_fields(record: dict) -> list[dict]:
    """Direct fields plus anonymous-union members, in declaration order.

    Anonymous unions carry no name in the AST; their members are FieldDecls
    of the nested record. BitField views are skipped: the mirror exposes the
    raw storage member only, never individual bits.
    """
    fields: list[dict] = []

    def visit(node: dict) -> None:
        for child in node.get("inner", []):
            if child.get("kind") == "FieldDecl" and child.get("name"):
                qual = child.get("type", {}).get("qualType", "").strip()
                if not qual.startswith("BitField<"):
                    fields.append(child)
            elif child.get("kind") == "CXXRecordDecl" and not child.get("name"):
                visit(child)

    visit(record)
    return fields


def generate(clang: str) -> str:
    with tempfile.TemporaryDirectory(prefix="slopstation-debug-state-") as temp_dir:
        shim = Path(temp_dir) / "shim.cpp"
        shim.write_text(SHIM, encoding="utf-8", newline="\n")
        records: dict[str, dict] = {}
        for type_name in TYPES:
            command = [
                clang,
                "-std=c++23",
                "-I",
                str(CORE),
                "-I",
                str(EMULATOR),
                "-I",
                str(PLATFORM),
                "-Xclang",
                "-ast-dump=json",
                "-Xclang",
                f"-ast-dump-filter={type_name}",
                "-fsyntax-only",
                str(shim),
            ]
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode != 0:
                raise RuntimeError(
                    f"clang failed for {type_name}:\n{result.stderr[:2000]}"
                )
            record = None
            for obj in parse_concat(result.stdout):
                if (
                    obj.get("kind") == "CXXRecordDecl"
                    and obj.get("name") == type_name
                    and obj.get("completeDefinition")
                ):
                    record = obj
                    break
            if record is None:
                raise RuntimeError(f"no complete record for {type_name}")
            fields = collect_fields(record)
            records[type_name] = {"record": record, "fields": fields}

        for entry in TEMPLATE_TYPES.values():
            command = [
                clang,
                "-std=c++23",
                "-I",
                str(CORE),
                "-I",
                str(EMULATOR),
                "-I",
                str(PLATFORM),
                "-Xclang",
                "-ast-dump=json",
                "-Xclang",
                f"-ast-dump-filter={entry['filter']}",
                "-fsyntax-only",
                str(shim),
            ]
            result = subprocess.run(command, capture_output=True, text=True)
            if result.returncode != 0:
                raise RuntimeError(
                    f"clang failed for {entry['alias']}:\n{result.stderr[:2000]}"
                )
            specializations: list[dict] = []

            def collect_specializations(node: dict | list) -> None:
                if isinstance(node, list):
                    for item in node:
                        collect_specializations(item)
                elif isinstance(node, dict):
                    if (
                        node.get("kind") == "ClassTemplateSpecializationDecl"
                        and node.get("name") == entry["filter"]
                        and node.get("completeDefinition")
                    ):
                        specializations.append(node)
                    for child in node.get("inner", []):
                        collect_specializations(child)

            for obj in parse_concat(result.stdout):
                collect_specializations(obj)
            if len(specializations) != 1:
                raise RuntimeError(
                    f"expected one complete specialization for {entry['alias']}, "
                    f"found {len(specializations)}"
                )
            record = specializations[0]
            fields = collect_fields(record)
            records[entry["alias"]] = {"record": record, "fields": fields}

    lines: list[str] = []
    lines.append("// Generated by tools/gen_debug_state.py. Do not edit by hand.")
    lines.append("// Regenerate with: python tools/gen_debug_state.py")
    lines.append("")
    lines.append("static constexpr u32 DEBUG_STATE_SCHEMA_VERSION = 1;")
    lines.append("")
    for entry in TEMPLATE_TYPES.values():
        lines.append(f"using {entry['alias']} = {entry['using']};")

    body: list[str] = []
    for type_name in order_types(records):
        fields = records[type_name]["fields"]
        body.append("")
        body.append(f"static DebugFieldDesc const debug_fields_{type_name}[] = {{")
        if type_name == "GteColor":
            # Preserve the legacy per-byte debug view of the color word; the
            # struct itself is now a BitField union over one u32.
            body.append(
                '    {"c", DebugValueType::U8, DebugFieldKind::Array, '
                "DebugFieldCategory::Guest, DebugDecoder::None, nullptr, "
                "offsetof(GteColor, value), 1, sizeof(((GteColor *)0)->value), "
                "1, {4, 1}, nullptr, DebugSubsystem::Count},"
            )
        else:
            for field in fields:
                body.append(field_initializer(type_name, field))
        body.append("};")
        home = SUBSYSTEMS.get(type_name, None)
        if home is None:
            body.append(
                f"static DebugStructDesc const debug_struct_{type_name} = {{"
                f'"{type_name}", DebugSubsystem::Count, debug_fields_{type_name}, '
                f"(u32)countof(debug_fields_{type_name}), sizeof({type_name})}};"
            )
        else:
            body.append(
                f"static DebugStructDesc const debug_struct_{type_name} = {{"
                f'"{type_name}", DebugSubsystem::{home}, debug_fields_{type_name}, '
                f"(u32)countof(debug_fields_{type_name}), sizeof({type_name})}};"
            )

    body.append("")
    body.append("static DebugStructDesc const *const debug_all_structs[] = {")
    for type_name in TYPES:
        body.append(f"    &debug_struct_{type_name},")
    for entry in TEMPLATE_TYPES.values():
        body.append(f"    &debug_struct_{entry['alias']},")
    body.append("};")
    body.append("")

    body_text = "\n".join(body)
    # FNV-1a over the generated body, so a schema change changes the tag.
    tag = 0x811C9DC5
    for byte in body_text.encode("utf-8"):
        tag ^= byte
        tag = (tag * 0x01000193) & 0xFFFFFFFF
    lines.append(f"static constexpr u32 DEBUG_STATE_BUILD_TAG = 0x{tag:08X};")
    lines.append("")
    lines.append(body_text)
    return "\n".join(lines) + "\n"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--clang", default=os.environ.get("CLANG", "clang++"))
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--check", action="store_true")
    args = parser.parse_args()

    try:
        generated = generate(args.clang)
    except Exception as error:  # noqa: BLE001 - developer tool reports the cause
        print(f"gen_debug_state: {error}", file=sys.stderr)
        return 1

    if args.check:
        existing = (
            args.output.read_text(encoding="utf-8") if args.output.exists() else ""
        )
        if existing != generated:
            print(
                f"gen_debug_state: {args.output} is out of date; regenerate it",
                file=sys.stderr,
            )
            return 1
        print(f"gen_debug_state: {args.output} is up to date")
        return 0

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(generated, encoding="utf-8", newline="\n")
    print(f"gen_debug_state: wrote {args.output} ({len(generated)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
