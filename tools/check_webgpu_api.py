#!/usr/bin/env python3
"""Verify that sdlop_webgpu.c defines every exported upstream WebGPU symbol."""
import re
import sys
from pathlib import Path

if len(sys.argv) != 3:
    raise SystemExit("usage: check_webgpu_api.py webgpu.h sdlop_webgpu.c")
header, source = (Path(p).read_text() for p in sys.argv[1:])
procs = re.findall(r"WGPU_EXPORT\s+[^;]+?\s+(wgpu\w+)\s*\((.*?)\)\s*WGPU_FUNCTION_ATTRIBUTE;", header, re.S)
implemented = set(re.findall(r"(?m)^\s*[A-Za-z_][^;\n]*\b(wgpu[A-Z]\w*)\s*\(", source))
for match in re.finditer(r"DEFINE_OBJECT_REFS\((\w+),", source):
    name = match.group(1)
    implemented.update((f"wgpu{name}AddRef", f"wgpu{name}Release"))
for match in re.finditer(r"DEFINE_LABEL\((\w+),", source):
    implemented.add(f"wgpu{match.group(1)}SetLabel")
required = {name for name, _ in procs}
missing = sorted(required - implemented)
if missing:
    print("missing WebGPU exports:")
    print("\n".join(f"  {name}" for name in missing))
    raise SystemExit(1)
print(f"WebGPU API coverage: {len(required)} / {len(required)} exported functions")
