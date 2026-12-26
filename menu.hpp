#pragma once

namespace sotr {
enum Feature : unsigned { Upscaling, Generation, SunShadows, AntiLag, Cortao, AdaptiveRays, Diagnostics, IndirectLight, Reflections, FeatureCount };
bool supported(Feature);
bool selected(Feature);
unsigned upscaler(); // Effective mode: 0 Off, 1 FSR 3.1.4, 2 FSR 4.1.2 INT8, 3 FSR 4.1.2 Lite.
bool fsr4Supported();
void disableFsr4();
unsigned shadowQuality(); // 0 Off, 1 Medium, 2 High, 3 Ultra.
unsigned lightQuality(); // The same for global illumination.
struct RenderScale {
    unsigned quality = 0; // Zero until the first read of the game's ResolutionModifier.
    unsigned restore = 1000;
};
RenderScale savedScale();
void selectScale(RenderScale);
void select(Feature, unsigned, RenderScale);
void configureGraphics(bool fsr, bool generation, bool shadows, bool antiLag, bool cortao, bool fsr4, bool light);
bool inGameplay();
bool installMenu();
void removeMenu();
}
