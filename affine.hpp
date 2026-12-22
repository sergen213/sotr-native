#pragma once
#include <cmath>

namespace sotr {
// Rows map a column vector: out = m * (x, y, z, 1).
struct Affine { double m[3][4]; };
// Row vectors as in the game's WorldBuffer, with positions relative to the camera.
// False unless both matrices are affine.
inline bool objectToClip(const float light[4][4], const float camera[3], const float world[4][4], Affine& out) {
    for (int j = 0; j < 4; ++j)
        if (light[j][3] != (j == 3) || world[j][3] != (j == 3)) return false;
    for (int j = 0; j < 4; ++j) {
        double p[3];
        for (int k = 0; k < 3; ++k) p[k] = double(world[j][k]) - (j == 3 ? double(camera[k]) : 0.0);
        for (int i = 0; i < 3; ++i) {
            out.m[i][j] = p[0] * light[0][i] + p[1] * light[1][i] + p[2] * light[2][i] + (j == 3 ? double(light[3][i]) : 0.0);
            if (!std::isfinite(out.m[i][j])) return false;
        }
    }
    return true;
}
inline bool invert(const Affine& a, Affine& out) {
    const auto& m = a.m;
    auto minor = [&](int r0, int c0, int r1, int c1) { return m[r0][c0] * m[r1][c1] - m[r0][c1] * m[r1][c0]; };
    const double c[3] = {minor(1, 1, 2, 2), -minor(1, 0, 2, 2), minor(1, 0, 2, 1)};
    const double det = m[0][0] * c[0] + m[0][1] * c[1] + m[0][2] * c[2];
    double scale = 1;
    for (int j = 0; j < 3; ++j) scale *= std::sqrt(m[0][j] * m[0][j] + m[1][j] * m[1][j] + m[2][j] * m[2][j]);
    // A collapsed axis cannot be undone.
    if (!(std::abs(det) > 1e-6 * scale) || !std::isfinite(1 / det)) return false;
    const double adjugate[3][3] = {{c[0], -minor(0, 1, 2, 2), minor(0, 1, 1, 2)},
                                   {c[1], minor(0, 0, 2, 2), -minor(0, 0, 1, 2)},
                                   {c[2], -minor(0, 0, 2, 1), minor(0, 0, 1, 1)}};
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) out.m[i][j] = adjugate[i][j] / det;
        out.m[i][3] = -(out.m[i][0] * m[0][3] + out.m[i][1] * m[1][3] + out.m[i][2] * m[2][3]);
    }
    return true;
}

inline Affine compose(const Affine& a, const Affine& b) {
    Affine out;
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 4; ++j)
            out.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + (j == 3 ? a.m[i][3] : 0.0);
    return out;
}
inline bool mirrored(const Affine& a) {
    const auto& m = a.m;
    return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]) < 0;
}
} // namespace sotr
