#include "ContextualScrollPolicy.h"
#include "GripGesture.h"
#include <RPS_UI_Framework/BindingText.h>
#include "PanelMovePolicy.h"
#include "InputCapturePolicy.h"
#include "KeyboardCapturePolicy.h"
#include "NativeWandPose.h"
#include "PanelResizePolicy.h"
#include "PointerClickGate.h"
#include "PointerHandSelection.h"
#include "PointerPanelIntersection.h"
#include <RPS_UI_Framework/Framework.h>
#include "render/EngineStereoSubmissionPolicy.h"

#include <chrono>
#include <array>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>

namespace
{
    void require(bool condition, const std::string& message)
    {
        if (!condition) {
            throw std::runtime_error(message);
        }
    }

    void testNativeWandPointer()
    {
        using namespace rpsui::pointer_panel_intersection;
        require(rpsui::input_policy::validPointerAim(-160,0) && rpsui::input_policy::validPointerAim(20,0),
            "calibrated forward baseline cannot use the full pitch adjustment range");
        require(!rpsui::input_policy::validPointerAim(-181,0) && !rpsui::input_policy::validPointerAim(0,91) &&
            !rpsui::input_policy::validPointerAim(std::nanf(""),0), "invalid pointer calibration accepted");
        struct Transform {
            std::array<std::array<float, 4>, 3> rotate{};
            std::array<float, 3> translate{ -79000, 90000, 7950 };
            float scale{ 1 };
        } transform;
        for (float yaw : { -2.1f, 0.0f, 1.2f }) {
            for (float pitch : { -0.4f, 0.0f, 0.5f }) {
                const float sy = std::sin(yaw), cy = std::cos(yaw);
                const float sp = std::sin(pitch), cp = std::cos(pitch);
                transform.rotate = {{{cy, -sy, 0, 0}, {sy * cp, cy * cp, sp, 0}, {-sy * sp, -cy * sp, cp, 0}}};
                rpsui::api::input::HandInput hand;
                require(rpsui::input_policy::nativeWandPose(transform, hand), "valid native wand pose rejected");
                const Vector origin{hand.position[0], hand.position[1], hand.position[2]};
                const Vector direction{hand.forward[0], hand.forward[1], hand.forward[2]};
                const Vector forward{sy * cp, cy * cp, sp};
                const Panel panel{
                    .center = addScaled(origin, forward, 100),
                    .right = {cy, -sy, 0}, .up = {-sy * sp, -cy * sp, cp},
                    .front = {-forward.x, -forward.y, -forward.z}, .width = 95, .height = 95,
                };
                Hit hit;
                require(intersect({origin, direction, 200}, panel, hit) && hit.inside &&
                    std::fabs(hit.u - .5f) < .001f && std::fabs(hit.v - .5f) < .001f,
                    "native pointer missed aimed-at panel after controller yaw/pitch");
            }
        }
        rpsui::api::input::HandInput hand;
        transform.rotate = {{{1,0,0,0},{0,0,1,0},{0,-1,0,0}}};
        require(rpsui::input_policy::nativeWandPose(transform, hand) && std::fabs(hand.forward[2]-1) < .001f,
            "upward controller fixture does not reproduce the reported aim");
        require(rpsui::input_policy::nativeWandPose(transform, hand, rpsui::input_policy::pointerAimDirection(-75,0)) &&
            std::fabs(hand.forward[0]) < .001f && std::fabs(hand.forward[1]-.9659258f) < .001f && std::fabs(hand.forward[2]-.258819f) < .001f,
            "downward pitch correction did not move upward controller aim toward forward");
        require(rpsui::input_policy::nativeWandPose(transform, hand, rpsui::input_policy::pointerAimDirection(0,90)) &&
            std::fabs(hand.forward[0]-1) < .001f, "positive yaw did not aim toward controller right");
        require(rpsui::input_policy::nativeWandPose(transform, hand, rpsui::input_policy::pointerAimDirection(-160,0)) &&
            std::fabs(hand.forward[1]-.3420201f) < .001f && std::fabs(hand.forward[2]+.9396926f) < .001f,
            "calibrated downward aim was clipped at the native pitch limit");
        transform.scale = 0;
        require(!rpsui::input_policy::nativeWandPose(transform, hand), "zero-scale wand accepted");
        transform.scale = 1;
        transform.rotate[1] = {};
        require(!rpsui::input_policy::nativeWandPose(transform, hand), "degenerate wand direction accepted");
    }

