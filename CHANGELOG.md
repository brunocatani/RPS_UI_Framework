# Changelog

## Unreleased

Update RPS UI Framework and RobCo PALM together: with RobCo PALM 2.0.2 or older the
wheel keeps working, and its Config opens nothing.

### Added

- **For mod authors: Framework 2.1.** `getOpeningPose` gives a panel the place Mods
  Config FO4 VR opens its menu at, its distance and size, and the `Curved`
  panel flag curves a panel as Mods Config's menu curves. `getPointedPanel` tells a mod
  which of its panels each hand points at, so a press beside its window can close it. Both follow Mods Config's
  `[Panel]` settings. A mod built with the 2.1 header needs this RPS UI Framework; mods
  built with 2.0 keep working.

### Changed

- **Panels open and curve as Mods Config FO4 VR's menu does.** VR Mod Explorer, VR
  Advanced Console and ROCK's setup wizard open as far away and as curved as Mods
  Config's menu, with their text the same size, so going between them no longer jumps.
  They stay upright, just under eye level, so their keyboard stays above the floor.
  Tuning Mods Config's distance, curve and scale moves them too.
- **The pointer matches Mods Config FO4 VR's.** It starts from the same place on the
  hand at the same angle, draws the same ray, and its mark lies on the panel where the
  ray meets it, in place of the ring drawn in the panel. RPS UI reads Mods Config's
  `[Pointer]` settings (`ModsConfigFO4VR.toml`), so tuning one tunes both; without Mods
  Config its defaults apply.

### Removed

- **RPS UI's menu.** Its settings were already in Mods Config FO4 VR. The Spawner is
  now its own mod, **VR Mod Explorer**, and the Console is **VR Advanced Console**. Both
  open from the Quick Launch section of Mods Config FO4 VR's front page, and the console
  copies the shortcut buttons you wrote the first time.
- **For mod authors: the SettingsMenu interface.** A request for it is refused and logged
  with the mod's name. Put your settings on a page of Mods Config FO4 VR.

## 2.0.2

### Added

- **RPS UI Framework's own page in Mods Config FO4 VR.** Theme, Sharpness, Haptic
  Strength and the grip hold that moves a panel are set there. A change shows on the
  panels as you make it; Save keeps it, and Discard or closing the menu puts the saved
  values back. Theme lists the theme files in your `Themes` folder. `RPS_UI.toml`
  still works as before, and without Mods Config FO4 VR nothing changes.
- **For mod authors: NumberOverlay 2.1.** A `label` drawn with the numbers in their
  face and color: beside the second row in the chamber column of the HUD styles,
  after the number in `Plain`. ROCK's ammo counters use it for the caliber. Mods
  built for 2.0 keep working.

### Changed

- **Every mod's settings moved out of RPS UI's menu.** Each mod now has its own page
  in Mods Config FO4 VR, ROCK's with its setup wizard. Update RPS UI Framework
  together with ROCK 1.0.4: 2.0.1 and older still list ROCK pages that no longer work.
- **The menu RobCo PALM's Config opens** keeps the Spawner, the Console and PALM's
  Wheel items and Wheel settings. It opens on PALM's wheel pages and after that on
  the tab you left it on. Its header now reads Config.

### Removed

- **The RPS UI Settings holotape and `RPS_UI_Framework.esp`.** The menu opens from
  RobCo PALM's Config. Your mod manager removes the plugin with this update; a save
  made with it reports it missing once, which is safe to accept.

## 2.0.1

### Changed

- A mod built for another RPS UI Framework version no longer closes the game. RPS UI
  refuses it and names it in `RPS_UI_Framework.log`; the game keeps running without
  that mod's RPS UI features. No error box appears at the main menu.
- `RPS_UI_Framework.esp` is ESL-flagged and no longer takes a load-order slot. Its
  file name and form IDs are unchanged.

### Fixed

- RPS UI hands the controllers back to the game while the dialogue menu or the
  lockpicking menu is open. Before, those two menus were looked up under the wrong
  names, so PALM and RPS UI panels stayed live during conversations and lockpicking.

