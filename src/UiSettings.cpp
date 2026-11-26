#include "PCH.h"

#include "Logger.h"
#include "UiSettings.h"

#include <RPS/Settings/Store.h>
#include <RPS_UI_Framework/ThemeDefaults.h>
#include <toml++/toml.hpp>

#include <ShlObj.h>

#include <condition_variable>
#include <map>

namespace rpsui::settings
{
    namespace
    {
        using namespace std::chrono_literals;

        constexpr std::string_view kDisplay = "Display";
        constexpr std::string_view kControls = "Controls";

        struct OptionPath
        {
            std::string_view table;
            std::string_view key;
        };
        // Every option of RPS_UI.toml, the only ones a preview may set.
        constexpr std::array kOptions{
            OptionPath{ kDisplay, "Theme" },
            OptionPath{ kDisplay, "Sharpness" },
            OptionPath{ kControls, "HapticStrength" },
            OptionPath{ kControls, "GripMoveSeconds" },
        };

        std::vector<RPS::Settings::Definition> definitions()
        {
            return {
                { std::string(kDisplay), "Theme", "Display",
                    "The theme every mod's panels draw with: a file in the Themes folder, without .toml.\n"
                    "Built in: Pip-Boy (the game's green), New Vegas (amber) and Vault-Tec (blue and yellow).\n"
                    "Copy one of their files under a new name to make your own; a name with no file starts as a\n"
                    "copy of Pip-Boy.",
                    RPS::Settings::Group::Player, RPS::Settings::ValueType::String, std::string(theme_defaults::kName) },
                { std::string(kDisplay), "Sharpness", "Display",
                    "Texture pixels for each unit of a panel's layout, at the panel's default size.\n"
                    "A panel shown larger gets more pixels, so it stays as sharp.\n"
                    "Higher is sharper text and uses more video memory. 1.0 to 3.0.",
                    RPS::Settings::Group::Player, RPS::Settings::ValueType::Float, "1.5" },
                { std::string(kControls), "HapticStrength", "Controls",
                    "How strongly the controller ticks when you press something on a panel, and every other\n"
                    "pulse a mod's panel asks for. 0 turns them off, 1 is the strongest. 0.0 to 1.0.",
                    RPS::Settings::Group::Player, RPS::Settings::ValueType::Float, "0.6" },
                { std::string(kControls), "GripMoveSeconds", "Controls",
                    "Seconds to hold grip on a panel that can be moved before it follows your hand; release to\n"
                    "place it. A shorter grip press is Back. 0.2 to 1.5.",
                    RPS::Settings::Group::Player, RPS::Settings::ValueType::Float, "0.45" },
            };
        }

        // Mods Config FO4 VR's settings file, beside RPS UI's folder in Mods_Config.
        [[nodiscard]] std::filesystem::path modsConfigFile(const std::filesystem::path& directory)
        {
            return directory.empty() ? std::filesystem::path() : directory.parent_path() / L"ModsConfigFO4VR" / L"ModsConfigFO4VR.toml";
        }

        // Fills out with count finite numbers of an array; leaves it as it is otherwise.
        void readNumbers(const toml::node* node, float* out, std::size_t count)
        {
            const auto* array = node ? node->as_array() : nullptr;
            if (!array || array->size() != count) return;
            float values[4]{};
            for (std::size_t index = 0; index < count; ++index) {
                const auto number = (*array)[index].value<double>();
                if (!number || !std::isfinite(*number)) return;
                values[index] = static_cast<float>(*number);
            }
            std::copy_n(values, count, out);
        }

