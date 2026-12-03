#!/usr/bin/env python3
"""Convert a SPIR-V binary to the project's existing .inc C-array format
(see examples/shaders/stress_post.vert.inc for the convention this matches).
"""
import sys, struct

def convert(spv_path, src_path, out_path, array_name):
    with open(spv_path, "rb") as f:
        data = f.read()
    assert len(data) % 4 == 0
    words = struct.unpack("<%dI" % (len(data) // 4), data)
    with open(out_path, "w") as f:
        f.write(f"/* SPIR-V: {src_path} (glslangValidator -V --target-env vulkan1.0) */\n")
        f.write(f"static const uint32_t {array_name}[] = {{\n")
        for i in range(0, len(words), 8):
            chunk = words[i:i+8]
            f.write("    " + ", ".join(f"0x{w:08x}u" for w in chunk) + ",\n")
        f.write("};\n")
    print(f"wrote {out_path} ({len(words)} words)")

if __name__ == "__main__":
    spv, src, out, name = sys.argv[1:5]
    convert(spv, src, out, name)
