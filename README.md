# RPS UI Framework

Shared world-space UI and VR controller interaction for Fallout 4 VR mods.

RPS UI Framework powers RobCo PALM and the world panels of other RPS mods. Install
it when a mod lists it as a requirement.

It works alongside [Mods Config FO4 VR](https://github.com/ArthurHub/F4VR-Mods-Config):
while that menu is open, the controllers belong to it and RPS UI panels take no
input until it closes.

## Settings menu

RPS UI Framework no longer has a menu of its own. Every mod's settings are on that
mod's own page in Mods Config FO4 VR. What else the menu had is now two mods, opened
from the Quick Launch section of Mods Config FO4 VR's front page:

- **VR Mod Explorer** was the Spawner.
- **VR Advanced Console** was the Console. It copies your `ConsoleCommands.ini` from
  `Mods_Config\RPS_UI_Framework` the first time.

## Settings and themes

RPS UI Framework's page in Mods Config FO4 VR sets the theme every mod's panels draw
with, the panels' sharpness, how strongly the controller ticks when you press something
on a panel, and how long to hold grip on a panel before it moves with your hand. A
change shows on the panels as you make it; Save keeps it. The page edits
`Documents\My Games\Fallout4VR\Mods_Config\RPS_UI_Framework\RPS_UI.toml`, which you can
also edit by hand. Themes are files you can copy, edit and share; see
[Themes](docs/Themes.md).

Every panel is pointed at as Mods Config FO4 VR's menu is: the same ray from the hand,
its look and its mark on the panel. RPS UI reads them from Mods Config's own settings
(`[Pointer]` in `ModsConfigFO4VR.toml`), so tuning Mods Config's pointer moves both.
Without Mods Config the pointer keeps Mods Config's defaults.

Panels that open in front of you (VR Mod Explorer, VR Advanced Console, ROCK's setup
wizard) open as far away and as curved as Mods Config's menu, with their text the same
size, from Mods Config's `[Panel]` settings, and stay upright just under eye level so
their keyboard stays above the floor. Tuning those moves both.

On panels that allow it, hold grip on the panel to carry it, push or pull it with the
stick, and release grip to place it. A short grip press is Back.

## For developers

The public UI API headers are in this repository's [include/](include/RPS_UI_Framework/),
with one page per interface in [docs/api/](docs/api/Overview.md). Add `include/`
to your include path through a CMake cache variable such as `RPSUI_INCLUDE_DIR`;
never copy the headers into your project. A mod built against RPS UI Framework 1.1
is updated with [Migration](docs/api/Migration.md). Read the
[DevArtificial documentation](https://devartificial.pro/docs/apis/ui)
for setup and integration guides.

## Credits

- **[L.H. Adonis](https://www.patreon.com/theartofdev)** for [Mods Config FO4 VR](https://www.nexusmods.com/fallout4/mods/110945), where the settings of every RPS mod now live, and for his continued help.
- [CommonLibF4VR](https://github.com/ArthurHub/CommonLibF4VR) and its contributors.
- [Arthur](https://github.com/ArthurHub) for [F4VR-CommonFramework](https://github.com/ArthurHub/F4VR-CommonFramework).

## License

GNU General Public License version 3 or later (`GPL-3.0-or-later`).
See [COPYRIGHT](COPYRIGHT) and [LICENSE](LICENSE).
Required dependency notices are in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).

## Developer services

The host publishes eight interfaces at major 2, discovered through `RPSUI_QueryInterfaceV1`; see [docs/api/](docs/api/Overview.md). Native controller input requires neither ROCK nor a skeleton provider. Consumers retain callback data until the appropriate safe unregister or input unsubscribe handshake succeeds.
