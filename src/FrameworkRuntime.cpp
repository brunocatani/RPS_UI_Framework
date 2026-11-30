#include "PCH.h"

#include "FrameworkRuntime.h"
#include "Haptics.h"
#include "InputService.h"
#include "UiSettings.h"
#include "PanelSeparationPolicy.h"

#include "Logger.h"
#include "render/PanelImGui.h"
#include "render/SceneDepthCapture.h"
#include "WorldDrawStore.h"

#include "vrcf/VRControllersManager.h"

#include <numbers>

namespace rpsui
{
    namespace
    {
        constexpr std::uint32_t kTriggerButton =
            static_cast<std::uint32_t>(f4cf::vrcf::k_EButton_SteamVR_Trigger);
        constexpr std::uint32_t kFaceButton =
            static_cast<std::uint32_t>(f4cf::vrcf::k_EButton_A);
        constexpr float kPointerMaximumDistance = 500.0f;
        // A sanity bound on a layout, far beyond any panel's drawing size.
        constexpr float kMaximumLayoutExtent = 16384.0f;
        // Every PanelFlag this host implements; a registration with any other bit is refused.
        constexpr std::uint32_t kKnownPanelFlags = [] {
            using api::framework::PanelFlag;
            std::uint32_t mask = 0;
            for (const auto flag : { PanelFlag::Transparent, PanelFlag::FixedSize, PanelFlag::CircularInput,
                     PanelFlag::ConfigNavigation, PanelFlag::Movable, PanelFlag::Curved })
                mask |= static_cast<std::uint32_t>(flag);
            return mask;
        }();

        [[nodiscard]] constexpr std::size_t handIndex(pointer_hand_selection::Hand hand) noexcept
        {
            return hand == pointer_hand_selection::Hand::Left ? 0u : 1u;
        }

        [[nodiscard]] constexpr pointer_hand_selection::Hand pointerHand(std::size_t index) noexcept
        {
            return index == 0 ? pointer_hand_selection::Hand::Left : pointer_hand_selection::Hand::Right;
        }

        [[nodiscard]] constexpr rpsui::api::framework::PhysicalHand sdkHand(
            pointer_hand_selection::Hand hand) noexcept
        {
            if (hand == pointer_hand_selection::Hand::Left) {
                return rpsui::api::framework::PhysicalHand::Left;
            }
            if (hand == pointer_hand_selection::Hand::Right) {
                return rpsui::api::framework::PhysicalHand::Right;
            }
            return rpsui::api::framework::PhysicalHand::None;
        }

        [[nodiscard]] constexpr std::uint8_t suppressionBit(
            pointer_hand_selection::Hand hand) noexcept
        {
            return hand == pointer_hand_selection::Hand::Left ?
                std::uint8_t{ 1u << 0 } :
                std::uint8_t{ 1u << 1 };
        }

        [[nodiscard]] std::string boundedString(
            const char* value,
            std::size_t capacity)
        {
            if (!value || capacity == 0) {
                return {};
            }
            const auto* end = static_cast<const char*>(
                std::memchr(value, '\0', capacity));
            return end ? std::string(value, end) : std::string{};
        }

        [[nodiscard]] float dot3(const float* left, const float* right) noexcept
        {
            return left[0] * right[0] +
                   left[1] * right[1] +
                   left[2] * right[2];
        }

        [[nodiscard]] float lengthSquared3(const float* value) noexcept
        {
            return dot3(value, value);
        }

        [[nodiscard]] float handedness3(
            const float* right,
            const float* up,
            const float* front) noexcept
        {
            const float crossUpFront[3]{
                up[1] * front[2] - up[2] * front[1],
                up[2] * front[0] - up[0] * front[2],
                up[0] * front[1] - up[1] * front[0],
            };
            return dot3(crossUpFront, right);
        }

        // The pointer's look follows F4VR Common Framework's Pointer::draw, which Mods Config FO4 VR's
        // menu uses: the other hand's ray at this part of the opacity, and the mark's segments.
        constexpr float kOtherRayOpacity = 0.3f;
        constexpr int kMarkSegments = 20;

        using PointerVector = pointer_panel_intersection::Vector;

        [[nodiscard]] PointerVector cross(PointerVector a, PointerVector b) noexcept
        {
            return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x };
        }

        [[nodiscard]] PointerVector scaled(PointerVector value, float scale) noexcept
        {
            return { value.x * scale, value.y * scale, value.z * scale };
        }

        [[nodiscard]] PointerVector added(PointerVector a, PointerVector b) noexcept
        {
            return { a.x + b.x, a.y + b.y, a.z + b.z };
        }

        [[nodiscard]] bool normalized(PointerVector value, PointerVector& out) noexcept
        {
            const float length = std::hypot(value.x, value.y, value.z);
            if (!std::isfinite(length) || length < 1.0e-6f) return false;
            out = scaled(value, 1.0f / length);
            return true;
        }

        void addCorner(std::vector<world_draw::PointerVertex>& out, PointerVector at, const float (&color)[4])
        {
            out.push_back({ { at.x, at.y, at.z }, { color[0], color[1], color[2], color[3] } });
        }

        // a-b-c-d around, colors per corner, as two triangles.
        void addQuad(std::vector<world_draw::PointerVertex>& out, PointerVector a, PointerVector b, PointerVector c,
            PointerVector d, const float (&colorAB)[4], const float (&colorCD)[4])
        {
            addCorner(out, a, colorAB);
            addCorner(out, b, colorAB);
            addCorner(out, c, colorCD);
            addCorner(out, a, colorAB);
            addCorner(out, c, colorCD);
            addCorner(out, d, colorCD);
        }

        // A ribbon turned to face the head, length long from the ray's start, fading in and out over the
        // style's fade at its two ends, or over half of the ray when it is shorter than both.
        void addRay(std::vector<world_draw::PointerVertex>& out, const settings::PointerStyle& style,
            PointerVector head, PointerVector origin, PointerVector direction, float length, float opacity)
        {
            PointerVector across{};
            if (!(length > 0.0f && style.rayWidth > 0.0f && style.rayColor[3] > 0.0f) ||
                !normalized(cross(direction, pointer_panel_intersection::subtract(origin, head)), across)) {
                return;
            }
            const auto half = scaled(across, style.rayWidth * 0.5f);
            const float solid[4]{ style.rayColor[0], style.rayColor[1], style.rayColor[2], style.rayColor[3] * opacity };
            const float clear[4]{ style.rayColor[0], style.rayColor[1], style.rayColor[2], 0.0f };
            const auto piece = [&](float from, float to, const float (&fromColor)[4], const float (&toColor)[4]) {
                const auto start = pointer_panel_intersection::addScaled(origin, direction, from);
                const auto end = pointer_panel_intersection::addScaled(origin, direction, to);
                addQuad(out, pointer_panel_intersection::subtract(start, half), added(start, half), added(end, half),
                    pointer_panel_intersection::subtract(end, half), fromColor, toColor);
            };
            const float fade = std::clamp(style.rayFade, 0.0f, length * 0.5f);
            if (fade > 0.0f) {
                piece(0.0f, fade, clear, solid);
                piece(length - fade, length, solid, clear);
            }
            if (length > fade * 2.0f) piece(fade, length - fade, solid, solid);
        }

        // A disc lying on the panel, with its border as a ring beside it, the style's size in the world.
        void addMark(std::vector<world_draw::PointerVertex>& out, const settings::PointerStyle& style, PointerVector center,
            PointerVector right, PointerVector down)
        {
            const float radius = style.markSize;
            if (!(radius > 0.0f)) return;
            const float inside = radius - std::clamp(style.markBorderWidth, 0.0f, radius);
            std::array<PointerVector, kMarkSegments + 1> around{};
            for (int index = 0; index <= kMarkSegments; ++index) {
                const float angle = 2.0f * std::numbers::pi_v<float> * static_cast<float>(index % kMarkSegments) / kMarkSegments;
                around[index] = added(scaled(right, std::cos(angle)), scaled(down, std::sin(angle)));
            }
            for (int index = 0; index < kMarkSegments; ++index) {
                const auto& from = around[index];
                const auto& to = around[index + 1];
                if (inside > 0.0f && style.markColor[3] > 0.0f) {
                    addCorner(out, center, style.markColor);
                    addCorner(out, added(center, scaled(from, inside)), style.markColor);
                    addCorner(out, added(center, scaled(to, inside)), style.markColor);
                }
                if (inside < radius && style.markBorderColor[3] > 0.0f) {
                    addQuad(out, added(center, scaled(from, inside)), added(center, scaled(from, radius)),
                        added(center, scaled(to, radius)), added(center, scaled(to, inside)), style.markBorderColor,
                        style.markBorderColor);
                }
            }
        }

        [[nodiscard]] rpsui::api::framework::ResizeHandle sdkResizeHandle(
            panel_resize::Handle handle) noexcept
        {
            return static_cast<rpsui::api::framework::ResizeHandle>(
                static_cast<std::uint32_t>(handle));
        }

