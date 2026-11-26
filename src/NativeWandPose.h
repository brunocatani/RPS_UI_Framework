#pragma once

#include <RPS_UI_Framework/Input.h>
#include <cmath>
#include <array>

namespace rpsui::input_policy {
inline bool validPointerAim(float pitchDegrees,float yawDegrees) noexcept {
 return std::isfinite(pitchDegrees) && std::isfinite(yawDegrees) && std::fabs(pitchDegrees)<=180 && std::fabs(yawDegrees)<=90;
}
// NiTransform's contiguous vectors are local axes in world space. FO4VR's
// compose helper (1401A8D60), called by NiAVObject world update (141C23740),
// weights those vectors by local X/Y/Z. VR conversion at 141BAB210 maps
// OpenVR -Z to native +Y; wand update 140C612E0 preserves that basis.
inline std::array<float,3> pointerAimDirection(float pitchDegrees,float yawDegrees) noexcept {
 constexpr float radians=3.14159265358979323846f/180.f;
 const float pitch=pitchDegrees*radians,yaw=yawDegrees*radians;
 return {std::sin(yaw)*std::cos(pitch),std::cos(yaw)*std::cos(pitch),std::sin(pitch)};
}
// A ray in a node's local frame: where it starts and the way it runs.
struct LocalRay {
 std::array<float,3> origin{};
 std::array<float,3> aim{0,1,0};
};
// Mods Config FO4 VR's ray offset (F4VR Common Framework's PointerStyle::rayOffset) on the UI node
// of a wand: position, then pitch, roll and yaw in degrees, given for the right hand and mirrored
// for the left. The ray runs along the offset's local +Y, so its aim is row 1 of
// MatrixUtils::getMatrixFromEulerAngles(pitch, roll, yaw); the left hand's mirror negates the
// position's x and that row's x.
inline LocalRay offsetRay(const float (&position)[3],const float (&rotationDegrees)[3],bool rightHand) noexcept {
 constexpr float radians=3.14159265358979323846f/180.f;
 const float sx=std::sin(rotationDegrees[0]*radians),cx=std::cos(rotationDegrees[0]*radians);
 const float sy=std::sin(rotationDegrees[1]*radians),cy=std::cos(rotationDegrees[1]*radians);
 const float sz=std::sin(rotationDegrees[2]*radians),cz=std::cos(rotationDegrees[2]*radians);
 LocalRay ray{{position[0],position[1],position[2]},{sx*sy*cz+sz*cx,cx*cz-sx*sy*sz,-sx*cy}};
 if(!rightHand){ray.origin[0]=-ray.origin[0];ray.aim[0]=-ray.aim[0];}
 return ray;
}
template<class Transform>
bool nativeWandPose(const Transform& transform, api::input::HandInput& hand,const std::array<float,3>& aim={0,1,0},
 const std::array<float,3>& origin={}) noexcept {
 if(!std::isfinite(transform.scale) || transform.scale<=0 || transform.scale>100)return false;
 for(unsigned axis=0;axis<3;++axis) {
  hand.position[axis]=transform.translate[axis]+transform.scale*
   (transform.rotate[0][axis]*origin[0]+transform.rotate[1][axis]*origin[1]+transform.rotate[2][axis]*origin[2]);
  hand.forward[axis]=transform.rotate[0][axis]*aim[0]+transform.rotate[1][axis]*aim[1]+transform.rotate[2][axis]*aim[2];
  if(!std::isfinite(hand.position[axis]) || std::fabs(hand.position[axis])>1.e8f || !std::isfinite(hand.forward[axis]))return false;
 }
 const float length=std::hypot(hand.forward[0],hand.forward[1],hand.forward[2]);
 if(length<.01f || length>100)return false;
 for(float& component:hand.forward)component/=length;
 return true;
}
}
