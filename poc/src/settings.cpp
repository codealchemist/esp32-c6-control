#include "settings.h"

#include <Preferences.h>

namespace {
constexpr const char *kNamespace = "settings";
constexpr const char *kDimKey = "dimSec";
constexpr const char *kOffKey = "offSec";
constexpr const char *kVolTargetKey = "volTarget";
constexpr const char *kSwitchSyncKey = "swSyncSec";
constexpr const char *kShortcutKey = "shortcut";
constexpr const char *kAliasKey = "alias";
constexpr const char *kBrightnessKey = "brightness";
constexpr const char *kNavigationKey = "nav";

uint32_t getU(const char *key, uint32_t def) {
  Preferences p;
  p.begin(kNamespace, true);
  const uint32_t v = p.getUInt(key, def);
  p.end();
  return v;
}

void putU(const char *key, uint32_t v) {
  Preferences p;
  p.begin(kNamespace, false);
  p.putUInt(key, v);
  p.end();
}
} // namespace

uint32_t settingsDimAfterSec() { return getU(kDimKey, kDefaultDimAfterSec); }
void settingsSetDimAfterSec(uint32_t seconds) { putU(kDimKey, seconds); }
uint32_t settingsOffAfterSec() { return getU(kOffKey, kDefaultOffAfterSec); }
void settingsSetOffAfterSec(uint32_t seconds) { putU(kOffKey, seconds); }
uint8_t settingsVolumeTarget() { return getU(kVolTargetKey, kVolumeTargetPhone) == kVolumeTargetComputer ? kVolumeTargetComputer : kVolumeTargetPhone; }
void settingsSetVolumeTarget(uint8_t target) { putU(kVolTargetKey, target); }
uint32_t settingsSwitchSyncSec() { return getU(kSwitchSyncKey, kDefaultSwitchSyncSec); }
void settingsSetSwitchSyncSec(uint32_t seconds) { putU(kSwitchSyncKey, seconds); }
String settingsShortcut() {
  Preferences p;
  p.begin(kNamespace, true);
  const String v = p.getString(kShortcutKey, "");
  p.end();
  return v;
}

String settingsStartView() {
  Preferences p;
  p.begin(kNamespace, true);
  const String v = p.isKey("start") ? p.getString("start", "") : String("");
  p.end();
  return v;
}

void settingsSetStartView(const String &v) {
  Preferences p;
  p.begin(kNamespace, false);
  p.putString("start", v);
  p.end();
}

void settingsSetShortcut(const String &nodeId) {
  Preferences p;
  p.begin(kNamespace, false);
  p.putString(kShortcutKey, nodeId);
  p.end();
}

// Read once, then kept in memory: the home header asks on every redraw.
static String gAlias;
static bool gAliasLoaded = false;

String settingsAlias() {
  if (!gAliasLoaded) {
    Preferences p;
    p.begin(kNamespace, true);
    gAlias = p.isKey(kAliasKey) ? p.getString(kAliasKey, "") : String("");
    p.end();
    gAliasLoaded = true;
  }
  return gAlias;
}

void settingsSetAlias(const String &alias) {
  const String a = alias.substring(0, 60);
  if (a == settingsAlias()) return;
  Preferences p;
  p.begin(kNamespace, false);
  p.putString(kAliasKey, a);
  p.end();
  gAlias = a;
}

uint8_t settingsBrightness() {
  const uint32_t v = getU(kBrightnessKey, 100);
  return v < 5 ? 5 : v > 100 ? 100 : v;
}
void settingsSetBrightness(uint8_t percent) { putU(kBrightnessKey, percent); }
uint8_t brightnessLevel(uint8_t percent) { return (uint8_t)((percent * 255 + 50) / 100); }

uint32_t settingsMessagesSeen() { return getU("msgseen", 0); }
void settingsSetMessagesSeen(uint32_t id) {
  if (id != settingsMessagesSeen()) putU("msgseen", id);
}

// Cached: the menu asks on every redraw.
static int gNav = -1;
uint8_t settingsNavigation() {
  if (gNav < 0) {
    const uint32_t v = getU(kNavigationKey, kNavConfig);
    gNav = v <= kNavList ? (int)v : kNavConfig;
  }
  return (uint8_t)gNav;
}
void settingsSetNavigation(uint8_t nav) {
  putU(kNavigationKey, nav);
  gNav = nav;
}