    void testApiContract()
    {
        using namespace rpsui::api;
        static_assert(offsetof(input::Api, capturedButtons) == 32);
        static_assert(offsetof(input::Api, setPointerAim) == 40);
        static_assert(offsetof(input::Api, captureKeyboard) == 48);
        static_assert(offsetof(input::KeyboardRead, count) == 264 && offsetof(input::KeyboardRead, focused) == 268);
        // A swallowed release would leave the key held in the game's key table.
        require(rpsui::keyboard_policy::swallowsRawKey(0) && !rpsui::keyboard_policy::swallowsRawKey(rpsui::keyboard_policy::kRawKeyBreak),
            "raw key press and release handling inverted");
        require(rpsui::keyboard_policy::swallowsRawKey(2) && !rpsui::keyboard_policy::swallowsRawKey(rpsui::keyboard_policy::kRawKeyBreak | 2),
            "extended key flag changed raw key handling");
        rpsui::keyboard_policy::EventQueue queue;
        std::uint32_t pushed = 0;
        while (queue.push(input::KeyboardEventKind::Character, pushed)) ++pushed;
        require(pushed == 256, "keyboard queue capacity changed");
        std::array<input::KeyboardEvent, 8> events{};
        require(queue.drain(events) == events.size() && events[0].code == 0 && events[7].code == 7, "keyboard queue lost order");
        require(queue.push(input::KeyboardEventKind::Key, 999), "drained keyboard queue did not reopen");
        queue.clear();
        require(queue.drain(events) == 0, "cleared keyboard queue kept keys for the next owner");
        static_assert(offsetof(framework::PanelDrawFrame, backPressed) == 178);
        static_assert(offsetof(framework::PanelRegistration, flags) == 192);
        static_assert(offsetof(framework::PanelRegistration, imgui) == 200);
        static_assert(offsetof(framework::PanelRegistration, drawCallback) == 264);
        const auto circle = static_cast<std::uint32_t>(framework::PanelFlag::CircularInput);
        require(framework::panelContains(0, 0.01f, 0.01f), "existing rectangle lost its corner");
        require(!framework::panelContains(circle, 0.01f, 0.01f), "circular panel captured a transparent corner");
        require(framework::panelContains(circle, 0.5f, 0.5f), "circular panel lost its center");
        require(framework::panelContains(circle, 0.5f, 0.0f), "circular panel lost its edge");
        require(
            static_cast<std::uint32_t>(framework::ResizeHandle::BottomRight) ==
                static_cast<std::uint32_t>(
                    rpsui::panel_resize::Handle::BottomRight),
            "resize handle ABI disagrees with host policy");
    }

    void testPointerSelection()
    {
        using namespace rpsui::pointer_hand_selection;
        State state{};
        const Candidate left{
            .valid = true,
            .hitsPanel = true,
            .primaryDown = false,
        };
        const Candidate right{
            .valid = true,
            .hitsPanel = false,
            .primaryDown = false,
        };
        auto decision = choose(state, left, right, Hand::Right);
        require(decision.hand == Hand::Left, "nearest hitting hand was not selected");
        commit(state, decision, left);

        const Candidate pressedLeft{
            .valid = true,
            .hitsPanel = true,
            .primaryDown = true,
        };
        decision = choose(state, pressedLeft, right, Hand::Right);
        commit(state, decision, pressedLeft);
        require(state.pressBeganOnPanel, "panel press was not latched");

        const Candidate draggedLeft{
            .valid = true,
            .hitsPanel = false,
            .primaryDown = true,
        };
        decision = choose(state, draggedLeft, right, Hand::Right);
        require(
            controlsPanelInteraction(decision, draggedLeft),
            "drag lost panel ownership outside the edge");
    }

