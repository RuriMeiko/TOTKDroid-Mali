// Synthetic Maxwell vertex programs. Exercise the production decoder and the
// proof which lets Vulkan subtract projection rows before evaluating the dot.
#include "../runtime/nvn/maxwell/translate.c"

static const uint64_t pt = 7ull << 16;
static uint64_t row_op(uint64_t op, unsigned d, unsigned a, unsigned acc, unsigned row, unsigned col) {
    return op | pt | d | (uint64_t)a << 8 | (uint64_t)(row * 4 + col) << 20 | 4ull << 34 | (uint64_t)acc << 39;
}

static void emit(uint64_t *words, unsigned *count, uint64_t instruction) {
    if (*count % 4 == 0) words[(*count)++] = 0; // Maxwell scheduling word
    words[(*count)++] = instruction;
}

enum Variant { NORMAL, CHANGED_INPUT, REDEFINED_INPUT, SHIFTED_Z, CONDITIONAL, SINGLE_ROW };

static ShaderInfo *translate_case(enum Variant variant, bool minus_one) {
    uint64_t blob[64] = {0};
    uint64_t *program = blob + 16; // NVN + SPH headers
    unsigned count = 0;
    for (unsigned i = 0; i < 2; i++) {
        unsigned reg = 8 + i, row = 2 + i;
        if (variant == REDEFINED_INPUT && i)
            emit(program, &count, 0x0100000000000000ull | pt | 0xfull << 12 | 1);
        emit(program, &count, row_op(0x4c68000000000000ull, reg, 0, 0, row, 0));
        emit(program, &count, row_op(0x4980000000000000ull, reg, variant == CHANGED_INPUT && i ? 0 : 1, reg, row, 1));
        emit(program, &count, row_op(0x4980000000000000ull, reg, 2, reg, row, 2));
        uint64_t add = row_op(0x4c58000000000000ull, reg, reg, 0, row, 3);
        if (variant == CONDITIONAL && i) add &= ~pt;
        emit(program, &count, add);
        if (variant == SHIFTED_Z && !i)
            emit(program, &count, 0x0800000000000000ull | pt | reg | (uint64_t)reg << 8 | 0x39800000ull << 20);
        if (variant != SINGLE_ROW || !i)
            emit(program, &count, 0xeff0000000000000ull | pt | reg | (uint64_t)(0x78 + i * 4) << 20);
    }
    emit(program, &count, 0xe30000000007000full);
    ShaderKey key = {.glsl = 1, .depth_minus_one = minus_one};
    return maxwell_translate((const uint8_t *)blob, 128 + count * 8, STAGE_VERTEX, &key);
}

int main(int argc, char **argv) {
    for (int structured = 0; structured <= 1; structured++) {
        maxwell_structured = structured;
        for (int variant = NORMAL; variant <= SINGLE_ROW; variant++) {
            for (int signed_clip = 0; signed_clip <= 1; signed_clip++) {
                ShaderInfo *s = translate_case(variant, signed_clip);
                bool expected = signed_clip && variant == NORMAL;
                if (!s || !s->msl || (strstr(s->msl, "precise vec4 row_") != NULL) != expected) {
                    fprintf(stderr, "affine projection: structured=%d variant=%d signed=%d: %s\n",
                            structured, variant, signed_clip, s && s->msl ? s->msl : "translation failed");
                    return 1;
                }
                if (expected && !structured && argc == 2) {
                    FILE *fp = fopen(argv[1], "w");
                    if (!fp) return 1;
                    fputs(s->msl, fp);
                    fclose(fp);
                }
                maxwell_free(s);
            }
        }
    }
    puts("24 projection/decoder cases passed");
    return 0;
}
