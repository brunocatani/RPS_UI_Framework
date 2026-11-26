#pragma once
#include <RPS_UI_Framework/Input.h>

namespace rpsui::input {
// The published Input interface's table.
const api::input::Api& table() noexcept;
bool start() noexcept;
bool installed() noexcept;
void sessionReady(bool ready) noexcept;
bool rawButton(unsigned hand,unsigned button) noexcept;
// The panel host uses capture slot zero, independent of consumer registrations.
bool captureHost(unsigned hand,bool active,bool configNavigation,bool captureStick = true) noexcept;
void beginHostFrame() noexcept;
void endHostFrame() noexcept;
// Game thread, after this frame's input: the headset's world position, read with the hands;
// false while the hands are not read.
bool headPosition(float (&out)[3]) noexcept;
// The same, with the headset's forward laid level (unit length, z 0).
bool headPose(float (&position)[3],float (&forward)[3]) noexcept;
}
