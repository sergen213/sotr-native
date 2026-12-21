#pragma once

namespace sotr {
enum Feature : unsigned { Upscaling, Generation, SunShadows, AntiLag, Cortao, FeatureCount };
bool supported(Feature);
bool selected(Feature);
unsigned shadowQuality(); // 0 Off, 1 Medium, 2 High, 3 Ultra.
struct RenderScale {
    unsigned quality = 0; // Zero until the first read of the game's ResolutionModifier.
    unsigned restore = 1000;
};
RenderScale savedScale();
void select(Feature, unsigned, RenderScale);
void configureGraphics(bool fsr, bool generation, bool shadows, bool antiLag, bool cortao);
bool inGameplay();
bool installMenu();
void removeMenu();
}