## 2.0.0

Built for ROCK 1.0.0, RobCo PALM 2.0.0 and PAPER 2.0.0.
Mods built for RPS UI Framework 1.1 must be updated: at the main menu an error
box names each one, and the game closes when the box is closed.

### Added

- **Settings menu.** Play the **RPS UI Settings** holotape in the Pip-Boy (from
  `RPS_UI_Framework.esp`, given whenever a game starts or loads without one) to
  open every RPS mod's settings, the Spawner and the Console, without the wheel.
  RobCo PALM's Config opens the same menu. Each settings page starts with its
  choices, named and explained in one line; numbers are under Fine-tuning, with a
  Default button for values changed from ROCK's defaults. The ROCK Dev page shows
  while ROCK's Developer Settings is on. The Console's shortcut buttons moved to
  `Mods_Config\RPS_UI_Framework\ConsoleCommands.ini`; shortcuts you wrote for
  RobCo PALM are copied there the first time.
- **Settings menu preview** for developers: `RPSUISettingsPreview.exe` shows the
  menu on the desktop from a sandbox of settings files, and `--capture` saves its
  pages as pictures.
- **Themes.** Every mod's panels draw with one theme you choose in
  `Documents\My Games\Fallout4VR\Mods_Config\RPS_UI_Framework\RPS_UI.toml`.
  Themes are files you can copy, edit and share. Built in: Pip-Boy (the
  game's HUD green, the default), New Vegas (amber) and Vault-Tec (blue and
  yellow), with rounded corners and slightly see-through panels; RobCo PALM's
  Config picks one. See `docs/Themes.md`.
- **Sharp panels at any size.** Each panel's resolution follows its size in the
  world and the `Sharpness` setting, with mipmaps, so enlarged panels are no
  longer blurry and small ones no longer shimmer.
- **Movable panels.** On panels that allow it, hold grip on the panel to carry
  it, push or pull it with the stick, and release grip to place it. A short grip
  press is Back.
- **Controller feedback.** Pressing something on a panel ticks the controller;
  the strength is a setting.
- **World drawing** for every mod: grab indicators, ammo counters and
  diagnostic shapes from ROCK, PAPER and SCISSORS now draw through RPS UI.
- **Ammo counter styles:** HUD colour, Fallout HUD stacked and bracketed
  styles, and a cartridge marker beside the number that shows a chambered round.
- **Keyboard text entry** for panels such as PALM's Console tab: while a panel
  holds the keyboard, key presses go to it and not to the game.
- Panels that show guides without taking input, and number overlays, for mods
  that need them.
- **A ring pointer.** Every panel's pointer is a small ring with a centre dot in
  the theme's colour instead of an arrow.

### Fixed

- RPS UI and Mods Config FO4 VR no longer fight over the controllers: while that
  menu is open, the controllers belong to it and RPS UI panels take no input.
- A press that closes a panel (Cancel, Config, grip Back) no longer reaches the
  game after the panel closes.
- Works beside another renderer that hooks the same frame submit (True Scopes
  and others): RPS UI chains behind it instead of replacing it.
- Lower per-frame cost: rendering reads no longer make a kernel call per pointer
  hop on every frame.

### For mod authors

- Provider API **2.0**: nine interfaces (Framework, Cooperation, FocusedPanel,
  Input, NumberOverlay, PassivePanel, Registry, SettingsMenu, WorldDraw) in
  `include/RPS_UI_Framework/`, discovered through `RPSUI_QueryInterfaceV1`, one
  page each in `docs/api/`. The SDK folder is gone.
- RPS UI now owns every panel's Dear ImGui context, renderer, fonts, input and
  frame. A panel registers its layout size and a draw callback; the host passes
  the player's theme and font faces. Consumers must build with the Dear ImGui
  configuration in `ImGuiBuild.h`; another build is refused.
- Up to 256 consumers, 1024 panels and 256 input subscriptions.