        // A color as Mods Config writes it, { rgb = [r, g, b], alpha = a } with each 0 to 255.
        void readColor(const toml::node_view<const toml::node> node, float (&out)[4])
        {
            const auto* table = node.as_table();
            const auto* rgb = table ? table->get_as<toml::array>("rgb") : nullptr;
            if (!rgb || rgb->size() != 3) return;
            float color[4]{ 0.0f, 0.0f, 0.0f, out[3] };
            for (std::size_t index = 0; index < 3; ++index) {
                const auto channel = (*rgb)[index].value<double>();
                if (!channel || !std::isfinite(*channel)) return;
                color[index] = static_cast<float>(std::clamp(*channel, 0.0, 255.0) / 255.0);
            }
            if (const auto alpha = table->get("alpha"); alpha) {
                const auto value = alpha->value<double>();
                if (!value || !std::isfinite(*value)) return;
                color[3] = static_cast<float>(std::clamp(*value, 0.0, 255.0) / 255.0);
            }
            std::copy_n(color, 4, out);
        }

        [[nodiscard]] float readLength(const toml::node_view<const toml::node> node, float fallback, float maximum)
        {
            const auto value = node.value<double>();
            return value && std::isfinite(*value) ? std::clamp(static_cast<float>(*value), 0.0f, maximum) : fallback;
        }

        struct ModsConfigLook
        {
            PointerStyle pointer;
            PanelPlacement panel;
        };

        // A number of Mods Config's [Panel], with its lower bound; its default when missing or unreadable.
        [[nodiscard]] float readPanelNumber(const toml::node_view<const toml::node> node, float fallback, float minimum)
        {
            const auto value = node.value<double>();
            return value && std::isfinite(*value) ? (std::max)(static_cast<float>(*value), minimum) : fallback;
        }

        // Mods Config's [Pointer] and [Panel]: its defaults where the file, a table or a value is missing or
        // unreadable. Watcher (or load thread at start) only; reads the file and never writes it.
        [[nodiscard]] ModsConfigLook readModsConfig(const std::filesystem::path& file)
        {
            ModsConfigLook look;
            auto& style = look.pointer;
            std::error_code error;
            if (file.empty() || !std::filesystem::exists(file, error)) return look;
            try {
                const toml::table document = toml::parse_file(file.native());
                const auto panel = document["Panel"];
                auto& placement = look.panel;
                placement.scale = readPanelNumber(panel["fScale"], placement.scale, 1.0f);
                placement.distance = readPanelNumber(panel["fDistance"], placement.distance, 20.0f);
                placement.height = readPanelNumber(panel["fHeight"], placement.height, -1.0e4f);
                placement.tilt = readPanelNumber(panel["fTilt"], placement.tilt, -90.0f);
                placement.curve = readPanelNumber(panel["fCurve"], placement.curve, 0.0f);
                const auto pointer = document["Pointer"];
                if (const auto* offset = pointer["tRayOffset"].as_table()) {
                    readNumbers(offset->get("pos"), style.rayPosition, 3);
                    readNumbers(offset->get("rot"), style.rayRotation, 3);
                }
                readColor(pointer["cRayColor"], style.rayColor);
                style.rayWidth = readLength(pointer["fRayWidth"], style.rayWidth, 5.0f);
                style.rayMaxLength = readLength(pointer["fRayMaxLength"], style.rayMaxLength, 500.0f);
                style.rayFade = readLength(pointer["fRayFade"], style.rayFade, 500.0f);
                readColor(pointer["cMarkColor"], style.markColor);
                style.markSize = readLength(pointer["fMarkSize"], style.markSize, 5.0f);
                readColor(pointer["cMarkBorderColor"], style.markBorderColor);
                style.markBorderWidth = readLength(pointer["fMarkBorderWidth"], style.markBorderWidth, 5.0f);
            } catch (const std::exception& failure) {
                log::warn("Mods Config FO4 VR's pointer and panel settings could not be read ({}); its defaults apply", failure.what());
                return ModsConfigLook{};
            }
            return look;
        }

        // Preview values by "table.key", as RPS::Settings::settingPath names them.
        using Previews = std::map<std::string, std::string, std::less<>>;