    void testClickGate()
    {
        // Stick/back intent can transfer a hovering Config cursor, but never a drag.
        {
            using namespace rpsui::pointer_hand_selection;
            State pointer{ .active = Hand::Right };
            Candidate left{ .valid = true, .hitsPanel = true, .navigationIntent = true };
            Candidate right{ .valid = true, .hitsPanel = true };
            require(choose(pointer, left, right, Hand::Right).hand == Hand::Left, "left stick could not take the pointed Config panel");
            left.hitsPanel = false;
            require(choose(pointer, left, right, Hand::Right).hand == Hand::Right, "off-panel stick stole the cursor");
            left.hitsPanel = true;
            pointer.submittedPrimaryDown = true;
            pointer.pressBeganOnPanel = true;
            require(choose(pointer, left, right, Hand::Right).hand == Hand::Right, "stick stole a held slider drag");
            pointer.submittedPrimaryDown = false;
            left.navigationIntent = false;
            require(choose(pointer, left, right, Hand::Right).hand == Hand::Right, "non-config hover changed ownership");
            pointer.active = Hand::Left;
            right.navigationIntent = true;
            require(choose(pointer, left, right, Hand::Left).hand == Hand::Right, "right stick could not take the pointed Config panel");
        }
        using namespace rpsui::pointer_click_gate;
        State state{};
        require(!advance(state, 10, true, false, true), "lease activated immediately");
        require(!advance(state, 11, true, false, true), "neutral frame clicked");
        require(advance(state, 12, true, true, true), "mature leased click was rejected");
        require(!advance(state, 13, true, true, false), "rejected lease forwarded input");
    }

    void testIntersection()
    {
        using namespace rpsui::pointer_panel_intersection;
        const Panel panel{
            .center = { 0.0f, 2.0f, 0.0f },
            .right = { 1.0f, 0.0f, 0.0f },
            .up = { 0.0f, 0.0f, 1.0f },
            .front = { 0.0f, -1.0f, 0.0f },
            .width = 2.0f,
            .height = 1.0f,
        };
        Hit hit{};
        require(
            intersect(
                {
                    .origin = { 0.0f, 0.0f, 0.0f },
                    .direction = { 0.0f, 1.0f, 0.0f },
                    .maxDistance = 10.0f,
                },
                panel,
                hit) &&
                hit.inside &&
                std::fabs(hit.u - 0.5f) < 0.001f,
            "center ray missed panel");
    }

    void testResize()
    {
        using namespace rpsui::panel_resize;
        const Constraints constraints{
            .aspectRatio = 1.6f,
            .minimumWidth = 72.0f,
            .maximumWidth = 180.0f,
        };
        const auto drag = begin(Handle::Right, 112.0f, constraints);
        const auto grown = update(drag, 100.0f, 0.0f, constraints);
        require(
            grown.width > 112.0f && grown.width <= 180.0f,
            "right-edge drag did not grow panel");
        require(
            std::fabs(grown.width / grown.height - 1.6f) < 0.001f,
            "resize distorted aspect ratio");
    }

    void testContextualScroll()
    {
        using namespace rpsui::contextual_scroll;
        State state{};
        const auto routed = update(
            state,
            true,
            true,
            { 0.75f, -0.80f });
        require(routed.routesWheel, "owned pointer did not route wheel");
        require(
            routed.wheelX != 0.0f && routed.wheelY != 0.0f,
            "two-axis scroll was lost");
        const auto released = update(state, false, true, {});
        require(!released.routesWheel, "off-panel stick still routed wheel");
    }

    void testStereoPolicy()
    {
        using namespace rpsui::render::EngineStereoSubmissionPolicy;
        require(kSubmitStereoTextureRva == 0x1BABE90, "submit RVA changed");
        require(kFullSubmitCallsiteRva == 0x1D8DB22, "full callsite changed");
        require(kSpecialSubmitCallsiteRva == 0x1D8DC25, "special callsite changed");
        require(kFullSubmitBoundary.size() == 22, "full guard size changed");
    }

