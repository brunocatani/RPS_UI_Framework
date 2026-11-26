#pragma once

// RPS UI's own settings, Documents\My Games\Fallout4VR\Mods_Config\RPS_UI_Framework\RPS_UI.toml,
// and the theme it names (ThemeStore.h).
//
// Thread model: start() reads both files, and Mods Config FO4 VR's
// ModsConfigFO4VR.toml for its pointer and its panel's place, on the plugin load thread, then a
// watcher thread polls their write times and rereads them after an edit (Mods
// Config FO4 VR's Save or a text editor). Each read publishes a new immutable
// Snapshot; render and input threads take the current one with current(),
// lock-free, and never touch the files.
//
// Previews (Mods Config's live preview, ModsConfigClient.h) arrive on the game
// thread. They are kept under a lock and wake the watcher, which lays them over
// the file's values and publishes the next Snapshot; only the watcher reads the
// settings store and theme files.

#include "ThemeStore.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace rpsui::settings
{
    // Mods Config FO4 VR's pointer: [Pointer] of its ModsConfigFO4VR.toml, which RPS UI reads and never
    // writes, so every panel is pointed at and shows its ray and mark as Mods Config's menu does, and one
    // tuning moves both. Lengths are game units, colors RGBA 0 to 1. The defaults are Mods Config's.
    struct PointerStyle
    {
        // The ray on the wand's UI node: position, then pitch, roll and yaw in degrees, for the right hand.
        float rayPosition[3]{ -2.0f, 3.0f, -1.0f };
        float rayRotation[3]{ -18.0f, 0.0f, -5.0f };
        float rayColor[4]{ 190.0f / 255.0f, 1.0f, 190.0f / 255.0f, 200.0f / 255.0f };
        float rayWidth{ 0.2f };
        float rayMaxLength{ 25.0f };
        // Over this length the ray fades in at its start and out at its end.
        float rayFade{ 4.0f };
        float markColor[4]{ 215.0f / 255.0f, 1.0f, 215.0f / 255.0f, 180.0f / 255.0f };
        // The mark's radius on the panel, its border the outer markBorderWidth of it.
        float markSize{ 0.45f };
        float markBorderColor[4]{ 215.0f / 255.0f, 1.0f, 215.0f / 255.0f, 100.0f / 255.0f };
        float markBorderWidth{ 0.08f };
    };

    // Mods Config FO4 VR's menu placement: [Panel] of ModsConfigFO4VR.toml, read and never written, so a
    // panel opened in front of the player (Framework getOpeningPose) and a Curved panel look as Mods
    // Config's menu does, and one tuning moves both. Game units and degrees; the defaults are Mods
    // Config's, with its own bounds (its Config.cpp).
    struct PanelPlacement
    {
        // The middle of the panel: this far in front of the eyes and this much above them.
        float distance{ 160.0f };
        float height{ -40.0f };
        // The top tilted back, in degrees.
        float tilt{ 6.0f };
        // The curve radius over the distance: 1 has the sides as far from the eyes as the middle, 0 is flat.
        float curve{ 1.0f };
        // World units per 48 canvas pixels of Mods Config's menu (its CANVAS_PIXELS_PER_UNIT).
        float scale{ 6.0f };

        [[nodiscard]] float curveRadius() const noexcept { return curve * distance; }
        // Game units per layout unit: a panel's layout shown at the size Mods Config shows its pixels.
        [[nodiscard]] float unitsPerLayoutUnit() const noexcept { return scale / 48.0f; }
    };

    struct Snapshot
    {
        // Texture pixels per layout unit at a panel's default size.
        float sharpness{ 1.5f };
        // Scales every UI controller pulse; 0 turns them off.
        float hapticStrength{ 0.6f };
        // How long a grip is held on a movable panel before it moves with the hand.
        float gripMoveSeconds{ 0.45f };
        // Never null once start() ran; its revision changes with every theme change.
        std::shared_ptr<const theme_store::ThemeData> theme;
        PointerStyle pointer;
        PanelPlacement panel;
        std::uint64_t revision{ 0 };
    };

    inline constexpr float kMinimumSharpness = 1.0f;
    inline constexpr float kMaximumSharpness = 3.0f;
    inline constexpr float kMinimumGripMoveSeconds = 0.2f;
    inline constexpr float kMaximumGripMoveSeconds = 1.5f;

    // Plugin load thread, once.
    void start() noexcept;
    // Any thread. Before start() its theme is null.
    [[nodiscard]] std::shared_ptr<const Snapshot> current() noexcept;

    // Game thread. A pending value of an RPS_UI.toml option ([table] key), shown until it is
    // discarded or the previews end; a table and key RPS_UI.toml does not have are ignored.
    void setPreview(std::string_view table, std::string_view key, std::string value) noexcept;
    void discardPreview(std::string_view table, std::string_view key) noexcept;
    void clearPreviews() noexcept;
    // Game thread, after RPS_UI.toml was saved: the previews end and the file is read at once.
    void endPreviewsAndReload() noexcept;

    // Game thread, after start(): the names of the theme files in Themes, alphabetical, with
    // the theme in use added when its file is gone. Lists the folder; never call it per frame.
    [[nodiscard]] std::vector<std::string> themeChoices();
}
