#include "PCH.h"
#include "InputService.h"
#include "InputCapturePolicy.h"
#include "NativeWandPose.h"
#include "FrameworkRuntime.h"
#include "Haptics.h"
#include "PanelCooperation.h"
#include "KeyboardCapture.h"
#include "ModsConfigMenu.h"
#include "Logger.h"
#include "UiSettings.h"
#include "vrcf/VRControllersManager.h"
#include <bit>

namespace rpsui::input {
namespace {
// Touch-style controllers report Axis2 alongside the grip button; the game reads both.
constexpr std::uint64_t trigger=1ull<<33,grip=(1ull<<2)|(1ull<<34),accept=1ull<<7;
constexpr unsigned maxClients=static_cast<unsigned>(kInputSubscriberCapacity);
struct Client {
 std::uint64_t token{};api::input::Callback callback{};void* context{};
 std::shared_ptr<PanelCallbackGate> gate;
 bool closing{};std::uint64_t renewed{};
};
struct PollCapture {
 std::atomic_uint64_t buttons[2]{},chord[2]{};
 std::atomic_uint32_t stickAxes[2]{}; // api::input::StickAxis bits
};
struct State {
 std::mutex mutex;std::array<Client,maxClients> clients;
 std::uint64_t nextToken{1};
 std::array<PollCapture,maxClients+1> masks;
 // Published by existing capture writers, read by arbitrary OpenVR poll threads.
 // Empty slots never incur per-slot atomic loads in capturedButtons.
 std::array<std::atomic_uint64_t,(maxClients+1+63)/64> activeMasks{};
 std::vector<unsigned> liveClients; // Protected by mutex; slots stay stable.
 std::vector<Client> callbacks; // Reused exclusively by the existing game tick.
 api::input::Frame frame;
 std::array<std::array<float,3>,2> aim{{{0,1,0},{0,1,0}}};
 // Set by setPointerAim: the consumer's aim on the wand node replaces Mods Config's ray. Protected by mutex.
 bool consumerAim{};
 float head[3]{};float headForward[3]{};bool headValid{}; // Game tick only; headForward is level and unit length.
 std::uint64_t keyboardOwner{},keyboardRenewed{}; // Protected by mutex.
 std::atomic_bool installed{},session{},allowPollCapture{};
 std::atomic_uint32_t devices[2]{vr::k_unTrackedDeviceIndexInvalid,vr::k_unTrackedDeviceIndexInvalid};
 std::atomic_uint64_t raw[2]{};
 // Buttons withheld when input yielded to Mods Config's menu, until each is released.
 // Written by the game tick, read by arbitrary OpenVR poll threads.
 std::atomic_uint64_t yieldDrain[2]{};
 bool yielding{}; // Game tick only.
 bool hostCapture[2]{},hostConfig[2]{},hostStick[2]{};
 bool hostFrame{}; // Serialized by FrameworkRuntime's control mutex.
 unsigned failureStage{};
 unsigned handStage[2]{};
 State(){liveClients.reserve(maxClients);callbacks.reserve(maxClients);}
};
State& state(){static State s;return s;}
thread_local bool selfRead=false;
using Poll=bool(*)(vr::IVRSystem*,vr::TrackedDeviceIndex_t,vr::VRControllerState_t*,std::uint32_t);
using PollPose=bool(*)(vr::IVRSystem*,vr::ETrackingUniverseOrigin,vr::TrackedDeviceIndex_t,vr::VRControllerState_t*,std::uint32_t,vr::TrackedDevicePose_t*);
Poll originalPoll{};PollPose originalPollPose{};
using GameTick=void(*)(std::uint64_t);
GameTick originalTick{};

bool copyMemory(const void* source,void* target,std::size_t bytes) noexcept {
 const auto address=reinterpret_cast<std::uintptr_t>(source);
 if(address<0x10000 || address>0x00007fffffffffff || bytes>0x00007fffffffffff-address)return false;
 __try{std::memcpy(target,source,bytes);return true;}
 __except(EXCEPTION_EXECUTE_HANDLER){return false;}
}
template<class T>bool read(std::uintptr_t source,T& target) noexcept {return copyMemory(reinterpret_cast<void*>(source),&target,sizeof(target));}
bool prefix(std::uintptr_t rva,std::initializer_list<unsigned char> expected) {
 std::array<unsigned char,32> bytes{};
 if(expected.size()>bytes.size() || !copyMemory(reinterpret_cast<void*>(REL::Offset(rva).address()),bytes.data(),expected.size())) {
  log::error("UI input native guard unreadable at RVA {:#x} ({} bytes)",rva,expected.size());return false;
 }
 for(std::size_t i=0;i<expected.size();++i)if(bytes[i]!=expected.begin()[i]) {
  log::error("UI input native guard mismatch at RVA {:#x}+{:#x}: expected {:02x}, actual {:02x}",rva,i,expected.begin()[i],bytes[i]);return false;
 }
 return true;
}
bool RPSUI_CALL rawInputReadActive() noexcept {return selfRead;}
std::uint64_t RPSUI_CALL capturedButtons(unsigned side,std::uint64_t leftPressed,std::uint64_t rightPressed) noexcept {
 auto& s=state();if(side>=2)return 0;
 std::uint64_t mask=s.yieldDrain[side].load(std::memory_order_acquire);
 if(!s.allowPollCapture.load())return mask;
 for(unsigned word=0;word<s.activeMasks.size();++word) {
  auto bits=s.activeMasks[word].load(std::memory_order_acquire);
  while(bits) {
   const auto slot=word*64+std::countr_zero(bits);bits&=bits-1;
   const auto& entry=s.masks[slot];
   mask|=input_policy::capturedMask(side,entry.buttons[side].load(),entry.chord[0].load(),entry.chord[1].load(),leftPressed,rightPressed);
  }
 }
 return mask;
}
// Withheld stick axes of one hand across every active capture; poll threads.
std::uint32_t capturedStickAxes(unsigned side) noexcept {
 auto& s=state();if(side>=2 || !s.allowPollCapture.load())return 0;
 std::uint32_t axes{};
 for(unsigned word=0;word<s.activeMasks.size();++word) {
  auto bits=s.activeMasks[word].load(std::memory_order_acquire);
  while(bits){const auto slot=word*64+std::countr_zero(bits);bits&=bits-1;axes|=s.masks[slot].stickAxes[side].load(std::memory_order_relaxed);}
 }
 return axes;
}
void filter(vr::TrackedDeviceIndex_t device,vr::VRControllerState_t* sample) noexcept {
 auto& s=state();int side=-1;
 for(int i=0;i<2;++i)if(device==s.devices[i].load()){side=i;break;}
 if(side<0 || !sample)return;
 s.raw[side]=sample->ulButtonPressed;
 if(selfRead)return;
 const auto mask=capturedButtons(side,s.raw[0].load(),s.raw[1].load());
 sample->ulButtonPressed&=~mask;sample->ulButtonTouched&=~mask;
 const auto axes=input_policy::axesForButtons(mask);
 for(unsigned axis=0;axis<vr::k_unControllerStateAxisCount;++axis)
  if(axes&(1u<<axis))sample->rAxis[axis]={};
 // One thumbstick axis alone, so the other keeps reaching the game (turning while a
 // panel scrolls with the vertical axis).
 const auto stick=capturedStickAxes(side);
 if(stick&static_cast<std::uint32_t>(api::input::StickAxis::Horizontal))sample->rAxis[0].x=0;
 if(stick&static_cast<std::uint32_t>(api::input::StickAxis::Vertical))sample->rAxis[0].y=0;
}
bool poll(vr::IVRSystem* system,vr::TrackedDeviceIndex_t device,vr::VRControllerState_t* sample,std::uint32_t size) {
 const bool result=originalPoll(system,device,sample,size);if(result && size>=sizeof(*sample))filter(device,sample);return result;
}
bool pollPose(vr::IVRSystem* system,vr::ETrackingUniverseOrigin origin,vr::TrackedDeviceIndex_t device,vr::VRControllerState_t* sample,std::uint32_t size,vr::TrackedDevicePose_t* pose) {
 const bool result=originalPollPose(system,origin,device,sample,size,pose);if(result && size>=sizeof(*sample))filter(device,sample);return result;
}
bool installPolling() {
 if(originalPoll)return true;
 auto* system=vr::VRSystem();if(!system)return false;
 // The live IVRSystem_019 layout is defined by the bundled OpenVR header.
 auto** table=*reinterpret_cast<void***>(system);DWORD protection{};
 if(!VirtualProtect(table+34,2*sizeof(void*),PAGE_EXECUTE_READWRITE,&protection))return false;
 originalPoll=reinterpret_cast<Poll>(table[34]);originalPollPose=reinterpret_cast<PollPose>(table[35]);
 table[34]=reinterpret_cast<void*>(&poll);table[35]=reinterpret_cast<void*>(&pollPose);
 DWORD ignored{};const bool restored=VirtualProtect(table+34,2*sizeof(void*),protection,&ignored)!=0;
 if(!restored)log::error("Input hook protection restoration failed: {}",GetLastError());
 return true;
}
bool blockedMenu() {
 auto* ui=RE::UI::GetSingleton();if(!ui)return true;
 static const std::array<RE::BSFixedString,13> names{"MainMenu","LoadingMenu","PipboyMenu","PauseMenu","Console","FavoritesMenu","ContainerMenu","BarterMenu","Crafting Menu","DialogueMenu","MessageBoxMenu","LockpickingMenu","WorkshopMenu"};
 for(const auto& name:names)if(ui->GetMenuOpen(name))return true;
 return false;
}
// VRPlayerNodes at PlayerCharacter+0x6E0 (CommonLibF4VR, static_assert): PrimaryWandNode 0x6F0,
// PrimaryUIAttachNode 0x700, SecondaryWandNode 0x768, SecondaryUIOffsetNode 0x788, HMDNode 0x7E0.
// Mods Config's pointer starts from the two UI nodes, which face the way the hand aims a weapon.
constexpr std::uintptr_t kPrimaryWand=0x6f0,kPrimaryUi=0x700,kSecondaryWand=0x768,kSecondaryUi=0x788,kHmd=0x7e0;
unsigned nativeHand(std::uintptr_t player,std::uintptr_t offset,api::input::HandInput& hand,const std::array<float,3>& aim,
 const std::array<float,3>& origin={}) {
 std::uintptr_t node{};RE::NiTransform transform{};
 if(!read(player+offset,node) || node<0x10000 || node>0x00007fffffffffff || node%alignof(void*))return 1;
 if(!read(node+offsetof(RE::NiAVObject,world),transform))return 2;
 return input_policy::nativeWandPose(transform,hand,aim,origin)?0:3;
}
// The headset's position and its heading: its forward (local +Y, row 1 of the world rotation) laid level.
bool nativeHead(std::uintptr_t player,float (&out)[3],float (&forward)[3]) {
 std::uintptr_t node{};RE::NiTransform world{};
 if(!read(player+kHmd,node) || node<0x10000 || node>0x00007fffffffffff || node%alignof(void*))return false;
 if(!read(node+offsetof(RE::NiAVObject,world),world))return false;
 const auto& at=world.translate;
 if(!std::isfinite(at.x) || !std::isfinite(at.y) || !std::isfinite(at.z))return false;
 const float x=world.rotate.entry[1].x,y=world.rotate.entry[1].y,length=std::hypot(x,y);
 if(!std::isfinite(length) || length<0.05f)return false;
 out[0]=at.x;out[1]=at.y;out[2]=at.z;forward[0]=x/length;forward[1]=y/length;forward[2]=0.0f;return true;
}
void publishMask(unsigned slot,const api::input::Capture& capture) {
 auto& s=state();for(unsigned hand=0;hand<2;++hand){s.masks[slot].buttons[hand]=capture.buttons[hand];s.masks[slot].chord[hand]=capture.chord[hand];s.masks[slot].stickAxes[hand]=capture.stickAxes[hand]&3u;}
 const auto bit=std::uint64_t{1}<<(slot%64);
 if(capture.buttons[0] || capture.buttons[1] || capture.chord[0] || capture.chord[1] || (capture.stickAxes[0]&3u) || (capture.stickAxes[1]&3u))
  s.activeMasks[slot/64].fetch_or(bit,std::memory_order_release);
 else s.activeMasks[slot/64].fetch_and(~bit,std::memory_order_release);
}
void releaseKeyboardLocked(State& s) noexcept {
 if(s.keyboardOwner){s.keyboardOwner=0;keyboard::setCaptured(false);}
}
// Mods Config's menu takes input while the game still does, so yielding must not hand
// the game the rest of a press RPS UI was withholding: whatever was captured when the
// yield began stays withheld from every reader until that button is released.
void drainYieldedPresses(State& s,bool yielding,const std::array<std::uint64_t,2>& pressed) noexcept {
 for(unsigned side=0;side<2;++side) {
  auto held=s.yieldDrain[side].load(std::memory_order_relaxed);
  if(yielding && !s.yielding)held|=capturedButtons(side,pressed[0],pressed[1]);
  s.yieldDrain[side].store(held&pressed[side],std::memory_order_release);
 }
 s.yielding=yielding;
}
void clearYieldDrain(State& s) noexcept {
 for(auto& held:s.yieldDrain)held.store(0,std::memory_order_release);
 s.yielding=false;
}
void update() {
 auto& s=state();++s.frame.sequence;s.frame.seconds=std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
 s.frame.ready=false;s.frame.hands[0]={};s.frame.hands[1]={};s.headValid=false;
 unsigned stage=0;
 if(!s.session.load())stage=1;
 else if(blockedMenu())stage=2;
 else {
  std::array<std::array<float,3>,2> aim;bool consumerAim{};
  {std::scoped_lock lock(s.mutex);aim=s.aim;consumerAim=s.consumerAim;}
  const auto settings=settings::current();
  auto* system=vr::VRSystem();const auto player=reinterpret_cast<std::uintptr_t>(RE::PlayerCharacter::GetSingleton());
  std::uint8_t leftHanded{};
  if(!system || !installPolling())stage=3;
  else if(!player || !read(REL::Offset(0x37d5e48).address(),leftHanded) || leftHanded>1)stage=4;
  else {
   s.frame.leftHanded=leftHanded!=0;
   for(unsigned side=0;side<2;++side) {
    auto& hand=s.frame.hands[side];const bool primary=(side==0)==(s.frame.leftHanded!=0);
    const auto device=system->GetTrackedDeviceIndexForControllerRole(side?vr::TrackedControllerRole_RightHand:vr::TrackedControllerRole_LeftHand);s.devices[side]=device;
    vr::VRControllerState_t raw{};
    selfRead=true;const bool valid=device!=vr::k_unTrackedDeviceIndexInvalid && system->GetControllerState(device,&raw,sizeof(raw));selfRead=false;
    unsigned poseStage=4;
    if(valid && consumerAim)poseStage=nativeHand(player,primary?kPrimaryWand:kSecondaryWand,hand,aim[side]);
    else if(valid) {
     const auto ray=input_policy::offsetRay(settings->pointer.rayPosition,settings->pointer.rayRotation,side==1);
     poseStage=nativeHand(player,primary?kPrimaryUi:kSecondaryUi,hand,ray.aim,ray.origin);
    }
    hand.valid=poseStage==0;hand.pressed=raw.ulButtonPressed;hand.stick[0]=raw.rAxis[0].x;hand.stick[1]=raw.rAxis[0].y;
    if(s.handStage[side]!=poseStage){s.handStage[side]=poseStage;log::info("UI native wand hand={} stage={} (0=ready, 1=node, 2=world read, 3=transform, 4=tracking)",side,poseStage);}
   }
   s.headValid=nativeHead(player,s.head,s.headForward);
   s.frame.ready=s.frame.hands[0].valid || s.frame.hands[1].valid;
   if(!s.frame.ready)stage=5;
   else if(mods_config_menu::isOpen())stage=6;
  }
 }
 if(stage!=s.failureStage){s.failureStage=stage;log::info("UI input availability stage={} (0=ready, 1=session, 2=menu, 3=OpenVR, 4=player, 5=wand, 6=Mods Config menu)",stage);}
 // UI pulses go out only while the UI has the controllers; one asked for meanwhile is dropped.
 for(unsigned side=0;side<2;++side) {
  const auto length=haptics::take(side);
  const auto device=s.devices[side].load();
  if(length && stage==0 && device!=vr::k_unTrackedDeviceIndexInvalid)
   if(auto* system=vr::VRSystem())system->TriggerHapticPulse(device,0,static_cast<unsigned short>(length));
 }
 const bool yielding=stage==6;
 drainYieldedPresses(s,yielding,{s.frame.hands[0].pressed,s.frame.hands[1].pressed});
 if(yielding){s.frame.ready=false;s.frame.hands[0]={};s.frame.hands[1]={};}
 s.allowPollCapture=s.frame.ready;
 FrameworkRuntime::get().handleInputFrame(s.frame);
 s.callbacks.clear();
 {std::scoped_lock lock(s.mutex);for(const auto i:s.liveClients)s.callbacks.push_back(s.clients[i]);}
 for(const auto& client:s.callbacks){PanelCallbackScope scope(client.gate);if(scope)client.callback(&s.frame,client.context);}
 s.callbacks.clear();
 {std::scoped_lock lock(s.mutex);for(const auto i:s.liveClients)if(!s.frame.ready || s.frame.sequence-s.clients[i].renewed>3)publishMask(i+1,{});
  if(!s.frame.ready || s.frame.sequence-s.keyboardRenewed>3)releaseKeyboardLocked(s);}
}
void safeUpdate() noexcept {
 try{update();}catch(...){auto& s=state();s.callbacks.clear();s.allowPollCapture=false;s.frame.ready=false;for(unsigned i=0;i<=maxClients;++i)publishMask(i,{});clearYieldDrain(s);{std::scoped_lock lock(s.mutex);releaseKeyboardLocked(s);}static bool logged=false;if(!logged){logged=true;log::error("UI input frame failed; capture released");}}
}
void tick(std::uint64_t argument) {
 originalTick(argument);
 safeUpdate();
}
std::uint64_t RPSUI_CALL subscribe(api::input::Callback callback,void* context) noexcept {
 try{if(!callback)return 0;auto& s=state();std::scoped_lock lock(s.mutex);
  for(unsigned i=0;i<maxClients;++i){auto& client=s.clients[i];if(!client.token && s.nextToken!=UINT64_MAX){Client value;value.gate=std::make_shared<PanelCallbackGate>();value.token=s.nextToken++;value.callback=callback;value.context=context;client=std::move(value);s.liveClients.insert(std::lower_bound(s.liveClients.begin(),s.liveClients.end(),i),i);return client.token;}}
 }catch(...){log::error("UI input subscription failed");}return 0;
}
bool RPSUI_CALL unsubscribe(std::uint64_t token) noexcept {
 auto& s=state();std::scoped_lock lock(s.mutex);
 for(unsigned i=0;i<maxClients;++i)if(s.clients[i].token==token && token){s.clients[i].closing=true;publishMask(i+1,{});if(s.keyboardOwner==token)releaseKeyboardLocked(s);if(!s.clients[i].gate->close())return false;s.clients[i]={};std::erase(s.liveClients,i);return true;}return false;
}
bool RPSUI_CALL setPointerAim(const api::input::PointerAim* value) noexcept {
 if(!value || value->size!=sizeof(*value) || value->version!=api::kRecordVersion)return false;
 std::array<std::array<float,3>,2> aim;
 for(unsigned side=0;side<2;++side) {
  const float pitch=value->pitchDegrees[side],yaw=value->yawDegrees[side];
  if(!input_policy::validPointerAim(pitch,yaw))return false;
  aim[side]=input_policy::pointerAimDirection(pitch,yaw);
 }
 auto& s=state();std::scoped_lock lock(s.mutex);s.aim=aim;s.consumerAim=true;
 log::info("UI pointer aim degrees: left pitch={} yaw={}, right pitch={} yaw={}",value->pitchDegrees[0],value->yawDegrees[0],value->pitchDegrees[1],value->yawDegrees[1]);
 return true;
}
bool RPSUI_CALL capture(std::uint64_t token,const api::input::Capture* supplied) noexcept {
 if(!supplied || (supplied->size!=sizeof(*supplied) && supplied->size!=api::input::kCaptureSizeWithoutAxes) ||
    supplied->version!=api::kRecordVersion)return false;
 // A request of the earlier size has no stickAxes; read only what the caller wrote.
 api::input::Capture copy{};std::memcpy(&copy,supplied,supplied->size);
 const auto* request=&copy;
 if((request->stickAxes[0]|request->stickAxes[1])&~3u)return false;
 constexpr auto allowed=(1ull<<1)|(1ull<<2)|(1ull<<7)|(1ull<<32)|(1ull<<33);
 for(unsigned hand=0;hand<2;++hand)if((request->buttons[hand]|request->chord[hand])&~allowed)return false;
 auto& s=state();std::scoped_lock lock(s.mutex);
 for(unsigned i=0;i<maxClients;++i)if(s.clients[i].token==token && token){if(s.clients[i].closing)return false;s.clients[i].renewed=s.frame.sequence;publishMask(i+1,*request);return true;}return false;
}
bool RPSUI_CALL captureKeyboard(std::uint64_t token,api::input::KeyboardRead* read) noexcept {
 if(!read || read->size!=sizeof(*read) || read->version!=api::kRecordVersion)return false;
 read->count=0;read->focused=0;
 auto& s=state();std::scoped_lock lock(s.mutex);
 if(!token || !s.frame.ready || !keyboard::available())return false;
 const auto client=std::find_if(s.clients.begin(),s.clients.end(),[token](const Client& value){return value.token==token;});
 if(client==s.clients.end() || client->closing || (s.keyboardOwner && s.keyboardOwner!=token))return false;
 if(!s.keyboardOwner){s.keyboardOwner=token;keyboard::setCaptured(true);}
 s.keyboardRenewed=s.frame.sequence;
 read->count=keyboard::drain(read->events);
 read->focused=keyboard::focused()?1:0;
 return true;
}
}
bool start() noexcept {
 try {
  auto& s=state();if(s.installed)return true;
  // Live context remains fixed even when another mod has chained the CALL.
  // Caller 140D83DE0 and callee 140D3C820; wand slots and handedness in
  // 140EF90C0 / 140F02150 were checked against raw FO4VR disassembly.
  if(!prefix(0xd84063,{0x48,0x8b,0x0d,0xa6,0xe2,0xba,0x04}) || !prefix(0xd8405e,{0xe8}) ||
     !prefix(0xef90c0,{0x40,0x53,0x48,0x83,0xec,0x60,0x48,0x83,0xb9,0xf0,0x06,0,0,0}) ||
     !prefix(0xc86c30,{0x40,0x57,0x48,0x83,0xec,0x20,0x48,0x83,0x79,0x38,0})) {log::error("Independent UI input native boundary rejected");return false;}
  std::int32_t relative{};
  if(!read(REL::Offset(0xd8405f).address(),relative))return false;
  const auto target=REL::Offset(0xd84063).address()+relative;MEMORY_BASIC_INFORMATION memory{};
  if(!VirtualQuery(reinterpret_cast<void*>(target),&memory,sizeof(memory)) || memory.State!=MEM_COMMIT ||
     (memory.Protect&(PAGE_GUARD|PAGE_NOACCESS)) || !(memory.Protect&(PAGE_EXECUTE|PAGE_EXECUTE_READ|PAGE_EXECUTE_READWRITE|PAGE_EXECUTE_WRITECOPY)))return false;
  originalTick=reinterpret_cast<GameTick>(F4SE::GetTrampoline().write_call<5>(REL::Offset(0xd8405e).address(),&tick));
  s.installed=originalTick!=nullptr;log::info("Independent UI input installed: native controller tracking, OpenVR buttons and UI capture");return s.installed;
 }catch(...){log::error("Independent UI input installation failed");return false;}
}
bool installed() noexcept{return state().installed.load();}
bool headPosition(float (&out)[3]) noexcept {
 const auto& s=state();if(!s.headValid)return false;
 out[0]=s.head[0];out[1]=s.head[1];out[2]=s.head[2];return true;
}
bool headPose(float (&position)[3],float (&forward)[3]) noexcept {
 const auto& s=state();if(!s.headValid)return false;
 std::copy_n(s.head,3,position);std::copy_n(s.headForward,3,forward);return true;
}
void sessionReady(bool ready) noexcept{
 auto& s=state();s.session=ready;if(ready)return;
 s.allowPollCapture=false;clearYieldDrain(s);std::scoped_lock lock(s.mutex);releaseKeyboardLocked(s);
}
bool rawButton(unsigned hand,unsigned button) noexcept{return hand<2 && button<64 && (state().frame.hands[hand].pressed&(1ull<<button));}
void publishHostCapture() noexcept {
 auto& s=state();api::input::Capture request;
 for(unsigned side=0;side<2;++side)if(s.hostCapture[side])
  request.buttons[side]=trigger|accept|(s.hostStick[side]?(1ull<<32):0)|(s.hostConfig[side]?grip:0);
 publishMask(0,request);
}
void beginHostFrame() noexcept {state().hostFrame=true;}
void endHostFrame() noexcept {state().hostFrame=false;publishHostCapture();}
bool captureHost(unsigned hand,bool active,bool configNavigation,bool captureStick) noexcept {
 auto& s=state();if(hand>=2)return false;s.hostCapture[hand]=active;s.hostConfig[hand]=configNavigation;s.hostStick[hand]=captureStick;
 // The pointing stick scrolls the panel; its analog axis must not also move
 // the player. Raw UI sampling remains unfiltered.
 if(!s.hostFrame)publishHostCapture();return true;
}
const api::input::Api& table() noexcept {
 static const api::input::Api api{.subscribe=&subscribe,.unsubscribe=&unsubscribe,.capture=&capture,.rawInputReadActive=&rawInputReadActive,.capturedButtons=&capturedButtons,.setPointerAim=&setPointerAim,.captureKeyboard=&captureKeyboard};return api;
}
}
