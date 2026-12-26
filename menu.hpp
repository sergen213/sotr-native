#pragma once

namespace sotr {
enum Feature : unsigned { Upscaling, Generation, SunShadows, Latency, Cortao, AdaptiveRays, Diagnostics, IndirectLight, Reflections, FeatureCount };
// The choices of the first rows, by technology. Their order is the order in the menu and in the settings file.
enum Upscaler : unsigned { NoUpscaler, Fsr3, Fsr4Int8, Fsr4Lite, XessUpscaler };
enum Generator : unsigned { NoGenerator, FsrGenerator, XessGenerator };
enum LowLatency : unsigned { NoLatency, AntiLag, XeLL };

// What this device, driver and installation can do.
struct Abilities {
    bool fsr : 1, fsr4 : 1, xess : 1, generation : 1, xessGeneration : 1, antiLag : 1;
    bool xell : 1; // Also without XeSS frame generation, which only Intel's own cards can.
    bool shadows : 1, light : 1, cortao : 1;
};
void configureGraphics(Abilities);

// Whether the row can be set to this. Zero is Off.
bool offered(Feature, unsigned choice);
bool supported(Feature); // Anything but Off.
bool selected(Feature);  // Effective: supported and not Off.
// The effective choice: what was selected, or the next best when that does not work here.
unsigned upscaler();
unsigned generator();
unsigned lowLatency();
unsigned shadowQuality(); // 0 Off, 1 Medium, 2 High, 3 Ultra.
unsigned lightQuality(); // The same for global illumination.
// Take a choice out of the menu for this session after it failed. The saved selection stays.
void withdraw(Feature, unsigned choice);

struct RenderScale {
    unsigned quality = 0; // Zero until the first read of the game's ResolutionModifier.
    unsigned restore = 1000;
};
RenderScale savedScale();
void selectScale(RenderScale);
void select(Feature, unsigned choice, RenderScale);
bool inGameplay();
bool installMenu();
void removeMenu();
}
