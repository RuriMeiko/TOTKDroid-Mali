// Does the phone's NPU give what the training computed? Runs S2NSR's or S2NFG's network with its trained weights through
// the app's own code (android/s2nsr/s2nsr_helper.c, included whole) on the inputs the trainer wrote (--vector), and
// compares with the outputs it expects (its 8-bit simulation). Tolerance: a mean difference of at most 0.5 and a largest of
// at most 2, in 1/255. A program for adb shell; the game is not involved. Built and run by tools/npu_parity.sh.
//   npu_parity sr|fg <QNN's folder> <weights> <vector>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include "../android/s2nsr/s2nsr_helper.c"

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "npu_parity sr|fg <QNN folder> <weights> <vector> [the outputs]\n"); return 2; }
    const int fg = !strcmp(argv[1], "fg");
    FILE *f = fopen(argv[4], "rb");
    char mg[4];
    uint32_t hd[5];
    if (!f || fread(mg, 1, 4, f) != 4 || memcmp(mg, "NPUV", 4) || fread(hd, 4, 5, f) != 5) { fprintf(stderr, "%s: not a vector\n", argv[4]); return 2; }
    const uint32_t count = hd[0], w = hd[1], h = hd[2], cin = hd[3], cout = hd[4];
    if (cin != (fg ? 8u : 4u) || cout != (fg ? 4u : 16u)) { fprintf(stderr, "a vector of the other network\n"); return 2; }
    s2_hello m = {.net = 0, .sharp = 0};
    s2_reply r = {0};
    snprintf(m.libdir, sizeof m.libdir, "%s", argv[2]), snprintf(m.power, sizeof m.power, "burst");
    if (!fg) snprintf(m.weights, sizeof m.weights, "%s", argv[3]);
    if (!hello(&m, &r)) { fprintf(stderr, "QNN: %s\n", H.fail); return 1; }
    if (!fg && !H.trained) { fprintf(stderr, "no weights at %s\n", argv[3]); return 1; }
    uint32_t layers = 0;
    double t = now_ms();
    if (!(fg ? fg_graph(w, h, argv[3], &layers) : make_graph(0, w, h, &layers)) || (fg && !H.fg.trained)) {
        fprintf(stderr, "the network: %s\n", H.fail[0] ? H.fail : "no weights");
        for (int i = 0; i < H.nlog; i++) fprintf(stderr, "  %s\n", H.logq[i]);
        return 1;
    }
    printf("%s: %u layers, %ux%u, compiled in %.0f ms, power %s\n", argv[1], layers, w, h, now_ms() - t, r.power);
    Qnn_Tensor_t ti = fg ? H.fg.tin : H.G[0].tin, to = fg ? H.fg.tout : H.G[0].tout;
    const size_t in = (size_t)w * h * cin, on = (size_t)w * h * cout;
    uint8_t *x = malloc(in), *y = malloc(on), *want = malloc(on);
    ti.v1.memType = to.v1.memType = QNN_TENSORMEMTYPE_RAW;
    ti.v1.clientBuf.data = x, ti.v1.clientBuf.dataSize = (uint32_t)in, to.v1.clientBuf.data = y, to.v1.clientBuf.dataSize = (uint32_t)on;
    FILE *got = argc > 5 ? fopen(argv[5], "wb") : NULL;  // (the NPU's outputs, to look into a difference)
    int worst = 0;
    double sum = 0, moved = 0, best = 1e9;
    size_t over = 0;
    for (uint32_t k = 0; k < count; k++) {
        if (fread(x, 1, in, f) != in || fread(want, 1, on, f) != on) { fprintf(stderr, "%s ends early\n", argv[4]); return 2; }
        for (int rep = 0; rep < 20; rep++) {
            t = now_ms();
            Qnn_ErrorHandle_t e = H.q.graphExecute(fg ? H.fg.g : H.G[0].g, &ti, 1, &to, 1, NULL, NULL);
            if (e != QNN_SUCCESS) { fprintf(stderr, "the run failed (QNN error %lu)\n", (unsigned long)e); return 1; }
            t = now_ms() - t;
            if (t < best) best = t;
        }
        if (got) fwrite(y, 1, on, got);
        int mx = 0;
        double s = 0;
        for (size_t i = 0; i < on; i++) {
            int d = abs((int)y[i] - (int)want[i]);
            s += d, over += d > 2, moved += abs((int)want[i] - 128);
            if (d > mx) mx = d;
        }
        printf("  input %u: mean difference %.4f/255, largest %d/255\n", k, s / (double)on, mx);
        sum += s;
        if (mx > worst) worst = mx;
    }
    if (got) fclose(got);
    const double mean = sum / ((double)on * count);
    const int ok = mean <= 0.5 && worst <= 2;
    printf("mean %.4f/255 (at most 0.5), largest %d/255 (at most 2; %zu of %zu values over it); the outputs themselves: %.3f/255 on average; best run %.2f ms: %s\n",
           mean, worst, over, on * count, moved / ((double)on * count), best, ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
