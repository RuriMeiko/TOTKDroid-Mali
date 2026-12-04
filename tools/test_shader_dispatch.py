"""Execute the emitted grouped dispatcher and its switch reference on the same inputs (host C)."""

from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def make_body():
    chunks = []
    for index in range(80):
        label = 8 + 16 * index
        chunks.append(f"  case {label}u:\n    value = value * 33u + {index + 1}u; steps++;\n")
        if index == 63:
            chunks.append("    if (initial == 1016u) { pc = initial; continue; }\n")
        if index % 7 == 0:
            chunks.append("    if ((value & 15u) == 9u) { pc = initial; continue; }\n")
        if index % 6 == 0:
            chunks.append("    if ((value & 15u) == 7u) { pc = 9u; continue; }\n")
        if index % 5 == 0:
            target = 8 + 16 * ((index + 9) % 80)
            chunks.append(f"    if ((value & 3u) == 0u) {{ pc = {target}u; continue; }}\n")
        if index % 13 == 0:
            chunks.append("    if ((value & 15u) == 1u) { exit_now = true; break; }\n")
    return "".join(chunks)


def main():
    with tempfile.TemporaryDirectory() as directory:
        work = Path(directory)
        emit = work / "emit.c"
        emit.write_text('''#include "runtime/nvn/maxwell/translate.c"
int main(void) {
    char body[16384];
    size_t n = fread(body, 1, sizeof(body) - 1, stdin);
    if (!feof(stdin)) return 1;
    body[n] = 0;
    Str generated = {0};
    if (!grouped_fragment_dispatch(&generated, body)) return 2;
    fputs(generated.buf, stdout);
    free(generated.buf);
}
''')
        emitter = work / "emit"
        subprocess.run(["cc", "-O0", "-I", ROOT, emit, "-lm", "-o", emitter], check=True)
        short = subprocess.run([emitter], input="  case 8u:\n", text=True)
        assert short.returncode == 2
        body = make_body()
        grouped = subprocess.check_output([emitter], input=body, text=True)
        reference = ("for (uint guard = 0; guard < 100000u; guard++) { switch (pc) {\n" + body +
                     "exit_now = true; break; default: exit_now = true; break; } if (exit_now) break; }")
        code = "#include <stdint.h>\n#include <stdbool.h>\n#include <stdio.h>\ntypedef unsigned uint;\n"
        for name, implementation in [("reference", reference), ("grouped", grouped)]:
            code += (f"uint64_t {name}(uint initial, uint value) {{\n"
                     "    uint pc = initial, steps = 0; bool exit_now = false;\n" + implementation +
                     "\n    return ((uint64_t)value << 32) | steps;\n}\n")
        code += '''int main(void) {
    for (uint pc = 0; pc < 1300; pc++) {
        for (uint value = 0; value < 32; value++) {
            if (reference(pc, value) != grouped(pc, value)) {
                fprintf(stderr, "mismatch pc=%u value=%u\\n", pc, value);
                return 1;
            }
        }
    }
    return (uint)grouped(1016, 0) != 100000;
}
'''
        check = work / "check.c"
        check.write_text(code)
        program = work / "check"
        subprocess.run(["cc", "-O2", check, "-o", program], check=True)
        subprocess.run([program], check=True)
        print("41,600 dispatcher comparisons passed")


if __name__ == "__main__":
    main()
