#pragma once

#include <Arduino.h>

// On-device user settings (NVS, survive reboots and config pushes). These
// are the panel's own preferences, set from its Settings menu — not part of
// the pushed menu config.

constexpr uint32_t kDefaultDimAfterSec = 30;
constexpr uint32_t kDefaultOffAfterSec = 300;

// Seconds of inactivity before the backlight dims; 0 = never.
uint32_t settingsDimAfterSec();
void settingsSetDimAfterSec(uint32_t seconds);

// Seconds of inactivity before the screen turns off; 0 = never.
uint32_t settingsOffAfterSec();
void settingsSetOffAfterSec(uint32_t seconds);

// Volume page target.
constexpr uint8_t kVolumeTargetPhone = 0;
constexpr uint8_t kVolumeTargetComputer = 1;
uint8_t settingsVolumeTarget();
void settingsSetVolumeTarget(uint8_t target);

// Switch tiles re-read their real state (e.g. the lights behind them) at boot
// and on screen wake, at most once per this many seconds; 0 = boot only.
constexpr uint32_t kDefaultSwitchSyncSec = 600;
uint32_t settingsSwitchSyncSec();
void settingsSetSwitchSyncSec(uint32_t seconds);

// Shortcut button: id of the menu node it runs ("" = none).
String settingsShortcut();
void settingsSetShortcut(const String &nodeId);

// Start view (Settings > Start view): the menu item opened at boot outside
// dashboard mode. kStartConfig = the config's "startView"; kStartMenu = the
// menu; otherwise a node id.
constexpr const char *kStartConfig = "";
constexpr const char *kStartMenu = "-";
String settingsStartView();
void settingsSetStartView(const String &v);

// The panel's alias: its name in the web console, sent by the Core
// ({ "action": "alias", "value": "..." }). "" = none. Shown in the home
// header so panels are easy to tell apart.
String settingsAlias();
void settingsSetAlias(const String &alias);

// Screen brightness when awake, 5-100 % (set from the console).
uint8_t settingsBrightness();
void settingsSetBrightness(uint8_t percent);
// The backlight level (0-255) for a brightness percentage.
uint8_t brightnessLevel(uint8_t percent);

// Messages inbox: the newest message id this panel has opened (unread = the
// Core's newest id past it).
uint32_t settingsMessagesSeen();
void settingsSetMessagesSeen(uint32_t id);

// Menu navigation on this panel: as the config says ("navigation") until it's
// picked in Settings > Navigation, then always tiles or always a list.
constexpr uint8_t kNavConfig = 0;
constexpr uint8_t kNavTiles = 1;
constexpr uint8_t kNavList = 2;
uint8_t settingsNavigation();
void settingsSetNavigation(uint8_t nav);
