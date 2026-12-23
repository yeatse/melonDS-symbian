#!/usr/bin/env python3
"""Collect the shaders of the port, as the phone builds them, for the probe."""
import re
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[2] / "video"


def pick(name, variable, nth=0):
    """A raw string of a source file, by the variable it defines."""
    text = (root / name).read_text()
    found = re.findall(r'(\w+)\[\]\s*=\s*R"\((.*?)\)"', text, re.S)
    return [body for key, body in found if key == variable][nth]


flat = pick("compose.cpp", "vs")
quad = "attribute vec2 pos;void main(){gl_Position=vec4(pos,0.,1.);}"
layer, scene, mesh = pick("layers.h", "fragment"), pick("scene.h", "sceneVS"), pick("meshes.h", "meshVS")
texel = pick("scene.h", "texelFS")
kinds = ["text16", "text256", "affine", "extended", "bitmap8", "bitmap16", "scene", "objects", "flat"]
tests = [
    ("sprites", pick("compose.cpp", "objectVS"), pick("compose.cpp", "objectFS")),
    ("trail", flat, pick("compose.cpp", "source", 0)),
    ("capture", flat, pick("compose.cpp", "source", 1)),
]
for full in ("", "#define FULL\n"):
    for i, kind in enumerate(kinds):
        source = pick("layers.h", "objectsFull") if full and kind == "objects" else f"#define KIND {i}\n{full}{layer}"
        tests.append((f"layer-{kind}{'-full' if full else ''}", quad, source))
tests += [
    ("scene", scene, texel + pick("scene.h", "sceneFS")),
    ("scene-toon", scene, "#define TOON\n" + texel + pick("scene.h", "sceneFS")),
    ("scene-attributes", scene, texel + pick("scene.h", "attrFS")),
    ("mesh", mesh, texel + pick("scene.h", "sceneFS")),
    ("mesh-toon", mesh, "#define TOON\n" + texel + pick("scene.h", "sceneFS")),
    ("mesh-attributes", mesh, texel + pick("scene.h", "attrFS")),
    ("scene-shadow", scene, pick("scene.h", "shadowFS")),
    ("scene-edge", quad, pick("scene.h", "edgeFS")),
    ("scene-fog", quad, pick("scene.h", "fogFS")),
]
tests.append(("scene-volume", scene, "precision mediump float;void main(){gl_FragColor=vec4(1.);}"))


def blending(name):
    """The set of blend states in main.cpp that the port uses a shader with."""
    if name.startswith(("scene", "mesh")):
        return 1
    if name.startswith("layer"):
        return 3 if "scene" in name or "objects" in name else 2
    return 0


# An earlier form of this one hung the GPU, so its result matters most.
tests.sort(key=lambda t: not t[0].startswith("layer-objects-full"))
with open(sys.argv[1], "w") as out:
    out.write("struct Real { const char *name; int blending; const char *vs, *fs; };\nconstexpr Real reals[] = {\n")
    for name, vs, fs in tests:
        out.write(f'{{"{name}", {blending(name)}, R"~({vs})~", R"~({fs})~"}},\n')
    out.write("};\n")
