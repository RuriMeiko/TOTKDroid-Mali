"""Host FP32 differential test for the Maxwell vertex shader's final depth conversion.

Run with python3 tools/test_revz_vertex.py. The reference uses the guest clip
coordinates and default viewport depth range. A failure means two layers that
the standard D32F path distinguishes lost their ordering on the reversed path.
"""

import ast
import ctypes
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CAMERAS = ((0.1, 25000), (0.1, 10000), (0.01, 10000), (0.1, 1000))


def shader_block(source, opening):
    pattern = r'sp\(&s,\s*((?:"(?:[^"\\]|\\.)*"\s*)+)\);'
    for match in re.finditer(pattern, source):
        block = ast.literal_eval("(" + match[1] + ")")
        if block.startswith(opening):
            return block
    raise ValueError(f"Missing emitted depth conversion starting with {opening!r}")


class VertexDepth(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = (ROOT / "runtime/nvn/maxwell/translate.c").read_text()
        signed = shader_block(source, "  if (REVZ_RT != 0u) {")
        unsigned = shader_block(source, "  if (REVZ_RT != 0u) gl_Position.z")
        harness = """
#include <cmath>
using std::abs;
using std::fma;
struct Vec { float x, y, z, w; };
extern "C" float depth(float z, float w, unsigned REVZ_RT, bool signed_clip,
                       const Vec *revz_view) {
    Vec gl_Position{0, 0, z, w};
    if (signed_clip) {
""" + signed + "} else {\n" + unsigned + "}\nreturn gl_Position.z / w;\n}\n"
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        lib = Path(tmp.name) / "depth.so"
        subprocess.run(["c++", "-std=c++17", "-ffp-contract=off", "-shared", "-fPIC",
                        "-x", "c++", "-", "-o", str(lib)], input=harness, text=True, check=True)
        cls.depth = ctypes.CDLL(str(lib)).depth
        scalar = ctypes.c_float
        cls.depth.argtypes = [scalar, scalar, ctypes.c_uint, ctypes.c_bool, ctypes.POINTER(scalar)]
        cls.depth.restype = scalar

    def compare_layers(self, signed_clip, w, z, offset, rows):
        f32 = lambda v: ctypes.c_float(v).value
        rows = (ctypes.c_float * 16)(*rows)
        zs = [f32(z), f32(z + offset)]
        divisor = 2 if signed_clip else 1
        origin = w if signed_clip else 0
        reference = [f32(f32(f32(v + origin) / divisor) / w) for v in zs]
        self.assertTrue(all(0 <= d <= 1 for d in reference))
        self.assertNotEqual(*reference, "fixture must be distinguishable in standard D32F")
        standard = [self.depth(v, w, 0, signed_clip, rows) for v in zs]
        self.assertEqual(standard, reference)
        reverse = [self.depth(v, w, 1, signed_clip, rows) for v in zs]
        self.assertGreater((reverse[0] - reverse[1]) * (reference[1] - reference[0]), 0,
                           f"standard={standard}, reversed={reverse}")

    def test_layer_order(self):
        for near, far in CAMERAS:
            n = ctypes.c_float(near).value
            row = ((far+n)/(far-n), -2*far*n/(far-n), far*n/(far-n), n/(far-n))
            for w in (1, 19, 20, 21, 100):
                z = ctypes.c_float(row[0]).value * w + ctypes.c_float(row[1]).value
                for offset in (-0.00008, 0.00008, 0.002):
                    with self.subTest(near=near, far=far, w=w, offset=offset):
                        self.compare_layers(True, w, z, offset, row)

    def test_far_plane_and_clipping(self):
        near, far = CAMERAS[0]
        rows = (ctypes.c_float * 16)((far+near)/(far-near), -2*far*near/(far-near),
                                    far*near/(far-near), near/(far-near))
        # A shader can pin a sky vertex to the far plane independently of its w.
        # Neighbours on either side must keep the sign of their clip distance.
        for w in (22000.0, 25000.0, 26000.0):
            for offset in (-0.001953125, 0.0, 0.001953125):
                with self.subTest(w=w, offset=offset):
                    actual = self.depth(w + offset, w, 1, True, rows)
                    if offset == 0:
                        self.assertEqual(actual, 0.0)
                    elif offset > 0:
                        self.assertLess(actual, 0.0)
                    else:
                        self.assertGreater(actual, 0.0)

    def test_no_published_camera(self):
        self.compare_layers(True, 21, 20.8, 0.00008, ())

    def test_affine_projection(self):
        # Generate GLSL through the real Maxwell decoder, including the rejection
        # cases in test_revz_affine.c. Evaluate the emitted dot against a double
        # precision reference where separately evaluated FP32 clip Z and W tie.
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            generator = out / "generate"
            vert = out / "projection.vert"
            subprocess.run(["cc", "-std=gnu11", "-w", str(ROOT / "tools/test_revz_affine.c"),
                            "-lm", "-o", str(generator)], check=True)
            subprocess.run([str(generator), str(vert)], check=True)
            shader = vert.read_text()
            self.assertIn("uintBitsToFloat(cb4[3]) - uintBitsToFloat(cb4[2])", shader)
            operation = re.search(r"precise float z_ = (.*?);", shader)[1]
            harness = """
#include <cmath>
using std::fma;
struct Vec { float x, y, z, w; };
int main() {
    const float bias = 0x1p-18f;
    Vec w = {0, 0, 1, 0}, z = {bias, 0, 1, -0.2f};
    Vec row_ = {(w.x-z.x)*.5f, (w.y-z.y)*.5f, (w.z-z.z)*.5f, (w.w-z.w)*.5f};
    for (float sign : {-1.0f, 1.0f}) {
        Vec revz_pos_ = {sign, 0, 1000, 1};
        float original = fma(revz_pos_.x, bias, 1000.0f) + z.w;
        if (original != 1000.0f + z.w) return 1;
        const float expected = float((-double(sign)*double(bias) - double(z.w)) * .5);
        if ((""" + operation + """) != expected) return 2;
    }
}
"""
            binary = out / "numeric"
            subprocess.run(["c++", "-std=c++17", "-ffp-contract=off", "-include", "initializer_list",
                            "-x", "c++", "-", "-o", str(binary)], input=harness, text=True, check=True)
            subprocess.run([str(binary)], check=True)

    def test_zero_to_one_clip(self):
        self.compare_layers(False, 21, 20.8, 0.00008, ())


if __name__ == "__main__":
    unittest.main()