        // A Curved panel's surface takes Mods Config's curve as it is now, so tuning it moves open panels too.
        [[nodiscard]] pointer_panel_intersection::Panel intersectionPanel(
            const rpsui::api::framework::PanelPose& pose, std::uint32_t flags) noexcept
        {
            return {
                .center = { pose.center[0], pose.center[1], pose.center[2] },
                .right = { pose.right[0], pose.right[1], pose.right[2] },
                .up = { pose.up[0], pose.up[1], pose.up[2] },
                .front = { pose.front[0], pose.front[1], pose.front[2] },
                .width = pose.physicalWidth,
                .height = pose.physicalHeight,
                .curveRadius = api::framework::hasPanelFlag(flags, api::framework::PanelFlag::Curved) ?
                    settings::current()->panel.curveRadius() : 0.0f,
            };
        }
    }

    FrameworkRuntime::FrameworkRuntime()
    {
        consumers_.reserve(kConsumerCapacity);
        panels_.reserve(kPanelCapacity);
        openPanels_.reserve(kPanelCapacity);
    }

    FrameworkRuntime& FrameworkRuntime::get() noexcept
    {
        static auto* runtime = new FrameworkRuntime();
        return *runtime;
    }

    bool FrameworkRuntime::start() noexcept
    {
        if (started_.exchange(true, std::memory_order_acq_rel)) {
            return input::installed();
        }
        if (!input::start()) {
            log::error("UI input service could not start");
            return false;
        }
        log::info("RPS UI Framework runtime started: capacity={} consumers, {} panels", kConsumerCapacity, kPanelCapacity);
        return true;
    }

    void FrameworkRuntime::setRendererReady(bool ready) noexcept
    {
        rendererReady_.store(ready, std::memory_order_release);
    }

    void FrameworkRuntime::setHookStatus(api::cooperation::HookStatus status) noexcept
    {
        hookStatus_.store(status, std::memory_order_release);
    }

    bool FrameworkRuntime::isReady() const noexcept
    {
        std::scoped_lock lock(mutex_);
        return rendererReady_.load(std::memory_order_acquire) &&
               input::installed();
    }

    bool FrameworkRuntime::hasOpenPanels() const noexcept
    {
        std::scoped_lock lock(mutex_);
        return !openPanels_.empty();
    }

    void FrameworkRuntime::snapshotRenderPanels(RenderPanelBatch& snapshots) const noexcept
    {
        std::scoped_lock lock(mutex_);
        snapshots.clear();
        for (const auto index : openPanels_) {
            const auto& panel = panels_[index];
            if ((!panel.drawCallback && !panel.numberOverlay) || (panel.numberOverlay && !numberInputReady_)) {
                continue;
            }
            snapshots.panels[snapshots.count++] = {
                .panelHandle = panel.panelHandle,
                .setupCallback = panel.setupCallback,
                .drawCallback = panel.drawCallback,
                .userData = panel.userData,
                .callbackGate = panel.callbackGate,
                .layoutWidth = panel.layoutWidth,
                .layoutHeight = panel.layoutHeight,
                .defaultPhysicalWidth = panel.defaultPhysicalWidth,
                .sortOrder = panel.sortOrder,
                .flags = panel.flags,
                .numberOverlay = panel.numberOverlay,
                .number = panel.number,
                .numberOpacity = panel.numberOpacity,
                .numberLook = panel.numberLook,
                .pose = panel.pose,
                .pointerHand = panel.input.hand,
                .hoveredResizeHandle = panel.input.hovered,
                .activeResizeHandle = panel.input.active,
                .pointerX = panel.input.x,
                .pointerY = panel.input.y,
                .scrollAxisX = panel.input.scrollX,
                .scrollAxisY = panel.input.scrollY,
                .pointerValid = panel.input.valid,
                .primaryDown = panel.input.primaryDown,
                .backSequence = panel.backSequence,
                .stateSequence = panel.stateSequence,
            };
        }
        std::sort(
            snapshots.panels.begin(),
            snapshots.panels.begin() +
                static_cast<std::ptrdiff_t>(snapshots.count),
            [](const RenderPanelSnapshot& left, const RenderPanelSnapshot& right) {
                if (left.sortOrder != right.sortOrder) {
                    return left.sortOrder < right.sortOrder;
                }
                return left.panelHandle < right.panelHandle;
            });
    }

    bool FrameworkRuntime::hasConsumerLocked(std::uint64_t ownerToken) const noexcept
    {
        const auto found = std::lower_bound(consumers_.begin(), consumers_.end(), ownerToken,
            [](const ConsumerRecord& consumer, std::uint64_t token) { return consumer.ownerToken < token; });
        return found != consumers_.end() && found->ownerToken == ownerToken;
    }

    FrameworkRuntime::PanelRecord* FrameworkRuntime::findPanelLocked(
        std::uint64_t panelHandle) noexcept
    {
        return const_cast<PanelRecord*>(std::as_const(*this).findPanelLocked(panelHandle));
    }

    const FrameworkRuntime::PanelRecord* FrameworkRuntime::findPanelLocked(
        std::uint64_t panelHandle) const noexcept
    {
        const auto found = std::lower_bound(panels_.begin(), panels_.end(), panelHandle,
            [](const PanelRecord& panel, std::uint64_t handle) { return panel.panelHandle < handle; });
        return found != panels_.end() && found->panelHandle == panelHandle ? std::addressof(*found) : nullptr;
    }

    bool FrameworkRuntime::ownerMatchesLocked(
        std::uint64_t ownerToken,
        std::uint64_t panelHandle) const noexcept
    {
        const auto* panel = findPanelLocked(panelHandle);
        return panel && panel->ownerToken == ownerToken;
    }

    rpsui::api::Result FrameworkRuntime::registerConsumer(
        const rpsui::api::framework::ConsumerRegistration& registration,
        rpsui::api::framework::ConsumerHandle& outHandle) noexcept
    {
        try {
            outHandle = {};
            if (registration.size < sizeof(registration) ||
                registration.version != rpsui::api::kRecordVersion) {
                return rpsui::api::Result::InvalidArgument;
            }
            const auto consumerId = boundedString(
                registration.consumerId,
                sizeof(registration.consumerId));
            const auto displayName = boundedString(
                registration.displayName,
                sizeof(registration.displayName));
            if (consumerId.empty() ||
                displayName.empty()) {
                return rpsui::api::Result::InvalidArgument;
            }

            std::scoped_lock lock(mutex_);
            if (consumers_.size() >= kConsumerCapacity) {
                return rpsui::api::Result::CapacityReached;
            }
            if (std::any_of(
                    consumers_.begin(),
                    consumers_.end(),
                    [&](const ConsumerRecord& consumer) {
                        return consumer.consumerId == consumerId;
                    })) {
                return rpsui::api::Result::InvalidArgument;
            }

            const std::uint64_t token = nextOwnerToken_++;
            consumers_.push_back({
                .ownerToken = token,
                .consumerId = consumerId,
                .displayName = displayName,
            });
            ++registryRevision_;
            // Lock order: runtime, then world-draw store. The store never calls back.
            world_draw::store().addOwner(token);
            outHandle.ownerToken = token;
            log::info(
                "Registered UI consumer '{}' as owner {}",
                consumerId,
                token);
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::unregisterConsumer(
        std::uint64_t ownerToken) noexcept
    { return unregisterConsumerImpl(ownerToken, false); }

    api::Result FrameworkRuntime::unregisterConsumerSafely(std::uint64_t ownerToken) noexcept
    { return unregisterConsumerImpl(ownerToken, true); }

    api::Result FrameworkRuntime::unregisterConsumerImpl(std::uint64_t ownerToken, bool drain) noexcept
    {
        try {
            std::scoped_lock lock(mutex_);
            const auto consumer = std::find_if(
                consumers_.begin(),
                consumers_.end(),
                [ownerToken](const ConsumerRecord& entry) {
                    return entry.ownerToken == ownerToken;
                });
            if (consumer == consumers_.end()) {
                return rpsui::api::Result::OwnerNotRegistered;
            }

            // Cooperative panels and world-draw frame callbacks cannot bypass
            // safe retirement through the plain Framework call.
            drain = drain || consumer->closing || world_draw::store().hasFrameCallback(ownerToken) ||
                std::any_of(panels_.begin(), panels_.end(),
                [ownerToken](const PanelRecord& panel) {
                    return panel.ownerToken == ownerToken && (panel.cooperative || panel.closing);
                });
            consumer->closing = true;
            // A closing owner stops drawing at once, even while callbacks drain.
            bool drained = world_draw::store().closeOwner(ownerToken);
            bool ownedInteraction = false;
            for (auto& panel : panels_) {
                if (panel.ownerToken != ownerToken) continue;
                ownedInteraction = ownedInteraction || pointerPanelHandle_ == panel.panelHandle ||
                    activeResize_.panelHandle == panel.panelHandle;
                setPanelOpenLocked(panel, false);
                panel.closing = true;
                panel.input = {};
                ++panel.stateSequence;
                drained = panel.callbackGate->close() && drained;
            }
            if (ownedInteraction) clearPointerStateLocked();
            updateDepthRequestLocked();
            if (drain && !drained) return api::Result::CallbackBusy;

            for (const auto& panel : panels_) {
                if (panel.ownerToken == ownerToken) render::panel_imgui::retire(panel.panelHandle);
            }
            panels_.erase(
                std::remove_if(
                    panels_.begin(),
                    panels_.end(),
                    [ownerToken](const PanelRecord& panel) {
                        return panel.ownerToken == ownerToken;
                    }),
                panels_.end());
            consumers_.erase(consumer);
            world_draw::store().removeOwner(ownerToken);
            rebuildOpenPanelsLocked();
            ++registryRevision_;
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::registerPanel(
        std::uint64_t ownerToken,
        const rpsui::api::framework::PanelRegistration& registration,
        std::uint64_t& outPanelHandle) noexcept
    { return registerPanelImpl(ownerToken, registration, outPanelHandle, false); }

    api::Result FrameworkRuntime::registerPanelImpl(std::uint64_t ownerToken,
        const api::framework::PanelRegistration& registration, std::uint64_t& outPanelHandle, bool cooperative,
        api::cooperation::PanelAgreement* agreement, bool numberOverlay, bool passive, bool focusedInput) noexcept
    {
        try {
            outPanelHandle = 0;
            if (registration.size < sizeof(registration) ||
                registration.version != rpsui::api::kRecordVersion) {
                return rpsui::api::Result::InvalidArgument;
            }
            const auto panelId = boundedString(
                registration.panelId,
                sizeof(registration.panelId));
            const auto displayName = boundedString(
                registration.displayName,
                sizeof(registration.displayName));
            // Any positive layout: the renderer sizes the texture from it.
            const bool layoutValid =
                std::isfinite(registration.layoutWidth) && std::isfinite(registration.layoutHeight) &&
                registration.layoutWidth > 0.0f && registration.layoutHeight > 0.0f &&
                registration.layoutWidth <= kMaximumLayoutExtent && registration.layoutHeight <= kMaximumLayoutExtent;
            const bool widthsValid =
                std::isfinite(registration.defaultPhysicalWidth) &&
                std::isfinite(registration.minimumPhysicalWidth) &&
                std::isfinite(registration.maximumPhysicalWidth) &&
                registration.minimumPhysicalWidth > 0.0f &&
                registration.maximumPhysicalWidth >=
                    registration.minimumPhysicalWidth &&
                registration.defaultPhysicalWidth >=
                    registration.minimumPhysicalWidth &&
                registration.defaultPhysicalWidth <=
                    registration.maximumPhysicalWidth;
            if (panelId.empty() ||
                displayName.empty() ||
                !widthsValid ||
                !layoutValid ||
                registration.reserved != 0 ||
                (registration.flags & ~kKnownPanelFlags) != 0 ||
                (!registration.drawCallback && !numberOverlay)) {
                return rpsui::api::Result::InvalidArgument;
            }
            if (!numberOverlay && !render::panel_imgui::buildMatches(registration.imgui)) {
                const auto host = render::panel_imgui::hostBuild();
                log::critical("Refused panel '{}': its Dear ImGui build (version {}, context {} bytes, wchar {}) "
                              "differs from RPS UI Framework's (version {}, context {} bytes, wchar {})",
                    panelId, registration.imgui.versionNum, registration.imgui.contextSize, registration.imgui.wcharSize,
                    host.versionNum, host.contextSize, host.wcharSize);
                return rpsui::api::Result::ImGuiBuildMismatch;
            }

            std::scoped_lock lock(mutex_);
            if (!hasConsumerLocked(ownerToken)) {
                return rpsui::api::Result::OwnerNotRegistered;
            }
            if (std::any_of(consumers_.begin(), consumers_.end(), [ownerToken](const ConsumerRecord& consumer) {
                return consumer.ownerToken == ownerToken && consumer.closing;
            })) return api::Result::PanelClosing;
            if (panels_.size() >= kPanelCapacity) {
                return rpsui::api::Result::CapacityReached;
            }
            const auto existing = std::find_if(
                    panels_.begin(),
                    panels_.end(),
                    [&](const PanelRecord& panel) {
                        return panel.panelId == panelId;
                    });
            if (existing != panels_.end()) {
                if (agreement) {
                    agreement->conflictingAccess = api::cooperation::kPanelAccess;
                    const auto owner = std::find_if(consumers_.begin(), consumers_.end(),
                        [&](const ConsumerRecord& consumer) { return consumer.ownerToken == existing->ownerToken; });
                    if (owner != consumers_.end())
                        std::memcpy(agreement->conflictOwnerId, owner->consumerId.c_str(), owner->consumerId.size() + 1);
                    return api::Result::ResourceConflict;
                }
                return rpsui::api::Result::InvalidArgument;
            }

            const std::uint64_t handle = nextPanelHandle_++;
            const float aspect = registration.layoutWidth / registration.layoutHeight;
            PanelRecord panel{
                .ownerToken = ownerToken,
                .panelHandle = handle,
                .panelId = panelId,
                .displayName = displayName,
                .defaultPhysicalWidth = registration.defaultPhysicalWidth,
                .minimumPhysicalWidth = registration.minimumPhysicalWidth,
                .maximumPhysicalWidth = registration.maximumPhysicalWidth,
                .sortOrder = registration.sortOrder,
                .flags = registration.flags,
                .numberOverlay = numberOverlay,
                .passive = passive || numberOverlay,
                .focusedInput = focusedInput,
                .layoutWidth = registration.layoutWidth,
                .layoutHeight = registration.layoutHeight,
                .setupCallback = numberOverlay ? nullptr : registration.setupCallback,
                .drawCallback = numberOverlay ? nullptr : registration.drawCallback,
                .userData = registration.userData,
                .callbackGate = std::make_shared<PanelCallbackGate>(),
            };
            panel.cooperative = cooperative;
            panel.pose.physicalWidth = registration.defaultPhysicalWidth;
            panel.pose.physicalHeight =
                registration.defaultPhysicalWidth / aspect;
            panels_.push_back(std::move(panel));
            ++registryRevision_;
            outPanelHandle = handle;
            log::info(
                "Registered UI panel '{}' as handle {} for owner {}",
                panelId,
                handle,
                ownerToken);
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    api::Result FrameworkRuntime::registerCooperativePanel(std::uint64_t ownerToken,
        const api::cooperation::PanelRegistration& registration, api::cooperation::PanelAgreement& agreement) noexcept
    {
        const auto valid = validatePanelContract(registration, agreement);
        if (valid != api::Result::Ok) return valid;
        const auto result = registerPanelImpl(ownerToken, registration.panel, agreement.panelHandle, true, &agreement);
        if (result == api::Result::Ok) agreement.grantedAccess = api::cooperation::kPanelAccess;
        return result;
    }

    api::Result FrameworkRuntime::registerFocusedPanel(std::uint64_t owner,
        const api::framework::PanelRegistration& registration, std::uint64_t& handle) noexcept
    {
        handle = 0;
        if (registration.size < sizeof(registration)) return api::Result::InvalidArgument;
        if (registration.version != api::kRecordVersion) return api::Result::VersionMismatch;
        if (!api::framework::hasPanelFlag(registration.flags, api::framework::PanelFlag::FixedSize))
            return api::Result::InvalidArgument;
        return registerPanelImpl(owner, registration, handle, true, nullptr, false, false, true);
    }

    api::Result FrameworkRuntime::registerPassivePanel(std::uint64_t owner,
        const api::framework::PanelRegistration& registration, std::uint64_t& handle) noexcept
    {
        handle = 0;
        if (registration.size < sizeof(registration)) return api::Result::InvalidArgument;
        if (registration.version != api::kRecordVersion) return api::Result::VersionMismatch;
        constexpr auto required = static_cast<unsigned>(api::framework::PanelFlag::Transparent) |
            static_cast<unsigned>(api::framework::PanelFlag::FixedSize);
        if (registration.flags != required || !registration.drawCallback) return api::Result::InvalidArgument;
        return registerPanelImpl(owner, registration, handle, false, nullptr, false, true);
    }

    api::Result FrameworkRuntime::registerNumberOverlay(std::uint64_t owner,
        const api::number_overlay::Registration& registration,std::uint64_t& handle) noexcept
    {
        handle=0;
        if (registration.size<sizeof(registration)) return api::Result::InvalidArgument;
        if (registration.version!=api::kRecordVersion) return api::Result::VersionMismatch;
        api::framework::PanelRegistration panel;
        std::memcpy(panel.panelId,registration.overlayId,sizeof(panel.panelId));
        std::memcpy(panel.displayName,registration.displayName,sizeof(panel.displayName));
        panel.layoutWidth=1024; panel.layoutHeight=480;
        panel.defaultPhysicalWidth=3.0f; panel.minimumPhysicalWidth=0.1f; panel.maximumPhysicalWidth=100.0f;
        panel.flags=static_cast<std::uint32_t>(api::framework::PanelFlag::Transparent) | static_cast<std::uint32_t>(api::framework::PanelFlag::FixedSize);
        return registerPanelImpl(owner,panel,handle,false,nullptr,true);
    }

    api::Result FrameworkRuntime::submitNumberOverlay(std::uint64_t owner,std::uint64_t handle,
        const api::number_overlay::Presentation& presentation) noexcept
    {
        try {
            // A 2.0 record ends before label; its bytes are never read.
            if (presentation.size<api::number_overlay::kPresentationSize20) return api::Result::InvalidArgument;
            if (presentation.version!=api::kRecordVersion) return api::Result::VersionMismatch;
            if (!std::isfinite(presentation.opacity) || presentation.opacity<0 || presentation.opacity>1) return api::Result::InvalidArgument;
            const bool hasLabel=presentation.size>=sizeof(presentation);
            NumberOverlayLook look{};
            for (std::size_t i=0;i<look.color.size();++i) {
                const float channel=presentation.color[i];
                if (!std::isfinite(channel) || channel<0 || channel>1) return api::Result::InvalidArgument;
                look.color[i]=channel;
            }
            if (presentation.style!=api::number_overlay::Style::Plain && presentation.style!=api::number_overlay::Style::Hud &&
                presentation.style!=api::number_overlay::Style::HudBracketed) return api::Result::InvalidArgument;
            if (hasLabel) {
                const auto end=std::find(std::begin(presentation.label),std::end(presentation.label),'\0');
                if (end==std::end(presentation.label)) return api::Result::InvalidArgument;
                std::copy(std::begin(presentation.label),end,look.label.begin());
            }
            if (presentation.chamber!=api::number_overlay::ChamberMarker::None && presentation.chamber!=api::number_overlay::ChamberMarker::Empty &&
                presentation.chamber!=api::number_overlay::ChamberMarker::Chambered) return api::Result::InvalidArgument;
            look.style=presentation.style;
            look.chamber=presentation.chamber;
            look.secondaryValue=presentation.secondaryValue;
            std::scoped_lock lock(mutex_);
            auto* panel=findPanelLocked(handle);
            if (!panel) return api::Result::PanelNotRegistered;
            if (panel->ownerToken!=owner) return api::Result::OwnershipMismatch;
            if (!panel->numberOverlay) return api::Result::InvalidArgument;
            if (panel->closing) return api::Result::PanelClosing;
            if (presentation.sequence && presentation.sequence<=panel->submittedSequence) return api::Result::InvalidArgument;
            if (presentation.open && !validatePose(presentation.pose,*panel)) return api::Result::InvalidPose;
            setPanelOpenLocked(*panel, presentation.open != 0);
            if (panel->open) panel->pose=presentation.pose;
            else {
                panel->input = {};
                if (pointerPanelHandle_ == handle || activeResize_.panelHandle == handle)
                    clearPointerStateLocked();
            }
            panel->number=presentation.value; panel->numberOpacity=presentation.opacity; panel->numberLook=look;
            panel->submittedSequence=presentation.sequence ? presentation.sequence : panel->submittedSequence+1;
            ++panel->stateSequence;
            updateDepthRequestLocked();
            return api::Result::Ok;
        } catch (...) { return api::Result::InternalError; }
    }

    api::Result FrameworkRuntime::getCooperationSnapshot(api::cooperation::Snapshot& out) const noexcept
    {
        try {
            out = {};
            std::lock_guard lock(mutex_);
            out.hookStatus = hookStatus_.load(std::memory_order_acquire);
            out.frameworkReady = rendererReady_.load(std::memory_order_acquire) && input::installed();
            out.suppressedHands = suppressedHands_;
            out.focusedPanelHandle = pointerPanelHandle_;
            out.resizingPanelHandle = activeResize_.active ? activeResize_.panelHandle : 0;
            for (const auto& consumer : consumers_) {
                if (out.consumerCount >= api::cooperation::kSnapshotConsumers) break;
                auto& entry = out.consumers[out.consumerCount++];
                entry.ownerToken = consumer.ownerToken;
                std::memcpy(entry.consumerId, consumer.consumerId.c_str(), consumer.consumerId.size() + 1);
                std::memcpy(entry.displayName, consumer.displayName.c_str(), consumer.displayName.size() + 1);
            }
            for (const auto& panel : panels_) {
                if (out.panelCount >= api::cooperation::kSnapshotPanels) break;
                auto& entry = out.panels[out.panelCount++];
                entry.ownerToken = panel.ownerToken;
                entry.panelHandle = panel.panelHandle;
                entry.stateSequence = panel.stateSequence;
                std::memcpy(entry.panelId, panel.panelId.c_str(), panel.panelId.size() + 1);
                std::memcpy(entry.displayName, panel.displayName.c_str(), panel.displayName.size() + 1);
                entry.pose = panel.pose;
                entry.sortOrder = panel.sortOrder;
                entry.flags = panel.flags;
                entry.open = panel.open;
                entry.closing = panel.closing;
                entry.cooperative = panel.cooperative;
            }
            std::sort(out.panels, out.panels + out.panelCount, [](const auto& left, const auto& right) {
                return left.sortOrder != right.sortOrder ? left.sortOrder < right.sortOrder : left.panelHandle < right.panelHandle;
            });
            return api::Result::Ok;
        } catch (...) {
            out = {};
            return api::Result::InternalError;
        }
    }

    api::Result FrameworkRuntime::getRegistryPage(const api::registry::Query& query, api::registry::Page& out) const noexcept
    {
        if (query.size < sizeof(query) || out.size < sizeof(out)) return api::Result::InvalidArgument;
        if (query.version != api::kRecordVersion || out.version != api::kRecordVersion)
            return api::Result::VersionMismatch;
        try {
            out = {};
            std::scoped_lock lock(mutex_);
            out.consumerCapacity = static_cast<std::uint32_t>(kConsumerCapacity);
            out.panelCapacity = static_cast<std::uint32_t>(kPanelCapacity);
            out.inputSubscriberCapacity = static_cast<std::uint32_t>(kInputSubscriberCapacity);
            out.totalConsumers = static_cast<std::uint32_t>(consumers_.size());
            out.totalPanels = static_cast<std::uint32_t>(panels_.size());
            out.registryRevision = registryRevision_;
            out.nextOwnerToken = query.afterOwnerToken;
            out.nextPanelHandle = query.afterPanelHandle;
            auto consumer = std::upper_bound(consumers_.begin(), consumers_.end(), query.afterOwnerToken,
                [](std::uint64_t token, const ConsumerRecord& record) { return token < record.ownerToken; });
            for (; consumer != consumers_.end() && out.consumerCount < api::registry::kPageConsumers; ++consumer) {
                auto& entry = out.consumers[out.consumerCount++];
                entry.ownerToken = consumer->ownerToken;
                std::memcpy(entry.consumerId, consumer->consumerId.c_str(), consumer->consumerId.size() + 1);
                std::memcpy(entry.displayName, consumer->displayName.c_str(), consumer->displayName.size() + 1);
                out.nextOwnerToken = consumer->ownerToken;
            }
            out.moreConsumers = consumer != consumers_.end();
            auto panel = std::upper_bound(panels_.begin(), panels_.end(), query.afterPanelHandle,
                [](std::uint64_t handle, const PanelRecord& record) { return handle < record.panelHandle; });
            for (; panel != panels_.end() && out.panelCount < api::registry::kPagePanels; ++panel) {
                auto& entry = out.panels[out.panelCount++];
                entry.ownerToken = panel->ownerToken;
                entry.panelHandle = panel->panelHandle;
                entry.stateSequence = panel->stateSequence;
                std::memcpy(entry.panelId, panel->panelId.c_str(), panel->panelId.size() + 1);
                std::memcpy(entry.displayName, panel->displayName.c_str(), panel->displayName.size() + 1);
                entry.pose = panel->pose;
                entry.sortOrder = panel->sortOrder;
                entry.flags = panel->flags;
                entry.open = panel->open;
                entry.closing = panel->closing;
                entry.cooperative = panel->cooperative;
                out.nextPanelHandle = panel->panelHandle;
            }
            out.morePanels = panel != panels_.end();
            return api::Result::Ok;
        } catch (...) {
            out = {};
            return api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::unregisterPanel(
        std::uint64_t ownerToken,
        std::uint64_t panelHandle) noexcept
    { return unregisterPanelImpl(ownerToken, panelHandle, false); }

    api::Result FrameworkRuntime::unregisterPanelSafely(std::uint64_t ownerToken, std::uint64_t panelHandle) noexcept
    { return unregisterPanelImpl(ownerToken, panelHandle, true); }

    api::Result FrameworkRuntime::unregisterPanelImpl(std::uint64_t ownerToken, std::uint64_t panelHandle, bool drain) noexcept
    {
        try {
            std::scoped_lock lock(mutex_);
            const auto panel = std::find_if(
                panels_.begin(),
                panels_.end(),
                [panelHandle](const PanelRecord& entry) {
                    return entry.panelHandle == panelHandle;
                });
            if (panel == panels_.end()) {
                return rpsui::api::Result::PanelNotRegistered;
            }
            if (panel->ownerToken != ownerToken) {
                return rpsui::api::Result::OwnershipMismatch;
            }
            const bool ownedInteraction =
                pointerPanelHandle_ == panelHandle ||
                activeResize_.panelHandle == panelHandle;
            drain = drain || panel->cooperative || panel->closing;
            panel->closing = true;
            setPanelOpenLocked(*panel, false);
            panel->input = {};
            ++panel->stateSequence;
            const bool drained = panel->callbackGate->close();
            if (ownedInteraction) {
                clearPointerStateLocked();
            }
            updateDepthRequestLocked();
            if (drain && !drained) return api::Result::CallbackBusy;
            render::panel_imgui::retire(panelHandle);
            panels_.erase(panel);
            rebuildOpenPanelsLocked();
            ++registryRevision_;
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    bool FrameworkRuntime::validatePose(
        const rpsui::api::framework::PanelPose& pose,
        const PanelRecord& panel) const noexcept
    {
        const auto finite3 = [](const float* value) {
            return std::isfinite(value[0]) &&
                   std::isfinite(value[1]) &&
                   std::isfinite(value[2]);
        };
        constexpr float kMaximumWorldMagnitude = 1.0e8f;
        if (!finite3(pose.center) ||
            !finite3(pose.right) ||
            !finite3(pose.up) ||
            !finite3(pose.front) ||
            !std::isfinite(pose.physicalWidth) ||
            !std::isfinite(pose.physicalHeight) ||
            pose.physicalWidth < panel.minimumPhysicalWidth ||
            pose.physicalWidth > panel.maximumPhysicalWidth ||
            pose.physicalHeight <= 0.0f ||
            pose.physicalHeight > kMaximumWorldMagnitude ||
            std::ranges::any_of(
                pose.center,
                [](float component) {
                    return std::fabs(component) >
                           kMaximumWorldMagnitude;
                })) {
            return false;
        }
        return lengthSquared3(pose.right) > 0.99f &&
               lengthSquared3(pose.right) < 1.01f &&
               lengthSquared3(pose.up) > 0.99f &&
               lengthSquared3(pose.up) < 1.01f &&
               lengthSquared3(pose.front) > 0.99f &&
               lengthSquared3(pose.front) < 1.01f &&
               std::fabs(dot3(pose.right, pose.up)) < 0.01f &&
               std::fabs(dot3(pose.right, pose.front)) < 0.01f &&
               std::fabs(dot3(pose.up, pose.front)) < 0.01f &&
               handedness3(pose.right, pose.up, pose.front) > 0.99f;
    }

    void FrameworkRuntime::separateNewPanelLocked(PanelRecord& panel) noexcept
    {
        if (panel.passive || panel.focusedInput) return;
        for (const auto index : openPanels_) {
            const auto& other = panels_[index];
            if (other.passive || other.panelHandle == panel.panelHandle) {
                continue;
            }
            if (panel_separation::haveInPlaneGap(panel.pose, other.pose)) {
                continue;
            }
            const float delta[3]{
                panel.pose.center[0] - other.pose.center[0],
                panel.pose.center[1] - other.pose.center[1],
                panel.pose.center[2] - other.pose.center[2],
            };
            const float separationSquared = lengthSquared3(delta);
            const float required =
                (panel.pose.physicalWidth + other.pose.physicalWidth) * 0.55f;
            if (separationSquared >= required * required) {
                continue;
            }
            const float direction =
                panel.sortOrder >= other.sortOrder ? 1.0f : -1.0f;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                panel.pose.center[axis] +=
                    panel.pose.right[axis] * required * direction;
            }
        }
    }

    void FrameworkRuntime::updateDepthRequestLocked() const noexcept
    {
        render::SceneDepthCapture::SetCaptureRequested(!openPanels_.empty());
    }

    void FrameworkRuntime::setPanelOpenLocked(PanelRecord& panel, bool open) noexcept
    {
        if (panel.open == open) return;
        const auto index = static_cast<std::size_t>(&panel - panels_.data());
        const auto position = std::lower_bound(openPanels_.begin(), openPanels_.end(), index);
        if (open) openPanels_.insert(position, index);
        else openPanels_.erase(position);
        panel.open = open;
    }

    void FrameworkRuntime::rebuildOpenPanelsLocked() noexcept
    {
        openPanels_.clear();
        for (std::size_t index = 0; index < panels_.size(); ++index)
            if (panels_[index].open) openPanels_.push_back(index);
    }

    rpsui::api::Result FrameworkRuntime::submitPanelPresentation(
        std::uint64_t ownerToken,
        std::uint64_t panelHandle,
        const rpsui::api::framework::PanelPresentation& presentation) noexcept
    {
        try {
            if (presentation.size < sizeof(presentation) ||
                presentation.version != rpsui::api::kRecordVersion) {
                return rpsui::api::Result::InvalidArgument;
            }
            std::scoped_lock lock(mutex_);
            auto* panel = findPanelLocked(panelHandle);
            if (!panel) {
                return rpsui::api::Result::PanelNotRegistered;
            }
            if (panel->ownerToken != ownerToken) {
                return rpsui::api::Result::OwnershipMismatch;
            }
            if (presentation.sequence != 0 &&
                presentation.sequence <= panel->submittedSequence) {
                return rpsui::api::Result::InvalidArgument;
            }
            if (panel->closing) return api::Result::PanelClosing;
            if (presentation.open != 0 &&
                !validatePose(presentation.pose, *panel)) {
                return rpsui::api::Result::InvalidPose;
            }

            setPanelOpenLocked(*panel, presentation.open != 0);
            if (panel->open) {
                panel->pose = presentation.pose;
                separateNewPanelLocked(*panel);
                panel->presentedPose = panel->pose;
                if (activeResize_.panelHandle == panelHandle || activeMove_.panelHandle == panelHandle) {
                    clearPointerStateLocked();
                }
            } else {
                panel->input = {};
                if (pointerPanelHandle_ == panelHandle ||
                    activeResize_.panelHandle == panelHandle ||
                    activeMove_.panelHandle == panelHandle) {
                    clearPointerStateLocked();
                }
            }
            panel->submittedSequence =
                presentation.sequence != 0 ?
                presentation.sequence :
                panel->submittedSequence + 1;
            ++panel->stateSequence;
            updateDepthRequestLocked();
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::resetPanelLayout(
        std::uint64_t ownerToken,
        std::uint64_t panelHandle) noexcept
    {
        try {
            std::scoped_lock lock(mutex_);
            auto* panel = findPanelLocked(panelHandle);
            if (!panel) {
                return rpsui::api::Result::PanelNotRegistered;
            }
            if (panel->ownerToken != ownerToken) {
                return rpsui::api::Result::OwnershipMismatch;
            }
            if (panel->closing) return api::Result::PanelClosing;
            if (activeResize_.panelHandle == panelHandle || activeMove_.panelHandle == panelHandle) clearPointerStateLocked();
            const float aspect = panel->layoutWidth / panel->layoutHeight;
            panel->pose = panel->presentedPose;
            panel->pose.physicalWidth = panel->defaultPhysicalWidth;
            panel->pose.physicalHeight =
                panel->defaultPhysicalWidth / aspect;
            ++panel->stateSequence;
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::pulseHaptic(
        std::uint64_t ownerToken,
        rpsui::api::framework::PhysicalHand hand,
        float strength) const noexcept
    {
        try {
            if ((hand != api::framework::PhysicalHand::Left && hand != api::framework::PhysicalHand::Right) ||
                !std::isfinite(strength) || strength < 0.0f) {
                return rpsui::api::Result::InvalidArgument;
            }
            {
                std::scoped_lock lock(mutex_);
                if (!hasConsumerLocked(ownerToken)) return rpsui::api::Result::OwnershipMismatch;
            }
            haptics::request(hand, strength);
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::getPanelState(
        std::uint64_t ownerToken,
        std::uint64_t panelHandle,
        rpsui::api::framework::PanelState& outState) const noexcept
    {
        try {
            outState = {};
            std::scoped_lock lock(mutex_);
            const auto* panel = findPanelLocked(panelHandle);
            if (!panel) {
                return rpsui::api::Result::PanelNotRegistered;
            }
            if (panel->ownerToken != ownerToken) {
                return rpsui::api::Result::OwnershipMismatch;
            }
            outState.sequence = panel->stateSequence;
            outState.pose = panel->pose;
            outState.pointerHand = panel->input.hand;
            outState.hoveredResizeHandle = panel->input.hovered;
            outState.activeResizeHandle = panel->input.active;
            outState.open = panel->open ? 1 : 0;
            outState.pointerValid = panel->input.valid ? 1 : 0;
            outState.primaryDown = panel->input.primaryDown ? 1 : 0;
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::getOpeningPose(
        std::uint64_t ownerToken,
        std::uint64_t panelHandle,
        rpsui::api::framework::PanelPose& outPose) const noexcept
    {
        try {
            outPose = {};
            std::scoped_lock lock(mutex_);
            const auto* panel = findPanelLocked(panelHandle);
            if (!panel) {
                return rpsui::api::Result::PanelNotRegistered;
            }
            if (panel->ownerToken != ownerToken) {
                return rpsui::api::Result::OwnershipMismatch;
            }
            float head[3]{}, forward[3]{};
            if (!input::headPose(head, forward)) {
                return rpsui::api::Result::FrameworkNotReady;
            }
            // From the headset's place and heading, as Mods Config's menu hangs from the upright headset
            // node, fDistance ahead; upright and just under the eyes, where a panel's keyboard under it
            // stays above the floor (Mods Config's fHeight and fTilt put it into the floor).
            const auto& placement = settings::current()->panel;
            rpsui::api::framework::PanelPose pose;
            for (std::size_t axis = 0; axis < 3; ++axis) {
                const float vertical = axis == 2 ? 1.0f : 0.0f;
                pose.center[axis] = head[axis] + forward[axis] * placement.distance - vertical * api::framework::kOpeningDrop;
                pose.up[axis] = vertical;
                pose.front[axis] = -forward[axis];
            }
            pose.right[0] = forward[1];
            pose.right[1] = -forward[0];
            pose.right[2] = 0.0f;
            pose.physicalWidth = std::clamp(panel->layoutWidth * placement.unitsPerLayoutUnit(),
                panel->minimumPhysicalWidth, panel->maximumPhysicalWidth);
            pose.physicalHeight = pose.physicalWidth * panel->layoutHeight / panel->layoutWidth;
            outPose = pose;
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    rpsui::api::Result FrameworkRuntime::getPointedPanel(
        std::uint64_t ownerToken,
        rpsui::api::framework::PhysicalHand hand,
        std::uint64_t& outPanelHandle) const noexcept
    {
        try {
            outPanelHandle = 0;
            const std::size_t side = hand == api::framework::PhysicalHand::Left ? 0u :
                hand == api::framework::PhysicalHand::Right                      ? 1u :
                                                                                   pointerRays_.size();
            if (side >= pointerRays_.size()) {
                return rpsui::api::Result::InvalidArgument;
            }
            std::scoped_lock lock(mutex_);
            if (!hasConsumerLocked(ownerToken)) {
                return rpsui::api::Result::OwnerNotRegistered;
            }
            // Another mod's panel is reported as none: to the caller the ray is off its panels.
            const auto* panel = findPanelLocked(pointerRays_[side].hitPanel);
            outPanelHandle = panel && panel->ownerToken == ownerToken ? panel->panelHandle : 0;
            return rpsui::api::Result::Ok;
        } catch (...) {
            return rpsui::api::Result::InternalError;
        }
    }

    bool FrameworkRuntime::requestInputSuppressionLocked(
        const api::input::Frame& snapshot, pointer_hand_selection::Hand hand) noexcept
    {
        bool config = handState_[handIndex(hand)].backPressDrain;
        for (const auto index : openPanels_)
            config |= api::framework::hasPanelFlag(panels_[index].flags, api::framework::PanelFlag::ConfigNavigation) ||
                api::framework::hasPanelFlag(panels_[index].flags, api::framework::PanelFlag::Movable);
        const bool accepted=input::captureHost(static_cast<unsigned>(handIndex(hand)), snapshot.ready, config);
        if (accepted) suppressedHands_ |= suppressionBit(hand);
        return accepted && snapshot.ready;
    }

    void FrameworkRuntime::clearInputSuppressionLocked(pointer_hand_selection::Hand hand) noexcept
    {
        input::captureHost(static_cast<unsigned>(handIndex(hand)), false, false);
        suppressedHands_ &= static_cast<std::uint8_t>(~suppressionBit(hand));
    }

    void FrameworkRuntime::clearAllInputSuppressionLocked() noexcept
    {
        clearInputSuppressionLocked(pointer_hand_selection::Hand::Left);
        clearInputSuppressionLocked(pointer_hand_selection::Hand::Right);
    }

    void FrameworkRuntime::clearPointerStateLocked() noexcept
    {
        for (const auto index : openPanels_) {
            panels_[index].input = {};
        }
        for (auto& state : handState_) {
            // A panel closing on a press edge must not hand the rest of that press to the game.
            state.focusedPressDrain |= state.clickGate.leaseAccepted && state.rawPrimaryPrevious;
            state.backPressDrain |= state.backGate.neutralObserved && state.rawGripPrevious;
            pointer_click_gate::reset(state.clickGate);
            pointer_click_gate::reset(state.backGate);
            grip_gesture::reset(state.grip);
            state.rawPrimaryPrevious = false;
            state.gameplayPressLatched = false;
            state.focusedPanel = 0;
        }
        for (auto& scroll : scrollState_) {
            contextual_scroll::reset(scroll);
        }
        pointer_hand_selection::reset(pointerSelection_);
        pointerPanelHandle_ = 0;
        activeResize_ = {};
        activeMove_ = {};
    }

    void FrameworkRuntime::updatePointerLocked(
        const api::input::Frame& snapshot) noexcept
    {
        for (const auto index : openPanels_) {
            panels_[index].input = {};
        }

        std::array<HandSample, 2> samples{};
        for (std::size_t index = 0; index < samples.size(); ++index) {
            const auto& transform = snapshot.hands[index];
            const float directionLength = std::hypot(transform.forward[0], transform.forward[1], transform.forward[2]);
            auto& sample = samples[index];
            if (transform.valid && std::isfinite(directionLength) &&
                directionLength > 0.0001f) {
                sample.ray = {
                    .origin = {
                        transform.position[0],
                        transform.position[1],
                        transform.position[2],
                    },
                    .direction = {
                        transform.forward[0] / directionLength,
                        transform.forward[1] / directionLength,
                        transform.forward[2] / directionLength,
                    },
                    .maxDistance = kPointerMaximumDistance,
                };
                sample.rayValid =
                    pointer_panel_intersection::finite(sample.ray.origin) &&
                    pointer_panel_intersection::finite(sample.ray.direction);
            }

            if (sample.rayValid) {
                float nearest = (std::numeric_limits<float>::max)();
                for (const auto panelIndex : openPanels_) {
                    const auto& panel = panels_[panelIndex];
                    if (panel.passive) {
                        continue;
                    }
                    pointer_panel_intersection::Hit hit{};
                    if (pointer_panel_intersection::intersect(
                            sample.ray,
                            intersectionPanel(panel.pose, panel.flags),
                            hit) &&
                        hit.inside && api::framework::panelContains(panel.flags, hit.u, hit.v) &&
                        hit.distance < nearest) {
                        nearest = hit.distance;
                        sample.hit = hit;
                        sample.hitPanel = panel.panelHandle;
                        sample.hitDistance = hit.distance;
                    }
                }
            }

            pointerRays_[index] = {
                .valid = sample.rayValid,
                .origin = sample.ray.origin,
                .direction = sample.ray.direction,
                .hitDistance = sample.hitPanel ? sample.hitDistance : 0.0f,
                .hitPanel = sample.hitPanel,
            };

            const auto* hitPanel = findPanelLocked(sample.hitPanel);
            sample.configNavigation = hitPanel && api::framework::hasPanelFlag(hitPanel->flags, api::framework::PanelFlag::ConfigNavigation);
            sample.gripPanel = sample.configNavigation ||
                (hitPanel && api::framework::hasPanelFlag(hitPanel->flags, api::framework::PanelFlag::Movable));
            sample.stick = {transform.stick[0], transform.stick[1]};
            sample.rawBackAvailable = sample.gripPanel && transform.valid;
            sample.rawGripDown = transform.valid && input::rawButton(static_cast<unsigned>(index), 2);
            sample.rawBackDown = sample.rawBackAvailable && sample.rawGripDown;
            sample.rawAvailable = transform.valid;
            sample.rawPrimaryDown = transform.valid && (input::rawButton(static_cast<unsigned>(index), kTriggerButton) || input::rawButton(static_cast<unsigned>(index), kFaceButton));

            auto& handState = handState_[index];
            const bool risingRaw =
                sample.rawPrimaryDown &&
                !handState.rawPrimaryPrevious;
            if (!sample.rawPrimaryDown) {
                handState.gameplayPressLatched = false;
            } else if (risingRaw && sample.hitPanel == 0) {
                handState.gameplayPressLatched = true;
            }
            handState.rawPrimaryPrevious = sample.rawPrimaryDown;
            // A grip that began under the lease is a consumed back press. Back closes Config
            // without a pointer press, so this also catches the panel vanishing under it.
            if (!sample.rawGripDown) {
                handState.backPressDrain = false;
            } else if (handState.rawGripPrevious && handState.backGate.neutralObserved && !sample.rawBackAvailable) {
                handState.backPressDrain = true;
            }
            handState.rawGripPrevious = sample.rawGripDown;
        }

        // Focused panels use the single visible pointer as their capture owner.
        // Legacy panels retain the existing drag/resize lease rules.
        bool hasFocusedCandidate = false;
        for (std::size_t index = 0; index < samples.size(); ++index) {
            const auto* hit = findPanelLocked(samples[index].hitPanel);
            hasFocusedCandidate |= hit && hit->focusedInput;
            auto& state = handState_[index];
            if (!samples[index].rawPrimaryDown) state.focusedPressDrain = false;
            if (state.focusedPanel && state.focusedPanel != samples[index].hitPanel) {
                state.focusedPressDrain |= state.clickGate.leaseAccepted && samples[index].rawPrimaryDown;
                pointer_click_gate::reset(state.clickGate);
                pointer_click_gate::reset(state.backGate);
                if (pointerSelection_.active == pointerHand(index)) {
                    pointerSelection_.submittedPrimaryDown = false;
                    pointerSelection_.pressBeganOnPanel = false;
                    pointerPanelHandle_ = 0;
                }
                state.focusedPanel = 0;
            }
        }
        if (hasFocusedCandidate) {
            const auto candidate = [&](std::size_t index) {
                const auto& sample = samples[index];
                return pointer_hand_selection::Candidate{
                    .valid = sample.rayValid,
                    .hitsPanel = sample.hitPanel != 0,
                    .primaryDown = sample.rawPrimaryDown && !handState_[index].gameplayPressLatched &&
                        !handState_[index].focusedPressDrain,
                    .navigationIntent = sample.rawBackDown ||
                        contextual_scroll::remapAxis(sample.stick.x) != 0 ||
                        contextual_scroll::remapAxis(sample.stick.y) != 0,
                };
            };
            const auto owner = pointer_hand_selection::choose(pointerSelection_, candidate(0), candidate(1),
                snapshot.leftHanded ? pointer_hand_selection::Hand::Left : pointer_hand_selection::Hand::Right).hand;
            for (std::size_t index = 0; index < samples.size(); ++index) {
                const auto* hit = findPanelLocked(samples[index].hitPanel);
                if (!hit || !hit->focusedInput) continue;
                auto& state = handState_[index];
                if (owner != pointerHand(index)) {
                    state.focusedPressDrain |= state.clickGate.leaseAccepted && samples[index].rawPrimaryDown;
                    samples[index].hitPanel = 0;
                    state.focusedPanel = 0;
                    pointer_click_gate::reset(state.clickGate);
                    pointer_click_gate::reset(state.backGate);
                } else if (state.focusedPanel != samples[index].hitPanel) {
                    pointer_click_gate::reset(state.clickGate);
                    pointer_click_gate::reset(state.backGate);
                    state.focusedPanel = samples[index].hitPanel;
                }
            }
        }

        for (std::size_t index = 0; index < samples.size(); ++index) {
            const auto hand = pointerHand(index);
            const auto selectedPolicyHand = hand;
            const bool ownsPress =
                pointerSelection_.active == selectedPolicyHand &&
                pointerSelection_.submittedPrimaryDown &&
                pointerSelection_.pressBeganOnPanel;
            const bool resizing =
                activeResize_.active &&
                activeResize_.hand == selectedPolicyHand;
            const bool moving = activeMove_.active && activeMove_.hand == selectedPolicyHand;
            const bool wantsLease =
                !handState_[index].gameplayPressLatched &&
                (samples[index].hitPanel != 0 ||
                 ownsPress ||
                 resizing ||
                 moving);
            if (wantsLease) {
                if (handState_[index].focusedPanel) {
                    samples[index].leaseAccepted = input::captureHost(static_cast<unsigned>(index),
                        snapshot.ready, samples[index].gripPanel || handState_[index].backPressDrain || moving);
                    if (samples[index].leaseAccepted) suppressedHands_ |= suppressionBit(hand);
                } else {
                    samples[index].leaseAccepted = requestInputSuppressionLocked(snapshot, hand);
                }
            } else if (handState_[index].focusedPressDrain || handState_[index].backPressDrain) {
                // Prevent an already consumed click becoming a shot on pointer exit or panel close.
                // The locomotion/turn stick is released on this same input frame.
                input::captureHost(static_cast<unsigned>(index), snapshot.ready, handState_[index].backPressDrain, false);
                suppressedHands_ |= suppressionBit(hand);
            } else {
                clearInputSuppressionLocked(hand);
            }
            samples[index].submittedPrimaryDown =
                pointer_click_gate::advance(
                    handState_[index].clickGate,
                    snapshot.sequence,
                    samples[index].rawAvailable,
                    samples[index].rawPrimaryDown,
                    samples[index].leaseAccepted);
            samples[index].submittedBackDown = pointer_click_gate::advance(
                handState_[index].backGate, snapshot.sequence,
                samples[index].rawBackAvailable, samples[index].rawBackDown,
                samples[index].leaseAccepted && samples[index].gripPanel);
        }

        // Grip: a tap released on the panel is Back; held on a movable panel it carries it.
        const auto settings = settings::current();
        for (std::size_t index = 0; index < samples.size(); ++index) {
            auto& sample = samples[index];
            const auto* hit = findPanelLocked(sample.hitPanel);
            const auto step = grip_gesture::advance(handState_[index].grip, {
                .gatedDown = sample.submittedBackDown,
                .rawDown = sample.rawGripDown,
                .panel = sample.hitPanel,
                .panelMovable = hit && api::framework::hasPanelFlag(hit->flags, api::framework::PanelFlag::Movable),
                .seconds = snapshot.seconds,
                .holdSeconds = settings->gripMoveSeconds,
            });
            if (step.back) {
                if (auto* panel = findPanelLocked(step.back);
                    panel && api::framework::hasPanelFlag(panel->flags, api::framework::PanelFlag::ConfigNavigation)) {
                    ++panel->backSequence;
                }
            }
            if (step.beginMove && hit && !activeResize_.active && !activeMove_.active) {
                activeMove_ = {
                    .active = true,
                    .panelHandle = hit->panelHandle,
                    .hand = pointerHand(index),
                    .grab = panel_move::begin(hit->pose, sample.ray.origin, sample.ray.direction, sample.hitDistance),
                    .pointerX = sample.hit.u * hit->layoutWidth,
                    .pointerY = sample.hit.v * hit->layoutHeight,
                    .lastSeconds = snapshot.seconds,
                };
                pointerPanelHandle_ = hit->panelHandle;
                haptics::request(sdkHand(pointerHand(index)), haptics::kPressTick);
                log::info("Panel {} moving with hand {}", hit->panelHandle, index);
            }
            if (step.endMove && activeMove_.active && activeMove_.hand == pointerHand(index)) {
                log::info("Panel {} placed", activeMove_.panelHandle);
                activeMove_ = {};
                pointerPanelHandle_ = 0;
            }
        }

        // Bounded samples distinguish pose/ray failures from capture failures
        // during independent-input runtime qualification.
        const auto* tracePanel = openPanels_.empty() ? nullptr : &panels_[openPanels_.front()];
        const auto traceHandle = tracePanel ? tracePanel->panelHandle : 0;
        if (traceHandle != pointerTracePanel_) {
            pointerTracePanel_ = traceHandle;
            pointerTraceSamples_ = 0;
            pointerTraceNextTime_ = 0;
        }
        if (traceHandle && pointerTraceSamples_ < 6 && snapshot.seconds >= pointerTraceNextTime_) {
            ++pointerTraceSamples_;
            pointerTraceNextTime_ = snapshot.seconds + 1;
            for (unsigned side = 0; side < samples.size(); ++side) {
                const auto& sample = samples[side];
                pointer_panel_intersection::Hit hit{};
                const bool planeHit = sample.rayValid && pointer_panel_intersection::intersect(sample.ray, intersectionPanel(tracePanel->pose, tracePanel->flags), hit);
                log::info("UI pointer sample: frame={} hand={} valid={} origin=({:.2f},{:.2f},{:.2f}) direction=({:.3f},{:.3f},{:.3f}) panel={} planeHit={} uv=({:.3f},{:.3f}) hitPanel={} capture={} rawDown={} click={}",
                    snapshot.sequence, side, sample.rayValid, sample.ray.origin.x, sample.ray.origin.y, sample.ray.origin.z,
                    sample.ray.direction.x, sample.ray.direction.y, sample.ray.direction.z, traceHandle, planeHit, hit.u, hit.v,
                    sample.hitPanel, sample.leaseAccepted, sample.rawPrimaryDown, sample.submittedPrimaryDown);
            }
        }

        const auto releaseUnselectedFocused = [&](pointer_hand_selection::Hand selected) {
            for (std::size_t index=0;index<samples.size();++index) {
                auto& state=handState_[index];
                if (!state.focusedPanel || pointerHand(index)==selected) continue;
                state.focusedPressDrain |= state.clickGate.leaseAccepted && state.clickGate.neutralObserved && samples[index].rawPrimaryDown;
                state.focusedPanel=0;
                pointer_click_gate::reset(state.clickGate);
                pointer_click_gate::reset(state.backGate);
                if (state.focusedPressDrain || state.backPressDrain) {
                    input::captureHost(static_cast<unsigned>(index),snapshot.ready,state.backPressDrain,false);
                } else clearInputSuppressionLocked(pointerHand(index));
            }
        };

        if (activeMove_.active) {
            releaseUnselectedFocused(activeMove_.hand);
            const auto& sample = samples[handIndex(activeMove_.hand)];
            auto* panel = findPanelLocked(activeMove_.panelHandle);
            if (!panel || !panel->open || !sample.rayValid) {
                clearPointerStateLocked();
                return;
            }
            panel_move::push(activeMove_.grab, sample.stick.y,
                static_cast<float>(snapshot.seconds - activeMove_.lastSeconds));
            activeMove_.lastSeconds = snapshot.seconds;
            panel->pose = panel_move::follow(activeMove_.grab, sample.ray.origin, sample.ray.direction);
            ++panel->stateSequence;
            panel->input.hand = sdkHand(activeMove_.hand);
            panel->input.valid = true;
            panel->input.x = activeMove_.pointerX;
            panel->input.y = activeMove_.pointerY;
            return;
        }

        if (activeResize_.active) {
            releaseUnselectedFocused(activeResize_.hand);
            const std::size_t index =
                handIndex(activeResize_.hand);
            auto& sample = samples[index];
            auto* panel = findPanelLocked(activeResize_.panelHandle);
            const auto resizeHand = activeResize_.hand;
            pointer_panel_intersection::Hit hit{};
            const bool planeHit =
                panel &&
                sample.rayValid &&
                pointer_panel_intersection::intersect(
                    sample.ray,
                    intersectionPanel(activeResize_.initialPose, panel ? panel->flags : 0u),
                    hit);
            if (!panel || !planeHit) {
                clearPointerStateLocked();
                return;
            }
            if (sample.rawPrimaryDown && !sample.leaseAccepted) {
                clearPointerStateLocked();
                return;
            }

            const panel_resize::Constraints constraints{
                // The panel keeps the shape it has.
                .aspectRatio = panel->pose.physicalWidth / panel->pose.physicalHeight,
                .minimumWidth = panel->minimumPhysicalWidth,
                .maximumWidth = panel->maximumPhysicalWidth,
            };
            if (sample.submittedPrimaryDown) {
                const auto geometry = panel_resize::update(
                    activeResize_.drag,
                    hit.horizontal,
                    hit.vertical,
                    constraints);
                panel->pose = activeResize_.initialPose;
                for (std::size_t axis = 0; axis < 3; ++axis) {
                    panel->pose.center[axis] +=
                        panel->pose.right[axis] * geometry.centerX +
                        panel->pose.up[axis] * geometry.centerY;
                }
                panel->pose.physicalWidth = geometry.width;
                panel->pose.physicalHeight = geometry.height;
                ++panel->stateSequence;
            } else if (!sample.rawPrimaryDown) {
                activeResize_ = {};
                pointerSelection_.active = resizeHand;
                pointerSelection_.submittedPrimaryDown = false;
                pointerSelection_.pressBeganOnPanel = false;
                pointerPanelHandle_ = 0;
            }

            panel->input.hand = sdkHand(resizeHand);
            panel->input.valid = true;
            panel->input.x =
                hit.u * panel->layoutWidth;
            panel->input.y =
                hit.v * panel->layoutHeight;
            panel->input.active = sdkResizeHandle(
                activeResize_.active ?
                    activeResize_.drag.handle :
                    panel_resize::Handle::None);
            panel->input.hovered = panel->input.active;
            return;
        }

        const pointer_hand_selection::Candidate leftCandidate{
            .valid = samples[0].rayValid,
            .hitsPanel = samples[0].hitPanel != 0,
            .primaryDown = samples[0].submittedPrimaryDown,
            .navigationIntent = samples[0].submittedBackDown ||
                contextual_scroll::remapAxis(samples[0].stick.x) != 0 || contextual_scroll::remapAxis(samples[0].stick.y) != 0,
        };
        const pointer_hand_selection::Candidate rightCandidate{
            .valid = samples[1].rayValid,
            .hitsPanel = samples[1].hitPanel != 0,
            .primaryDown = samples[1].submittedPrimaryDown,
            .navigationIntent = samples[1].submittedBackDown ||
                contextual_scroll::remapAxis(samples[1].stick.x) != 0 || contextual_scroll::remapAxis(samples[1].stick.y) != 0,
        };
        const auto preferred =
            snapshot.leftHanded ?
            pointer_hand_selection::Hand::Left :
            pointer_hand_selection::Hand::Right;
        const auto decision = pointer_hand_selection::choose(
            pointerSelection_,
            leftCandidate,
            rightCandidate,
            preferred);
        releaseUnselectedFocused(decision.hand);
        if (decision.hand == pointer_hand_selection::Hand::None) {
            return;
        }

        const std::size_t selectedIndex =
            decision.hand == pointer_hand_selection::Hand::Left ? 0u : 1u;
        auto& sample = samples[selectedIndex];
        const auto& selectedCandidate =
            selectedIndex == 0 ? leftCandidate : rightCandidate;

        std::uint64_t selectedPanel =
            decision.previousPrimaryDown && pointerPanelHandle_ != 0 ?
            pointerPanelHandle_ :
            sample.hitPanel;
        auto* panel = findPanelLocked(selectedPanel);
        if (!panel || !sample.rayValid) {
            return;
        }

        pointer_panel_intersection::Hit hit{};
        if (!pointer_panel_intersection::intersect(
                sample.ray,
                intersectionPanel(panel->pose, panel->flags),
                hit)) {
            return;
        }
        const bool controlsPanel =
            api::framework::panelContains(panel->flags, hit.u, hit.v) ||
            (!panel->focusedInput && decision.previousPrimaryDown && decision.pressBeganOnPanel);
        const auto resizeHandle =
            hit.inside && !api::framework::hasPanelFlag(panel->flags, api::framework::PanelFlag::FixedSize) ?
            panel_resize::hitTest(
                hit.u,
                hit.v,
                panel->layoutWidth,
                panel->layoutHeight) :
            panel_resize::Handle::None;
        const bool sameHand =
            pointerSelection_.active == decision.hand;
        const bool risingPrimary =
            selectedCandidate.primaryDown &&
            !(sameHand && pointerSelection_.submittedPrimaryDown);

        if (risingPrimary &&
            resizeHandle != panel_resize::Handle::None) {
            const panel_resize::Constraints constraints{
                // The panel keeps the shape it has.
                .aspectRatio = panel->pose.physicalWidth / panel->pose.physicalHeight,
                .minimumWidth = panel->minimumPhysicalWidth,
                .maximumWidth = panel->maximumPhysicalWidth,
            };
            activeResize_.active = true;
            activeResize_.panelHandle = panel->panelHandle;
            activeResize_.hand = decision.hand;
            activeResize_.drag = panel_resize::begin(
                resizeHandle,
                panel->pose.physicalWidth,
                constraints);
            activeResize_.initialPose = panel->pose;
            pointerPanelHandle_ = panel->panelHandle;
            pointer_hand_selection::commit(
                pointerSelection_,
                decision,
                selectedCandidate);
            panel->input.hand = sdkHand(decision.hand);
            panel->input.valid = true;
            panel->input.x =
                hit.u * panel->layoutWidth;
            panel->input.y =
                hit.v * panel->layoutHeight;
            panel->input.hovered = sdkResizeHandle(resizeHandle);
            panel->input.active = sdkResizeHandle(resizeHandle);
            return;
        }

        if (risingPrimary && hit.inside) {
            pointerPanelHandle_ = panel->panelHandle;
        }
        pointer_hand_selection::commit(
            pointerSelection_,
            decision,
            selectedCandidate);

        panel->input.hand = sdkHand(decision.hand);
        panel->input.valid = hit.inside || controlsPanel;
        panel->input.x =
            hit.u * panel->layoutWidth;
        panel->input.y =
            hit.v * panel->layoutHeight;
        panel->input.primaryDown =
            controlsPanel && selectedCandidate.primaryDown;
        panel->input.hovered = sdkResizeHandle(resizeHandle);

        const auto stick = sample.stick;
        const auto scroll = contextual_scroll::update(
            scrollState_[selectedIndex],
            controlsPanel,
            !panel->input.primaryDown,
            { stick.x, stick.y });
        if (scroll.routesWheel) {
            panel->input.scrollX = scroll.wheelX;
            panel->input.scrollY = scroll.wheelY;
        }
        contextual_scroll::reset(
            scrollState_[selectedIndex == 0 ? 1 : 0]);

        if (!selectedCandidate.primaryDown &&
            decision.previousPrimaryDown) {
            pointerPanelHandle_ = 0;
        }
    }

    void FrameworkRuntime::publishPointerLocked() noexcept
    {
        try {
            auto& vertices = pointerScratch_;
            vertices.clear();
            const auto settingsNow = settings::current();
            const auto& style = settingsNow->pointer;
            float headPosition[3]{};
            const bool headKnown = input::headPosition(headPosition);
            const PointerVector head{ headPosition[0], headPosition[1], headPosition[2] };
            std::size_t markedHand = pointerRays_.size();
            for (const auto index : openPanels_) {
                const auto& panel = panels_[index];
                const auto hand = panel.input.hand;
                const std::size_t side = hand == api::framework::PhysicalHand::Left ? 0u :
                    hand == api::framework::PhysicalHand::Right                      ? 1u :
                                                                                       pointerRays_.size();
                if (!panel.input.valid || side >= pointerRays_.size() || !pointerRays_[side].valid ||
                    !(panel.layoutWidth > 0.0f) || !(panel.layoutHeight > 0.0f)) {
                    continue;
                }
                const auto& pose = panel.pose;
                const auto surface = intersectionPanel(pose, panel.flags);
                const auto across = (panel.input.x / panel.layoutWidth - 0.5f) * pose.physicalWidth;
                const auto above = (0.5f - panel.input.y / panel.layoutHeight) * pose.physicalHeight;
                // The mark lies on the surface where the pointer is, along its curve.
                PointerVector center{}, right{};
                pointer_panel_intersection::surfaceAt(surface, across, above, center, right);
                const PointerVector up = surface.up;
                const auto& ray = pointerRays_[side];
                const float distance = pointer_panel_intersection::dot(pointer_panel_intersection::subtract(center, ray.origin), ray.direction);
                if (!pointer_panel_intersection::finite(center) || !(distance > 0.0f)) continue;
                if (headKnown) addRay(vertices, style, head, ray.origin, ray.direction, (std::min)(distance, style.rayMaxLength), 1.0f);
                addMark(vertices, style, center, right, scaled(up, -1.0f));
                markedHand = side;
                break;
            }
            for (std::size_t side = 0; headKnown && side < pointerRays_.size(); ++side) {
                const auto& ray = pointerRays_[side];
                if (side == markedHand || !ray.valid || !(ray.hitDistance > 0.0f)) continue;
                addRay(vertices, style, head, ray.origin, ray.direction, (std::min)(ray.hitDistance, style.rayMaxLength), kOtherRayOpacity);
            }
            world_draw::store().setPointer(vertices, world_draw::currentFrame());
        } catch (...) {
            pointerScratch_.clear();
            world_draw::store().setPointer({}, world_draw::currentFrame());
        }
    }

    void FrameworkRuntime::handleInputFrame(
        const api::input::Frame& snapshot) noexcept
    {
        try {
            std::scoped_lock lock(mutex_);
            // Polling threads observe the preceding complete mask until the
            // new pointer decision is final, never provisional hand captures.
            struct HostFrame {
                HostFrame() noexcept {input::beginHostFrame();}
                ~HostFrame() {input::endHostFrame();}
            } hostFrame;
            numberInputReady_=snapshot.ready;
            if (!snapshot.ready) {
                clearPointerStateLocked();
                // A game menu takes the input itself. When input yields to Mods Config's menu
                // instead, the input service keeps withholding the held press until release.
                for (auto& state : handState_) {
                    state.focusedPressDrain = false;
                    state.backPressDrain = false;
                }
                clearAllInputSuppressionLocked();
                pointerRays_ = {};
                publishPointerLocked();
                return;
            }
            updatePointerLocked(snapshot);
            publishPointerLocked();
        } catch (...) {
            static std::atomic_bool logged = false;
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                log::error("RPS UI Framework pointer frame failed");
            }
        }
    }
}