        struct State
        {
            std::atomic<std::shared_ptr<const Snapshot>> current{ std::make_shared<const Snapshot>() };
            // Written once by start() on the load thread, read-only afterwards.
            std::filesystem::path directory;
            // Load thread once, then only the watcher.
            std::unique_ptr<RPS::Settings::Store> store;
            std::string themeName;
            std::filesystem::path themeFile;
            std::uint64_t themeRevision{ 0 };
            // Watcher (or load thread at start) only.
            ModsConfigLook modsConfig;
            std::jthread watcher;
            // Guarded by requestMutex: written on the game thread, taken by the watcher,
            // which wake rouses.
            std::mutex requestMutex;
            std::condition_variable_any wake;
            Previews previews;
            bool previewsChanged{ false };
            bool readFileNow{ false };
        };

        [[nodiscard]] State& state() noexcept
        {
            static auto* value = new State();
            return *value;
        }

        [[nodiscard]] std::filesystem::path configDirectory()
        {
            PWSTR documents{};
            if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents))) return {};
            const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(documents, &CoTaskMemFree);
            return std::filesystem::path(documents) / L"My Games" / L"Fallout4VR" / L"Mods_Config" / L"RPS_UI_Framework";
        }

        [[nodiscard]] bool knownOption(std::string_view table, std::string_view key) noexcept
        {
            return std::ranges::any_of(kOptions, [&](const OptionPath& option) { return option.table == table && option.key == key; });
        }

        // An option's text: its preview, else the file's value; null when neither has one.
        [[nodiscard]] const std::string* valueText(const RPS::Settings::Store& store, const Previews& previews,
            std::string_view table, std::string_view key)
        {
            if (const auto preview = previews.find(RPS::Settings::settingPath(table, key)); preview != previews.end())
                return &preview->second;
            const auto* setting = store.find(table, key);
            return setting ? &setting->value : nullptr;
        }

        [[nodiscard]] float floatValue(const RPS::Settings::Store& store, const Previews& previews, std::string_view table,
            std::string_view key, float fallback, float minimum, float maximum)
        {
            const auto* text = valueText(store, previews, table, key);
            if (!text) return fallback;
            float value = fallback;
            try {
                value = std::stof(*text);
            } catch (...) {
                return fallback;
            }
            if (!std::isfinite(value)) return fallback;
            const float clamped = std::clamp(value, minimum, maximum);
            if (clamped != value) log::warn("RPS UI setting {}.{} = {} is outside {} to {}; using {}", table, key, value, minimum, maximum, clamped);
            return clamped;
        }

        // Publishes a new snapshot of the store's last values with the previews over them,
        // reading the theme when its name changed or reloadTheme is set. reason names a file
        // read in the log and is empty for a preview. Watcher (or load thread at start) only.
        void publish(std::string_view reason, bool reloadTheme)
        {
            auto& value = state();
            Previews previews;
            {
                std::scoped_lock lock(value.requestMutex);
                previews = value.previews;
            }
            const auto& store = *value.store;
            const auto previous = value.current.load(std::memory_order_acquire);
            auto next = std::make_shared<Snapshot>();
            next->sharpness = floatValue(store, previews, kDisplay, "Sharpness", next->sharpness, kMinimumSharpness, kMaximumSharpness);
            next->hapticStrength = floatValue(store, previews, kControls, "HapticStrength", next->hapticStrength, 0.0f, 1.0f);
            next->gripMoveSeconds = floatValue(store, previews, kControls, "GripMoveSeconds", next->gripMoveSeconds,
                kMinimumGripMoveSeconds, kMaximumGripMoveSeconds);
            const auto* themeText = valueText(store, previews, kDisplay, "Theme");
            const std::string themeName = themeText ? *themeText : std::string(theme_defaults::kName);
            if (reloadTheme || !previous->theme || themeName != value.themeName) {
                next->theme = theme_store::load(value.directory, themeName, ++value.themeRevision);
                value.themeName = themeName;
                value.themeFile = next->theme->file;
            } else {
                next->theme = previous->theme;
            }
            next->pointer = value.modsConfig.pointer;
            next->panel = value.modsConfig.panel;
            next->revision = store.revision();
            // A file read is logged; a preview is not, as a slider drag sends many.
            if (!reason.empty())
                log::info("RPS UI settings {}: theme '{}', sharpness {:.2f}, haptic strength {:.2f}, grip move {:.2f} s, previews {}",
                    reason, next->theme->theme.name, next->sharpness, next->hapticStrength, next->gripMoveSeconds, previews.size());
            value.current.store(std::move(next), std::memory_order_release);
        }

        // Reads RPS_UI.toml, then publishes. Throws on a store failure.
        void load(bool startup, bool reloadTheme)
        {
            auto& value = state();
            value.store->load(startup);
            for (const auto& notice : value.store->notices()) log::info("{}", notice);
            for (const auto& message : value.store->messages()) log::warn("{}", message);
            publish(startup ? "loaded" : "reloaded", reloadTheme);
        }

        // Polls the files, RPS_UI.toml, the theme it names and Mods Config's settings, and wakes
        // at once for a preview or a Save.
        void watch(std::stop_token stop, std::filesystem::path settingsFile)
        {
            auto& value = state();
            std::error_code error;
            auto settingsWritten = std::filesystem::last_write_time(settingsFile, error);
            auto themeFile = value.themeFile;
            auto themeWritten = std::filesystem::last_write_time(themeFile, error);
            const auto pointerFile = modsConfigFile(value.directory);
            auto pointerWritten = std::filesystem::last_write_time(pointerFile, error);
            while (!stop.stop_requested()) {
                bool previewsChanged = false;
                bool readFileNow = false;
                {
                    std::unique_lock lock(value.requestMutex);
                    (void)value.wake.wait_for(lock, stop, 250ms, [&] { return value.previewsChanged || value.readFileNow; });
                    previewsChanged = std::exchange(value.previewsChanged, false);
                    readFileNow = std::exchange(value.readFileNow, false);
                }
                if (stop.stop_requested()) break;
                error.clear();
                const auto settingsNow = std::filesystem::last_write_time(settingsFile, error);
                const bool settingsChanged = !error && settingsNow != settingsWritten;
                error.clear();
                const auto themeNow = std::filesystem::last_write_time(themeFile, error);
                const bool themeChanged = !error && themeNow != themeWritten;
                const bool readFiles = readFileNow || settingsChanged || themeChanged;
                error.clear();
                const auto pointerNow = std::filesystem::last_write_time(pointerFile, error);
                const bool pointerChanged = !error && pointerNow != pointerWritten;
                if (!readFiles && !previewsChanged && !pointerChanged) continue;
                // An editor's write: let it finish before reading. A Save has finished writing.
                if ((readFiles && !readFileNow) || pointerChanged) {
                    std::this_thread::sleep_for(250ms);
                    if (stop.stop_requested()) break;
                }
                if (pointerChanged) {
                    value.modsConfig = readModsConfig(pointerFile);
                    pointerWritten = pointerNow;
                    log::info("Mods Config FO4 VR's pointer and panel settings reread");
                }
                try {
                    if (readFiles)
                        load(false, themeChanged);
                    else
                        publish({}, false);
                } catch (const std::exception& failure) {
                    log::warn("RPS UI settings could not be reread: {}; the last values stay", failure.what());
                }
                // The theme file may have changed with the name; take both times after the read.
                settingsWritten = std::filesystem::last_write_time(settingsFile, error);
                themeFile = value.themeFile;
                themeWritten = std::filesystem::last_write_time(themeFile, error);
            }
        }
    }

    void start() noexcept
    {
        auto& value = state();
        if (value.store) return;
        try {
            value.directory = configDirectory();
            value.modsConfig = readModsConfig(modsConfigFile(value.directory));
            if (value.directory.empty()) {
                log::warn("RPS UI settings: Documents is unavailable; built-in defaults apply");
                auto next = std::make_shared<Snapshot>();
                next->theme = theme_store::builtIn({}, ++value.themeRevision);
                value.current.store(std::move(next), std::memory_order_release);
                return;
            }
            value.store = std::make_unique<RPS::Settings::Store>(RPS::Settings::Files{
                .directory = value.directory,
                .modName = "RPS UI",
                .playerFileName = "RPS_UI.toml",
                .playerHeader =
                    "## RPS_UI.toml - RPS UI Framework options\n"
                    "## Every mod's world panels follow them. Change them on RPS UI Framework's page in Mods Config\n"
                    "## FO4 VR, or edit this file. Changes apply while the game runs.\n"
                    "## Each option has its help above it. Your own notes are kept when they start with a single #.\n",
            }, definitions());
            load(true, true);
        } catch (const std::exception& error) {
            log::error("RPS UI settings could not be read: {}; built-in defaults apply", error.what());
            if (!value.current.load()->theme) {
                auto next = std::make_shared<Snapshot>();
                next->theme = theme_store::builtIn(value.directory, ++value.themeRevision);
                value.current.store(std::move(next), std::memory_order_release);
            }
            if (!value.store) return;
        }
        value.watcher = std::jthread(watch, value.store->path(RPS::Settings::Group::Player));
    }

    std::shared_ptr<const Snapshot> current() noexcept
    {
        return state().current.load(std::memory_order_acquire);
    }

    void setPreview(std::string_view table, std::string_view key, std::string text) noexcept
    {
        if (!knownOption(table, key)) {
            log::warn("RPS UI preview of [{}] {} ignored: RPS_UI.toml has no such option", table, key);
            return;
        }
        auto& value = state();
        try {
            std::scoped_lock lock(value.requestMutex);
            auto& entry = value.previews[RPS::Settings::settingPath(table, key)];
            if (entry == text) return;
            entry = std::move(text);
            value.previewsChanged = true;
        } catch (...) {
            log::warn("RPS UI preview of [{}] {} could not be kept", table, key);
            return;
        }
        value.wake.notify_one();
    }

    void discardPreview(std::string_view table, std::string_view key) noexcept
    {
        auto& value = state();
        try {
            std::scoped_lock lock(value.requestMutex);
            const auto found = value.previews.find(RPS::Settings::settingPath(table, key));
            if (found == value.previews.end()) return;
            value.previews.erase(found);
            value.previewsChanged = true;
        } catch (...) {
            return;
        }
        value.wake.notify_one();
    }

    void clearPreviews() noexcept
    {
        auto& value = state();
        {
            std::scoped_lock lock(value.requestMutex);
            if (value.previews.empty()) return;
            value.previews.clear();
            value.previewsChanged = true;
        }
        value.wake.notify_one();
    }

    void endPreviewsAndReload() noexcept
    {
        auto& value = state();
        {
            std::scoped_lock lock(value.requestMutex);
            value.previews.clear();
            value.readFileNow = true;
        }
        value.wake.notify_one();
    }

    std::vector<std::string> themeChoices()
    {
        std::vector<std::string> names;
        const auto& value = state();
        std::error_code error;
        const auto folder = value.directory.empty() ? std::filesystem::path() : value.directory / L"Themes";
        for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
            const auto& path = entry.path();
            if (!entry.is_regular_file(error) || _wcsicmp(path.extension().c_str(), L".toml") != 0) continue;
            const auto stem = path.stem().u8string();
            const std::string name(stem.begin(), stem.end());
            if (theme_store::validName(name)) names.push_back(name);
        }
        const auto snapshot = current();
        if (snapshot->theme) {
            std::string inUse(snapshot->theme->theme.name);
            if (std::ranges::find(names, inUse) == names.end()) names.push_back(std::move(inUse));
        }
        std::ranges::sort(names, [](const std::string& a, const std::string& b) { return _stricmp(a.c_str(), b.c_str()) < 0; });
        return names;
    }
}