    // Back is delivered on the release, so no part of the press reaches the game
    // after the panel closes; a hold on a movable panel moves it and is not Back.
    void testGripGesture()
    {
        using namespace rpsui::grip_gesture;
        State state;
        const auto at = [](bool gated, bool raw, std::uint64_t panel, bool movable, double seconds) {
            return Sample{ .gatedDown = gated, .rawDown = raw, .panel = panel, .panelMovable = movable,
                .seconds = seconds, .holdSeconds = 0.45 };
        };
        require(!advance(state, at(true, true, 7, false, 0.0)).back, "Back on the grip press edge");
        require(!advance(state, at(true, true, 7, false, 0.8)).beginMove, "a fixed panel started moving");
        require(advance(state, at(false, false, 7, false, 0.9)).back == 7, "a released grip tap was not Back");

        reset(state);
        (void)advance(state, at(true, true, 7, false, 0.0));
        (void)advance(state, at(false, true, 0, false, 0.1));
        require(!advance(state, at(false, false, 0, false, 0.2)).back, "a press that left the panel became Back");

        reset(state);
        (void)advance(state, at(true, true, 9, true, 0.0));
        require(!advance(state, at(true, true, 9, true, 0.2)).beginMove, "a move began before the hold time");
        require(advance(state, at(true, true, 9, true, 0.5)).beginMove == 9, "a held grip did not move the panel");
        require(advance(state, at(false, true, 0, true, 0.6)).moving, "a move stopped while the grip was held");
        const auto released = advance(state, at(false, false, 0, true, 0.7));
        require(released.endMove && !released.back, "releasing a moved panel was Back");
    }

    // ROCK's button-layout values, and the letters each hand's face buttons carry.
    void testBindingText()
    {
        using namespace rpsui::binding;
        require(parseControl("trigger") == Control::Trigger && parseControl("GRIP") == Control::Grip,
            "a ROCK control value was not recognized");
        require(parseControl("a") == Control::LowerFace && parseControl("x") == Control::LowerFace &&
            parseControl("b") == Control::UpperFace && parseControl("y") == Control::UpperFace,
            "a face button value mapped to the wrong button");
        require(parseControl("thumbstick") == Control::StickClick && parseControl("pad_center") == Control::PadCenter &&
            parseControl("none") == Control::None && !parseControl("bogus"), "a ROCK control value mapped wrongly");
        require(controlName(Control::LowerFace, Hand::Left) == "X" && controlName(Control::LowerFace, Hand::Right) == "A" &&
            controlName(Control::UpperFace, Hand::Left) == "Y" && controlName(Control::UpperFace, Hand::Right) == "B",
            "a face button carries the other hand's letter");
        const Binding chord{ .input = { Hand::Left, Control::LowerFace }, .gesture = Gesture::DoubleTap,
            .modifier = Input{ Hand::Left, Control::Grip } };
        const auto text = sentence(chord);
        require(text.find("left X") != std::string::npos && text.find("left grip") != std::string::npos,
            "a chord's sentence lost one of its inputs");
    }

