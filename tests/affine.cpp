#include "../affine.hpp"
#include <cstdio>

using namespace sotr;
// Captured in one cascade, reused in another for a moved, mirrored copy: the
// result must land where the game's own vertex shader puts the vertex.
static void project(const float light[4][4], const float camera[3], const float world[4][4], const double p[3], double out[3]) {
    double w[3];
    for (int k = 0; k < 3; ++k) w[k] = p[0] * world[0][k] + p[1] * world[1][k] + p[2] * world[2][k] + world[3][k] - camera[k];
    for (int k = 0; k < 3; ++k) out[k] = w[0] * light[0][k] + w[1] * light[1][k] + w[2] * light[2][k] + light[3][k];
}
int main() {
    const float near[4][4] = {{2e-3f, 1e-3f, 3e-5f, 0}, {-1e-3f, 2e-3f, 1e-5f, 0}, {4e-4f, -5e-4f, 9e-5f, 0}, {.1f, -.2f, .4f, 1}};
    const float far[4][4] = {{3e-4f, 1e-4f, 2e-6f, 0}, {-1e-4f, 3e-4f, 1e-6f, 0}, {5e-5f, -6e-5f, 8e-6f, 0}, {-.3f, .2f, .6f, 1}};
    const float eye[3] = {11900, -17050, -2500}, moved[3] = {11950, -17000, -2490};
    const float first[4][4] = {{0, 2, 0, 0}, {-2, 0, 0, 0}, {0, 0, 2, 0}, {11878, -17049, -2515, 1}};
    const float second[4][4] = {{-1, 0, 0, 0}, {0, .8f, .6f, 0}, {0, -.6f, .8f, 0}, {12020, -16900, -2400, 1}};
    const float flat[4][4] = {{1, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}};
    Affine captured, target, back, unused;
    bool ok = objectToClip(near, eye, first, captured) && objectToClip(far, moved, second, target) && invert(captured, back);
    const auto place = compose(target, back);
    for (int corner = 0; corner < 8; ++corner) {
        const double p[3] = {corner & 1 ? 40. : -15., corner & 2 ? 7. : -90., corner & 4 ? 120. : 3.};
        double stored[3], wanted[3];
        project(near, eye, first, p, stored);
        project(far, moved, second, p, wanted);
        for (int i = 0; i < 3; ++i) {
            const auto* r = place.m[i];
            ok = ok && std::abs(r[0] * stored[0] + r[1] * stored[1] + r[2] * stored[2] + r[3] - wanted[i]) < 1e-9;
        }
    }
    ok = ok && mirrored(place) && !mirrored(compose(captured, back));
    ok = ok && !(objectToClip(near, eye, flat, unused) && invert(unused, back)); // A flattened object cannot be undone.
    float projective[4][4];
    for (int i = 0; i < 16; ++i) projective[i / 4][i % 4] = near[i / 4][i % 4];
    projective[2][3] = 1;
    ok = ok && !objectToClip(projective, eye, first, unused);
    if (!ok) std::puts("cached mesh placement is wrong");
    return !ok;
}
