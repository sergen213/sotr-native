#include "menu.hpp"
#include "engine.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <link.h>
#include <mutex>
#include <new>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

namespace sotr {
namespace {
// Linux x86-64 GMenuOptionContainerDisplay and Graphics share one read-only page.
constexpr uintptr_t displayTable = 0x3a02308, graphicsTable = 0x3a025c0;
constexpr uintptr_t initSlot = graphicsTable + 0x130, changeSlot = graphicsTable + 0x150;
constexpr uintptr_t nativeDisplayInit = 0x1226ba0, nativeGraphicsInit = 0x1226db0, nativeChange = 0x11e3600;
constexpr uintptr_t nativeShow = 0x1241330, nativeDisplayChange = 0x11e7fc0;
constexpr unsigned idLimit = 0x81; // Fixed-size native option arrays.
constexpr unsigned modifierId = 0x3b, casId = 0x7e;
constexpr unsigned presetId = 0x44, shadowQualityId = 0x47, aoId = 0x49;
// Native Graphics removes HBAO+ (2) at 0x11e2ecd. Index 2 is UI-only here.
constexpr unsigned btao = 1, cortaoIndex = 2;
// Each tab has its own cell map. Borrow IDs that only the other tab uses,
// never overwriting a stock row: Graphics IDs on Display and the reverse.
constexpr unsigned rowIds[] = {0x44, 0x45, 0x46, 0x47, 0x80, 0x36, 0x37, 0x7d, 0x7e};
constexpr unsigned rowCount = sizeof(rowIds) / sizeof(*rowIds);
constexpr unsigned upscalerRow = 0, qualityRow = 1, generationRow = 2, latencyRow = 3;
constexpr unsigned displayCount = 4, shadowRow = displayCount;
constexpr unsigned rowIndex(unsigned id) {
    for (unsigned i = 0; i < rowCount; ++i)
        if (rowIds[i] == id) return i;
    return rowCount;
}
static_assert([] {
    for (unsigned i = 0; i < rowCount; ++i)
        if (rowIds[i] >= idLimit || rowIndex(rowIds[i]) != i) return false;
    return true;
}());

template<class T>
T& field(void* object, size_t offset) {
    return *reinterpret_cast<T*>(static_cast<std::byte*>(object) + offset);
}

// PCGraphicsSettings localization keys use the same ASCII fold as 0x11e1ae0.
constexpr uint64_t textKey(const char* name) {
    uint64_t key = 0;
    for (; *name; ++name) {
        unsigned c = *name;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        key ^= (key << 5) + (key >> 2) + c;
    }
    return key;
}

struct Choice {
    uint64_t key;
    uint32_t value, flags;
    uint64_t extra;
};
struct Row {
    uint32_t id, reserved;
    uint64_t label;
    uint32_t type, padding;
    uint64_t hint;
    std::byte previewAndSlider[0x64];
    uint32_t count;
    const Choice* choices;
    std::byte layout[0x20];
};
struct Group {
    const Row* rows;
    uint32_t count, reserved;
};
struct Panel {
    std::byte layout[0x20];
    const Group* groups;
    uint32_t count, reserved;
};
static_assert(sizeof(Choice) == 24 && sizeof(Row) == 0xb0 && offsetof(Row, choices) == 0x88);
static_assert(sizeof(Group) == 16 && sizeof(Panel) == 0x30);

// The native resolution and refresh-rate spinners use literal strings rather
// than localization keys. Cell +0x200 copies these records (0x11e42c0).
struct Literal {
    uint32_t length, padding, bytes, capacity;
    const char* text;
    uint64_t flags, extra;
    template<size_t N> constexpr Literal(const char (&name)[N])
        : length(N - 1), padding(0), bytes(N), capacity(N), text(name), flags(0), extra(0) {}
    explicit Literal(const Choice& choice) : Literal("") {
        // Resolve the stock localization keys just as the keyed spinner does at 0x11df2cd.
        const auto localize = reinterpret_cast<const char* (*)(uint64_t, bool*, bool)>(0x140fdc0);
        text = localize(choice.key, nullptr, true);
        length = std::strlen(text);
        bytes = capacity = length + 1;
        flags = choice.flags;
        extra = choice.extra;
    }
};
struct LiteralList {
    uint32_t count, reserved;
    const Literal* items;
};
static_assert(sizeof(Literal) == 40 && sizeof(LiteralList) == 16);
struct ChoiceList {
    uint32_t count, reserved;
    const Choice* items;
};
static_assert(sizeof(ChoiceList) == 16 && offsetof(ChoiceList, items) == 8);
using SetChoices = void (*)(void*, const LiteralList*, bool, unsigned);
// By the numbers in menu.hpp.
constexpr Literal upscalerNames[] = {"Off", "FSR 3.1.4", "FSR 4.1.2 INT8", "FSR 4.1.2 Lite", "XeSS"};
constexpr Literal generatorNames[] = {"Off", "FSR 2x", "XeSS 2x", "FSR 3x", "XeSS 4x"};
constexpr Literal latencyNames[] = {"Off", "AMD Anti-Lag 2", "Intel XeLL"};
constexpr Literal gradeNames[] = {"Off", "Medium", "High", "Ultra"};
// ResolutionModifier is an area fraction in thousandths, not a linear percentage. AMD and Intel
// give the same names to different fractions; zero: that vendor has no such mode. The game rounds
// down, so the last one is a little more than a ninth, below which XeSS refuses to work.
constexpr struct Preset { Literal name; unsigned fsr, xess; } presets[] = {
    {"Native AA", 1000, 1000}, {"Ultra Quality Plus", 0, 592}, {"Ultra Quality", 600, 444}, {"Quality", 450, 346},
    {"Balanced", 346, 250}, {"Performance", 250, 189}, {"Ultra Performance", 0, 112}};

// What a Display row offers right now. It depends on the device and on the other rows.
struct Choices {
    static constexpr unsigned limit = 8;
    unsigned count = 0;
    unsigned values[limit] = {};
    Literal names[limit] = {"", "", "", "", "", "", "", ""};
    void add(unsigned value, const Literal& name) {
        values[count] = value;
        names[count++] = name;
    }
    unsigned index(unsigned value) const { return std::find(values, values + count, value) - values; }
};
static_assert(sizeof(presets) / sizeof(*presets) < Choices::limit);

struct Option {
    Feature feature;
    char title[32];
    char hint[160];
};
struct TabRows {
    Row rows[idLimit];
    const Row* added = nullptr;
};
struct MenuData {
    Choice toggle[2] = {{textKey("PCGraphicsSettings_Off"), 0}, {textKey("PCGraphicsSettings_On"), 1}};
    Option options[rowCount] = {
        {Upscaling, "UPSCALER", "Renders fewer pixels and rebuilds the picture at full size. Requires TAA. FSR is made by AMD, XeSS by Intel."},
        {Upscaling, "UPSCALER QUALITY", "Native AA renders at full resolution. Lower quality modes render fewer pixels for higher frame rates."},
        {Generation, "FRAME GENERATION", "Shows one (2x), two (3x) or three (4x) generated images between two rendered ones. Requires TAA, turns on an upscaler, and XeSS also Intel XeLL."},
        {Latency, "LOW LATENCY", "Your input reaches the screen sooner: each frame starts as late as possible. XeSS Frame Generation needs Intel XeLL and selects it."},
        {SunShadows, "RAY-TRACED SHADOWS", "Traces nearby sun shadows or spotlight contact shadows. Higher quality smooths shadow edges at a cost to frame rate."},
        {IndirectLight, "RAY-TRACED GLOBAL ILLUMINATION", "Light bounces off nearby surfaces and takes on their color, and corners get darker. Higher quality traces more rays at a cost to frame rate."},
        {Reflections, "RAY-TRACED REFLECTIONS", "Smooth and wet surfaces also reflect what is not on the screen. Lowers the frame rate a little."},
        {AdaptiveRays, "ADAPTIVE RAY TRACING", "Skips shadow rays and smoothing that rarely change the picture, for a higher frame rate. Requires Ray-Traced Shadows."},
        {Diagnostics, "PERFORMANCE DIAGNOSTICS", "Writes GPU and CPU timings to ~/.local/state/sotr-native while you play. Slightly lowers the frame rate."}
    };
    char unavailable[80] = "Not available on the current graphics device or display configuration.";
    char aoHint[192] = "Ambient Occlusion darkens corners and creases. Choose BTAO for the original effect or CORTAO for contact shading based on nearby surfaces. Neither requires ray tracing.";
    TabRows display, graphics;
    const Row* aoRow = nullptr;
    RenderScale scale;
    unsigned custom = 0;
    // What the Display spinners hold. The renderer can withdraw a choice while they are on the screen.
    struct { unsigned count, values[Choices::limit]; } shown[displayCount] = {};
};
// Native cells borrow row and hint pointers, even during shutdown after the layer unloads.
// One process-lifetime block serves every visit; it contains no pointers into this module.
MenuData* menu;

using Init = void (*)(void*, const Panel*);
using Change = void (*)(void*, unsigned, unsigned);
const auto findCell = reinterpret_cast<void* (*)(void*, unsigned)>(0x11d8170);
const auto setValue = reinterpret_cast<void (*)(void*, unsigned, unsigned)>(0x11da830);
const auto setDisabled = reinterpret_cast<void (*)(void*, bool)>(0x11af7a0);
const auto setHint = reinterpret_cast<void (*)(void*, const char*)>(0x11db3c0);

// NxAppImpl::SetDisplaySettings validates a copy, queues it for the game
// thread and saves through NxSettingsImpl when applied. Never edit the live
// record or let a second input in the same tick discard another pending edit.
struct DisplaySettings {
    std::byte prefix[0x21];
    bool scaleLocked;
    std::byte mode[0x1e];
    uint32_t modifier;
    std::byte other[0x70];
};
static_assert(offsetof(DisplaySettings, modifier) == 0x40 && sizeof(DisplaySettings) == 0xb4);
const auto nxApp = reinterpret_cast<void* (*)()>(0x17fe3c0);
const DisplaySettings& displaySettings(void* app) {
    void* table = field<void*>(app, 0);
    using Pending = bool (*)(void*);
    using Get = const DisplaySettings* (*)(void*);
    if (field<Pending>(table, 0xf8)(app)) return field<DisplaySettings>(app, 0x5d0);
    return *field<Get>(table, 0xe8)(app);
}

unsigned fraction(const Preset& preset) { return upscaler() == XessUpscaler ? preset.xess : preset.fsr; }
const char* qualityName(unsigned modifier) {
    for (const auto& preset : presets)
        if (fraction(preset) == modifier) return preset.name.text;
    return "Custom";
}
// After a change of the upscaler: the same size of the picture under the other vendor's name.
unsigned closest(unsigned modifier) {
    unsigned lowest = 1000;
    for (const auto& preset : presets) {
        const unsigned f = fraction(preset);
        if (f && std::abs(int(f) - int(modifier)) * 50 <= int(modifier)) return f;
        if (f) lowest = std::min(lowest, f);
    }
    return std::max(modifier, lowest);
}

void applyScale(bool enabled) {
    void* app = nxApp();
    const auto& current = displaySettings(app);
    unsigned target = enabled ? menu->scale.quality : menu->scale.restore;
    if (target != current.modifier && !current.scaleLocked) {
        auto updated = current;
        updated.modifier = target;
        using Apply = void (*)(void*, const DisplaySettings*);
        field<Apply>(field<void*>(app, 0), 0xf0)(app, &updated);
    }
    std::fprintf(stderr, "[SOTR] Upscaler quality: %s modifier=%u\n",
                 enabled ? qualityName(target) : "Off", displaySettings(app).modifier);
}

// Keep Display's saved and editable copies in step with the upscaler. Otherwise
// applying a later display edit can undo the new render scale.
void syncModifier(void* container) {
    void* cell = findCell(container, modifierId);
    if (!cell) return;
    const auto& current = displaySettings(nxApp());
    auto* saved = field<DisplaySettings*>(container, 0x6d0);
    auto* editing = field<DisplaySettings*>(container, 0x6e0);
    saved->modifier = editing->modifier = current.modifier;
    const auto setSlider = reinterpret_cast<void (*)(void*, unsigned, float)>(0x11dac80);
    setSlider(container, modifierId, static_cast<float>(current.modifier));
    setDisabled(cell, selected(Upscaling) || editing->scaleLocked);
}

// The two rows with Off, Medium, High and Ultra, and all others with Off and On.
bool graded(Feature f) { return f == SunShadows || f == IndirectLight; }
unsigned level(Feature f) { return f == SunShadows ? shadowQuality() : f == IndirectLight ? lightQuality() : selected(f); }

Choices choicesOf(unsigned row) {
    Choices choices;
    auto offer = [&](Feature f, const auto& names) {
        for (unsigned i = 0; i < std::size(names); ++i)
            if (offered(f, i)) choices.add(i, names[i]);
    };
    if (row == upscalerRow) offer(Upscaling, upscalerNames);
    else if (row == generationRow) {
        for (unsigned i : {NoGenerator, FsrGenerator, FsrThree, XessGenerator, XessFour})
            if (offered(Generation, i)) choices.add(i, generatorNames[i]);
    } else if (row == latencyRow && madeByXess(generator())) choices.add(XeLL, latencyNames[XeLL]);
    else if (row == latencyRow) offer(Latency, latencyNames);
    else {
        for (const auto& preset : presets)
            if (const unsigned f = fraction(preset)) choices.add(f, preset.name);
        if (menu->custom) choices.add(menu->custom, "Custom");
    }
    return choices;
}

void syncDisplay(void* container) {
    for (unsigned i = 0; i < displayCount; ++i) {
        void* cell = findCell(container, rowIds[i]);
        if (!cell) continue;
        const auto choices = choicesOf(i);
        const unsigned value = i == upscalerRow ? upscaler() : i == generationRow ? generator() : i == latencyRow ? lowLatency() : menu->scale.quality;
        const unsigned index = std::min(choices.index(value), choices.count - 1);
        const bool locked = i == qualityRow ? !selected(Upscaling) || displaySettings(nxApp()).scaleLocked
                                            : choices.count < 2; // Nothing works here, or XeSS needs XeLL.
        auto& shown = menu->shown[i];
        if (shown.count == choices.count && std::equal(choices.values, choices.values + choices.count, shown.values)) {
            setValue(container, rowIds[i], index);
        } else {
            const LiteralList list{choices.count, 0, choices.names};
            field<SetChoices>(field<void*>(cell, 0), 0x200)(cell, &list, locked, index);
            shown.count = choices.count;
            std::copy_n(choices.values, choices.count, shown.values);
        }
        setDisabled(cell, locked);
    }
}

void showDisplay(void* container, bool visible) {
    reinterpret_cast<void (*)(void*, bool)>(nativeShow)(container, visible);
    if (visible && menu) {
        if (menu->display.added) syncDisplay(container);
        syncModifier(container);
    }
}

void showAoChoices(void* cell) {
    const auto* choices = menu->aoRow->choices;
    const Literal names[] = {Literal(choices[0]), Literal(choices[btao]), "CORTAO"};
    static_assert(sizeof(names) / sizeof(*names) == cortaoIndex + 1);
    const LiteralList list{cortaoIndex + 1, 0, names};
    unsigned index = selected(Cortao) ? cortaoIndex : field<unsigned>(cell, 0x250);
    field<SetChoices>(field<void*>(cell, 0), 0x200)(cell, &list, field<bool>(cell, 0x270), index);
}

void initAo(void* container) {
    menu->aoRow = nullptr;
    if (!supported(Cortao)) return;
    void* cell = findCell(container, aoId);
    if (!cell) return;
    const auto* row = field<const Row*>(cell, 0x248);
    void* spinner = field<void*>(cell, 0x238);
    if (!row || row->type != 2 || !row->choices || row->count < 2 || !spinner ||
        field<unsigned>(spinner, 0xd8) != cortaoIndex ||
        row->choices[0].value != 0 || row->choices[btao].value != btao) return;
    menu->aoRow = row;
    setHint(cell, menu->aoHint);
    if (selected(Cortao) && field<unsigned>(cell, 0x250) != btao)
        reinterpret_cast<Change>(nativeChange)(container, aoId, btao);
    showAoChoices(cell);
}

void changeDisplay(void* container, unsigned id, unsigned value) {
    const unsigned i = rowIndex(id);
    if (menu && menu->display.added && i < displayCount) {
        void* cell = findCell(container, id);
        if (cell && field<const Row*>(cell, 0x248) == &menu->display.added[i]) {
            const auto f = menu->options[i].feature;
            const auto& shown = menu->shown[i];
            const unsigned before = upscaler();
            if (value >= shown.count) return;
            const unsigned choice = shown.values[value];
            if (i == qualityRow) {
                if (before && !displaySettings(nxApp()).scaleLocked) {
                    menu->scale.quality = choice;
                    applyScale(true);
                    selectScale(menu->scale);
                }
            } else {
                if (!before && choice && f != Latency) menu->scale.restore = displaySettings(nxApp()).modifier;
                select(f, choice, menu->scale);
                if (const unsigned now = upscaler(); now != before) {
                    menu->custom = 0;
                    if (now) menu->scale.quality = closest(menu->scale.quality);
                    if (now && !std::strcmp(qualityName(menu->scale.quality), "Custom")) menu->custom = menu->scale.quality;
                    applyScale(now != NoUpscaler);
                    selectScale(menu->scale);
                }
            }
            syncDisplay(container); // One row can change the others.
            if (i == qualityRow || before != upscaler()) syncModifier(container);
            return;
        }
    }
    const bool controlled = menu && selected(Upscaling);
    if (id != modifierId || !controlled)
        reinterpret_cast<Change>(nativeDisplayChange)(container, id, value);
    // Changing another display option can re-enable the stock slider.
    if (controlled) {
        if (void* cell = findCell(container, modifierId)) setDisabled(cell, true);
    }
}

void syncGraphics(void* container) {
    // The renderer still needs the native shadow maps for uncovered geometry.
    // Lock only the control, preserving its value for when RT is switched off.
    if (void* cell = findCell(container, shadowQualityId))
        setDisabled(cell, selected(SunShadows));
    for (unsigned i = shadowRow; i < rowCount; ++i) {
        const auto f = menu->options[i].feature;
        setValue(container, rowIds[i], level(f));
        if (f != AdaptiveRays) continue;
        if (void* cell = findCell(container, rowIds[i])) setDisabled(cell, !selected(SunShadows));
    }
}

void change(void* container, unsigned id, unsigned value) {
    if (menu && menu->graphics.added) {
        if (id == shadowQualityId && selected(SunShadows)) return;
        const unsigned i = rowIndex(id);
        if (i >= shadowRow && i < rowCount) {
            void* cell = findCell(container, id);
            if (cell && field<const Row*>(cell, 0x248) == &menu->graphics.added[i - shadowRow]) {
                select(menu->options[i].feature, value, savedScale());
                syncGraphics(container);
                return;
            }
        }
    }
    void* ao = menu && menu->aoRow ? findCell(container, aoId) : nullptr;
    if (ao && field<const Row*>(ao, 0x248) != menu->aoRow) ao = nullptr;
    const bool enable = ao && id == aoId && value == cortaoIndex;
    if (ao) {
        if (id == aoId && value > cortaoIndex) return;
        // Every stock graphics edit rebuilds AO from its keyed choices. Restore them
        // first, keeping the UI-only index out of both the cache and the settings.
        if (field<unsigned>(ao, 0x250) == cortaoIndex) setValue(container, aoId, btao);
        const ChoiceList stock{cortaoIndex, 0, menu->aoRow->choices};
        using SetStock = void (*)(void*, const ChoiceList*, bool, unsigned);
        field<SetStock>(field<void*>(ao, 0), 0x1f8)(ao, &stock, false, field<unsigned>(ao, 0x250));
    }
    reinterpret_cast<Change>(nativeChange)(container, id, enable ? btao : value);
    if (id == presetId || id == aoId) select(Cortao, enable, savedScale());
    if (ao && supported(Cortao)) showAoChoices(ao);
    if (menu && menu->graphics.added) syncGraphics(container);
}

const Row* spinnerTemplate(const Panel& panel, bool display) {
    if (!panel.groups || !panel.count || panel.count > idLimit) return nullptr;
    const Row* spinner = nullptr;
    for (unsigned g = 0; g < panel.count; ++g) {
        const Group& group = panel.groups[g];
        if (group.count > idLimit || (group.count && !group.rows)) return nullptr;
        for (unsigned j = 0; j < group.count; ++j) {
            const Row& row = group.rows[j];
            const unsigned added = rowIndex(row.id);
            if (display ? added < displayCount : added >= shadowRow && added < rowCount) {
                std::fprintf(stderr, "[SOTR] Native option ID 0x%x already in use\n", row.id);
                return nullptr;
            }
            if (!spinner && row.type == 2) spinner = &row;
        }
    }
    return spinner;
}

// Cells retain the group's row pointers. Keep the two tabs' rows separate
// and insert inside the stock group so there is no extra separator.
Row* insertAfter(TabRows& tab, Group* groups, unsigned groupCount, unsigned anchor, unsigned count) {
    for (unsigned g = 0; g < groupCount; ++g) {
        Group& group = groups[g];
        if (group.count + count > idLimit) continue;
        for (unsigned j = 0; j < group.count; ++j) {
            if (group.rows[j].id != anchor) continue;
            const unsigned split = j + 1;
            Row* added = tab.rows + split;
            std::memcpy(tab.rows, group.rows, split * sizeof(Row));
            std::memcpy(added + count, group.rows + split, (group.count - split) * sizeof(Row));
            group.rows = tab.rows;
            group.count += count;
            return added;
        }
    }
    return nullptr;
}

void init(void* container, const Panel* panel) {
    const bool display = field<uintptr_t>(container, 0) == displayTable;
    auto original = reinterpret_cast<Init>(display ? nativeDisplayInit : nativeGraphicsInit);
    const Row* spinner = panel ? spinnerTemplate(*panel, display) : nullptr;
    if (!spinner) return original(container, panel);
    if (!menu) menu = new (std::nothrow) MenuData;
    if (!menu) return original(container, panel);

    Group groups[idLimit];
    std::memcpy(groups, panel->groups, panel->count * sizeof(Group));
    Panel expanded = *panel;
    expanded.groups = groups;
    const unsigned first = display ? 0 : shadowRow, end = display ? displayCount : rowCount;
    TabRows& tab = display ? menu->display : menu->graphics;
    Row* added = insertAfter(tab, groups, panel->count, display ? casId : shadowQualityId, end - first);
    tab.added = added;
    if (!added) return original(container, panel);
    for (unsigned i = first; i < end; ++i) {
        Row& row = added[i - first];
        row = {};
        row.id = rowIds[i];
        row.label = spinner->label;
        row.type = 2;
        row.count = 2;
        row.choices = menu->toggle;
        std::memcpy(row.layout, spinner->layout, sizeof(row.layout));
    }
    original(container, &expanded);
    field<const Panel*>(container, 0x1d0) = panel; // The loader retains its argument.

    // The game's persisted modifier is authoritative while FSR is on. Keep
    // the last preset separately when off, including legacy non-preset scales.
    if (display) {
        for (auto& shown : menu->shown) shown.count = 0;
        menu->scale = savedScale();
        if (selected(Upscaling) || !menu->scale.quality)
            menu->scale.quality = displaySettings(nxApp()).modifier;
        menu->custom = std::strcmp(qualityName(menu->scale.quality), "Custom") ? 0 : menu->scale.quality;
    }

    unsigned created = 0;
    for (unsigned i = first; i < end; ++i) {
        void* cell = findCell(container, rowIds[i]);
        if (!cell || field<const Row*>(cell, 0x248) != &added[i - first]) continue;
        const Option& option = menu->options[i];
        void* label = field<void*>(cell, 0x240);
        if (label) {
            using SetText = void (*)(void*, const char*, int, int, int);
            field<SetText>(field<void*>(label, 0), 0x80)(label, option.title, 0, 0, 1);
        }
        const bool usable = supported(option.feature);
        if (graded(option.feature)) {
            const LiteralList names{4, 0, gradeNames};
            field<SetChoices>(field<void*>(cell, 0), 0x200)(cell, &names, !usable, level(option.feature));
        }
        setHint(cell, usable ? option.hint : menu->unavailable);
        setDisabled(cell, !usable);
        ++created;
    }
    if (display) {
        syncDisplay(container);
        syncModifier(container);
        const auto& current = displaySettings(nxApp());
        std::fprintf(stderr, "[SOTR] Display: %u native options added; quality: %s modifier=%u locked=%d\n",
                     created, qualityName(menu->scale.quality), current.modifier, current.scaleLocked);
    } else {
        initAo(container);
        syncGraphics(container);
        std::fprintf(stderr, "[SOTR] Graphics: %u native options added\n", created);
    }
}

int matchingTables(dl_phdr_info* info, size_t, void*) {
    if (info->dlpi_addr || *info->dlpi_name) return 0;
    for (unsigned i = 0; i < info->dlpi_phnum; ++i) {
        const auto& p = info->dlpi_phdr[i];
        if (p.p_type == PT_LOAD && p.p_flags == PF_R && p.p_vaddr <= displayTable &&
            p.p_vaddr + p.p_filesz >= changeSlot + sizeof(uintptr_t)) return 1;
    }
    return 0;
}

std::mutex hookLock;
bool installed;
bool patch(bool install) {
    std::lock_guard lock(hookLock);
    if (installed == install || (install && !(knownGame() && dl_iterate_phdr(matchingTables, nullptr)))) return installed;
    struct Hook { uintptr_t slot, original, replacement; };
    const Hook hooks[] = {
        {displayTable + 0x20, nativeShow, reinterpret_cast<uintptr_t>(&showDisplay)},
        {displayTable + 0x130, nativeDisplayInit, reinterpret_cast<uintptr_t>(&init)},
        {displayTable + 0x150, nativeDisplayChange, reinterpret_cast<uintptr_t>(&changeDisplay)},
        {changeSlot, nativeChange, reinterpret_cast<uintptr_t>(&change)},
        {initSlot, nativeGraphicsInit, reinterpret_cast<uintptr_t>(&init)}
    };
    if (install) {
        for (const auto& hook : hooks)
            if (__atomic_load_n(reinterpret_cast<uintptr_t*>(hook.slot), __ATOMIC_ACQUIRE) != hook.original)
                return false;
    }

    const long size = sysconf(_SC_PAGESIZE);
    if (size <= 0) return installed;
    auto* page = reinterpret_cast<void*>(initSlot & ~uintptr_t(size - 1));
    if (mprotect(page, size, PROT_READ | PROT_WRITE) != 0) {
        std::perror("[SOTR] Graphics vtable");
        return installed;
    }
    for (const auto& hook : hooks) {
        auto* slot = reinterpret_cast<uintptr_t*>(hook.slot);
        if (install) __atomic_store_n(slot, hook.replacement, __ATOMIC_RELEASE);
        else {
            // Do not undo a different layer's subsequent changes.
            auto expected = hook.replacement;
            __atomic_compare_exchange_n(slot, &expected, hook.original, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
        }
    }
    installed = install;
    if (mprotect(page, size, PROT_READ) != 0) std::perror("[SOTR] Restoring graphics vtable protection");
    return installed;
}
} // namespace

bool installMenu() { return patch(true); }
void removeMenu() { patch(false); }

bool inGameplay() {
    // The manager's active menu ID is -1 between screens. Its lifetime belongs
    // to the game thread; do not dereference a stale object during teardown.
    if (!installed) return false;
    auto manager = __atomic_load_n(reinterpret_cast<uintptr_t*>(0x4838318), __ATOMIC_ACQUIRE);
    if (!manager) return false;
    int32_t screen;
    iovec dest{&screen, sizeof(screen)}, src{reinterpret_cast<void*>(manager + 0x7a8), sizeof(screen)};
    return process_vm_readv(getpid(), &dest, 1, &src, 1, 0) == sizeof(screen) && screen == -1;
}
} // namespace sotr