    void testPanelMove()
    {
        using namespace rpsui::panel_move;
        rpsui::api::framework::PanelPose pose{};
        pose.center[0] = 0; pose.center[1] = 100; pose.center[2] = 120;
        const Vector origin{ 0, 0, 100 }, ahead{ 0, 1, 0 }, left{ -1, 0, 0 };
        auto grab = begin(pose, origin, ahead, 100);
        const auto still = follow(grab, origin, ahead);
        require(std::abs(still.center[1] - 100) < 1e-3f && std::abs(still.center[2] - 120) < 1e-3f,
            "an unmoved hand moved the panel");
        const auto turned = follow(grab, origin, left);
        require(std::abs(turned.center[0] + 100) < 1e-3f && std::abs(turned.center[1]) < 1e-3f &&
            std::abs(turned.center[2] - 120) < 1e-3f, "the panel left the end of the turned ray");
        require(std::abs(turned.right[0]) < 1e-3f && std::abs(turned.right[1] - 1) < 1e-3f, "the panel did not turn with the hand");
        require(std::abs(turned.up[2] - 1) < 1e-3f, "a carried panel tilted");
        push(grab, 1.0f, 0.05f);
        require(grab.distance > 100, "a forward stick did not push the panel away");
        auto near = begin(pose, origin, ahead, 10);
        push(near, 1.0f, 0.05f);
        require(near.distance > 10 && near.distance < kMinimumDistance, "a near panel jumped into range");
    }
}

    // A Curved panel: the place the renderer draws a layout point at (surfaceAt) is the place a ray from the
    // eyes meets it, with the same u and v, and the sides at radius = distance are as far as the middle.
    void testCurvedIntersection()
    {
        using namespace rpsui::pointer_panel_intersection;
        const Vector eye{ 10, -20, 120 };
        const Panel panel{ .center = { 10, 140, 80 }, .right = { 1, 0, 0 }, .up = { 0, 0, 1 }, .front = { 0, -1, 0 },
            .width = 180, .height = 96, .curveRadius = 160 };
        for (const float u : { 0.02f, 0.3f, 0.5f, 0.81f, 0.99f }) {
            for (const float v : { 0.05f, 0.5f, 0.9f }) {
                Vector point{}, right{};
                surfaceAt(panel, (u - 0.5f) * panel.width, (0.5f - v) * panel.height, point, right);
                const Vector toPoint = subtract(point, eye);
                const float length = std::sqrt(dot(toPoint, toPoint));
                Hit hit;
                require(intersect({ eye, { toPoint.x / length, toPoint.y / length, toPoint.z / length }, 500 }, panel, hit) &&
                    hit.inside && std::fabs(hit.u - u) < 1e-3f && std::fabs(hit.v - v) < 1e-3f &&
                    std::fabs(hit.distance - length) < 1e-2f, "curved panel: ray to a drawn point met it elsewhere");
                const Vector level = subtract(point, addScaled(panel.center, panel.front, panel.curveRadius));
                require(std::fabs(std::hypot(level.x, level.y) - panel.curveRadius) < 1e-2f && std::fabs(dot(right, right) - 1) < 1e-4f,
                    "curved panel: point off its cylinder");
            }
        }
        Hit hit;
        require(intersect({ eye, { 0, 1, 0 }, 500 }, panel, hit) && std::fabs(hit.distance - 160) < 1e-2f,
            "curved panel: middle is not at its distance");
    }

int main()
{
    try {
        using namespace rpsui::input_policy;
        constexpr auto trigger=1ull<<33, grip=1ull<<2, face=1ull<<7;
        require(capturedMask(0, face, grip, trigger, 0, trigger) == face, "partial chord captured an unowned grip");
        require(capturedMask(0, 0, grip, trigger, grip, trigger) == grip, "cross-hand capture lost left grip");
        require(capturedMask(1, 0, grip, trigger, grip, trigger) == trigger, "cross-hand capture lost right trigger");
        require(capturedMask(1, face, 0, trigger | grip, 0, 0) == face, "held capture disappeared on physical release");
        require(capturedMask(2, face, grip, trigger, grip, trigger) == 0, "invalid hand acquired capture");
        require((capturedMask(1, 0, grip, trigger, 0, trigger) |
            capturedMask(1, 0, 0, face, 0, trigger)) == 0, "separate incomplete chords combined into capture");
        require(chordHeld(grip,trigger,grip,trigger),"cross-hand chord did not capture both members");
        require(!chordHeld(grip,0,grip,trigger),"partial cross-hand chord captured input");
        require(chordHeld(0,trigger|grip|face,0,trigger|grip),"same-hand chord rejected additional buttons");
        require(!chordHeld(0,trigger,0,trigger|grip),"trigger alone was reserved by a chord");
        require(!chordHeld(grip,trigger,0,0),"empty capture reserved input");
        require(axesForButtons(trigger|grip)==6,"captured trigger/grip left analog input exposed");
        require(axesForButtons(face)==0,"face-button capture changed an unrelated analog axis");
        require(axesForButtons(1ull<<32)==1,"thumbstick capture missed its analog axis");
        testNativeWandPointer();
        testApiContract();
        testPointerSelection();
        testClickGate();
        testIntersection();
        testCurvedIntersection();
        testResize();
        testContextualScroll();
        testStereoPolicy();
        testGripGesture();
        testPanelMove();
        testBindingText();
        std::cout << "RPS UI Framework policy tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "RPS UI Framework policy failure: "
                  << error.what() << '\n';
        return 1;
    }
}
