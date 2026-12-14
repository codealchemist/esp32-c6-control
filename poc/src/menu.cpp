#include "menu.h"

#include <ArduinoJson.h>
#include <Preferences.h>
#include <WiFi.h>

#include <algorithm>
#include <vector>

#include <functional>

#include "app.h"
#include "config_store.h"
#include "input.h"
#include "generated/icon_registry_gen.h"
#include "display.h"
#include "net.h"
#include "phone_hid.h"
#include "settings.h"
#include "pins.h"
#include "provisioning.h"
#include "ui_layout.h"

namespace {

constexpr uint32_t kIdleCancelMs = 5000;    // edits: no input for this long cancels
constexpr uint32_t kResultTimeoutMs = 5000; // §6.3: short client-side result timeout
constexpr uint32_t kToastMs = 1500;

// Waits up to `ms` for any input, pumping everything else. Returns the event,
// or None on timeout.
InputEvent waitAny(uint32_t ms) {
  const uint32_t start = millis();
  while (millis() - start < ms) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::ShortcutPress) inputInject(ev);  // close this, then run it
    if (ev != InputEvent::None) return ev;
    delay(5);
  }
  return InputEvent::None;
}

// A transient message: icon + text, gone after `ms` or on any input.
void toast(const char *name, const String &text, const char *symbol, lv_color_t color,
           uint32_t ms = kToastMs) {
  uiShow(name, text.c_str(), symbol, color);
  waitAny(ms);
}

// A message that waits for OK (one action: button left, text right).
void notice(const char *name, const String &text, const char *symbol, lv_color_t color) {
  uiShow(name, text.c_str(), symbol, color, {{"OK", InputEvent::EncoderPressShort}});
  while (waitAny(60000) == InputEvent::None) {
  }
}

// Two-action confirm for destructive actions. True only on the right-hand
// action; BOOT or 10s idle cancel.
bool confirm(const String &text, const char *yesLabel) {
  uiShow("confirm", text.c_str(), LV_SYMBOL_WARNING, lv_palette_main(LV_PALETTE_AMBER),
         {{"Cancel", InputEvent::ButtonPressShort}, {yesLabel, InputEvent::SecondaryAction}});
  return waitAny(10000) == InputEvent::SecondaryAction;
}

// A menu item's "confirm": ask before running it, however it's run (tile,
// knob or shortcut button). `true` asks "<label>?"; { "text", "yes" } sets the
// question and the confirm button. True when it may run.
bool confirmNode(JsonObjectConst n) {
  JsonVariantConst c = n["confirm"];
  if (c.isNull() || (c.is<bool>() && !c.as<bool>())) return true;
  String text = c["text"] | "";
  if (text.isEmpty()) text = String(n["label"] | "Run it") + "?";
  const bool ok = confirm(text, c["yes"] | "OK");
  if (!ok) Serial.printf("[Menu] %s: cancelled at its confirmation\n", n["id"] | "?");
  return ok;
}

const char *nodeSymbol(JsonObjectConst n) {
  const String type = n["type"] | "";
  if (type == "folder") {
    return String(n["binding"] | "") == "message_inbox" ? LV_SYMBOL_ENVELOPE : LV_SYMBOL_DIRECTORY;
  }
  if (type == "switch") return LV_SYMBOL_POWER;
  if (type == "level") return LV_SYMBOL_SETTINGS;
  if (type == "action") {
    const String a = n["action"] | "";
    if (a == "volume" || a == "phoneVolume") return LV_SYMBOL_VOLUME_MAX;
    if (a == "screenDim") return LV_SYMBOL_EYE_CLOSE;
    if (a == "screenOff") return LV_SYMBOL_POWER;
    if (a == "screenBrightness") return LV_SYMBOL_IMAGE;
    if (a == "navigation") return LV_SYMBOL_LIST;
    if (a == "switchSync") return LV_SYMBOL_REFRESH;
    if (a == "shortcut") return LV_SYMBOL_KEYBOARD;
    if (a == "startView") return LV_SYMBOL_HOME;
    if (a == "weather") return LV_SYMBOL_EYE_OPEN;
    return LV_SYMBOL_SETTINGS;
  }
  return LV_SYMBOL_PLAY;  // task
}

const lv_image_dsc_t *iconImage(const char *id) {
  if (!id || !*id) return nullptr;
  for (size_t i = 0; i < kIconRegistryCount; i++) {
    if (strcmp(kIconRegistry[i].id, id) == 0) return kIconRegistry[i].img;
  }
  return nullptr;
}

String newRequestId() {
  char buf[12];
  snprintf(buf, sizeof(buf), "%08lx", static_cast<unsigned long>(esp_random()));
  return buf;
}

// --- Tasks (§6.3) ---------------------------------------------------------------

// Collects param values: encoderAdjustable ones through their editor, the
// rest at their default. False if the user cancels, or a param type has no
// editor yet — nothing is sent with partial params (§5.2.1).
bool collectParams(JsonObjectConst node, JsonObject out) {
  for (JsonObjectConst p : node["task"]["params"].as<JsonArrayConst>()) {
    const char *key = p["key"] | "";
    const String type = p["type"] | "";
    if (!(p["encoderAdjustable"] | false)) {
      out[key] = p["default"];
      continue;
    }
    if (type == "int") {
      int v = p["default"] | 0;
      if (!uiEditInt(String(node["label"] | "") + ": " + key, v, p["min"] | 0, p["max"] | 100,
                     p["step"] | 1)) {
        Serial.printf("[Menu] %s: edit of '%s' cancelled — nothing sent\n",
                      node["id"].as<const char *>(), key);
        return false;
      }
      out[key] = v;
    } else {
      notice("unsupported", "Param '" + String(key) + "'\ntype '" + type + "'\nnot supported yet",
             LV_SYMBOL_WARNING, lv_palette_main(LV_PALETTE_AMBER));
      return false;
    }
  }
  return true;
}

// Publishes a task invocation (§6.3) — for `task` nodes and for `switch`
// nodes alike: `spec` is the node's task/switch object, `extra` is merged
// over spec.payload (params, or the switch's new state). CoreEvent wire shape
// on the messages topic: `value` is the requestId so every invocation is a
// state *change* for the Core's State Engine (a repeated "Lights On" would
// otherwise be dropped as a heartbeat); the task travels in `metadata`.
bool publishTask(JsonObjectConst node, JsonObjectConst spec, JsonObjectConst extra,
                 String &requestId, bool quiet = false) {
  const char *id = node["id"] | "?";
  requestId = newRequestId();
  JsonDocument ev;
  ev["componentId"] = id;
  ev["eventType"] = "task";
  ev["value"] = requestId;
  JsonObject meta = ev["metadata"].to<JsonObject>();
  meta["taskId"] = spec["payload"]["taskId"] | id;
  meta["expectsResult"] = spec["expectsResult"] | false;
  JsonObject payload = meta["payload"].to<JsonObject>();
  for (JsonPairConst kv : spec["payload"].as<JsonObjectConst>()) payload[kv.key()] = kv.value();
  for (JsonPairConst kv : extra) payload[kv.key()] = kv.value();
  payload["requestId"] = requestId;

  String json;
  serializeJson(ev, json);
  const bool sent = netMqttPublishEvent(json, spec["qos"] | 1);
  if (!quiet || !sent) Serial.println("[Task] " + String(sent ? "sent " : "NOT sent ") + json);
  return sent;
}


// --- In-tile task runs ------------------------------------------------------------
//
// Every task (a button that fires a remote action, §6.3) runs from its tile:
// no result screen. Adjustable params are asked first in their editor, then
// the grid comes back. A small spinner
// appears at the tile's top-right while the reply is due, then a green check
// or a red cross for a few seconds. Fire-and-forget tasks go straight to the
// check once sent. Details (the Core's message) go to the serial log.

constexpr uint32_t kBadgeShowMs = 3000;

struct TaskBadge {
  enum State { None, Busy, Ok, Error } state = None;
  String id, requestId;
  String scene;        // the task's tuyaScene (lowercase), if any
  uint32_t until = 0;  // Busy: reply deadline; Ok/Error: when to clear
};

void markSceneActive(const String &scene);
TaskBadge gBadges[4];

TaskBadge *badgeFor(const char *id) {
  for (TaskBadge &b : gBadges) {
    if (b.state != TaskBadge::None && b.id == id) return &b;
  }
  return nullptr;
}

TaskBadge &newBadge(const char *id) {
  if (TaskBadge *b = badgeFor(id)) return *b;
  for (TaskBadge &b : gBadges) {
    if (b.state == TaskBadge::None) return b;
  }
  for (TaskBadge &b : gBadges) {  // all taken: reuse one that isn't waiting
    if (b.state != TaskBadge::Busy) return b;
  }
  return gBadges[0];
}

void setBadge(TaskBadge &b, TaskBadge::State st, const char *why) {
  b.state = st;
  b.until = millis() + kBadgeShowMs;
  Serial.printf("[Task] %s: %s%s%s\n", b.id.c_str(), st == TaskBadge::Ok ? "done" : "FAILED",
                why && *why ? " - " : "", why ? why : "");
}


void startTileTask(JsonObjectConst node, JsonObjectConst override = JsonObjectConst()) {
  const char *id = node["id"] | "?";
  if (TaskBadge *b = badgeFor(id); b && b->state == TaskBadge::Busy) {
    Serial.printf("[Task] %s: still waiting for the last reply - ignored\n", id);
    return;
  }
  JsonObjectConst task = node["task"];
  // Adjustable params open their editor first (then back to the grid);
  // the rest travel at their default. Cancelling sends nothing.
  JsonDocument params;
  if (!collectParams(node, params.to<JsonObject>())) return;
  for (JsonPairConst kv : override) params[kv.key()] = kv.value();

  TaskBadge &b = newBadge(id);
  b = {};
  b.id = id;
  // The scene this run leaves active: the override's (e.g. "Turn Off") if it
  // names one, else the task's own.
  b.scene = override["tuyaScene"] | (task["payload"]["tuyaScene"] | "");
  b.scene.trim();
  b.scene.toLowerCase();
  // §6.3: no queue/replay — a stale "lights on" sent on reconnect would be
  // worse than saying it didn't go out.
  if (!netMqttIsConnected()) {
    setBadge(b, TaskBadge::Error, "offline, not sent");
    return;
  }
  String requestId;
  if (!publishTask(node, task, params.as<JsonObjectConst>(), requestId)) {
    setBadge(b, TaskBadge::Error, "not sent");
    return;
  }
  if (task["expectsResult"] | false) {
    b.state = TaskBadge::Busy;
    b.requestId = requestId;
    b.until = millis() + kResultTimeoutMs;
  } else {
    setBadge(b, TaskBadge::Ok, "sent");
  }
}

// Menu loop hook. True when a badge changed and the grid must be redrawn.
bool pollTileTasks() {
  bool changed = false;
  for (TaskBadge &b : gBadges) {
    if (b.state == TaskBadge::Busy) {
      String json;
      if (appTakeTaskResult(b.requestId, json)) {
        JsonDocument r;
        deserializeJson(r, json);
        const bool ok = String(r["result"]["status"] | "ok") == "ok";
        const String msg = r["result"]["message"] | "";
        setBadge(b, ok ? TaskBadge::Ok : TaskBadge::Error, msg.c_str());
        // The scene just ran: light its tile together with the check, not
        // when the Core's next scene_state arrives (it confirms or corrects
        // this a few seconds later, once it has read the lights back).
        if (ok && !b.scene.isEmpty()) markSceneActive(b.scene);
        changed = true;
      } else if ((int32_t)(millis() - b.until) >= 0) {
        setBadge(b, TaskBadge::Error, "no reply within 5s");
        changed = true;
      }
    } else if (b.state != TaskBadge::None && (int32_t)(millis() - b.until) >= 0) {
      b.state = TaskBadge::None;
      changed = true;
    }
  }
  return changed;
}

// The badge itself, at a tile's top-right corner.
void drawBadge(lv_obj_t *cell, const TaskBadge &b) {
  constexpr int32_t kSize = 26;
  if (b.state == TaskBadge::Busy) {
    lv_obj_t *sp = lv_spinner_create(cell);
    lv_spinner_set_anim_params(sp, 900, 240);
    lv_obj_set_size(sp, kSize, kSize);
    lv_obj_set_style_arc_width(sp, 4, LV_PART_MAIN);
    lv_obj_set_style_arc_width(sp, 4, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(sp, lv_color_hex(0x3A3A3A), LV_PART_MAIN);
    lv_obj_set_style_arc_color(sp, lv_palette_main(LV_PALETTE_BLUE), LV_PART_INDICATOR);
    lv_obj_remove_flag(sp, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_align(sp, LV_ALIGN_TOP_RIGHT, -6, 6);
    return;
  }
  const bool ok = b.state == TaskBadge::Ok;
  lv_obj_t *dot = lv_obj_create(cell);
  lv_obj_remove_style_all(dot);
  lv_obj_set_size(dot, kSize, kSize);
  lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(dot, lv_palette_main(ok ? LV_PALETTE_GREEN : LV_PALETTE_RED), 0);
  lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_align(dot, LV_ALIGN_TOP_RIGHT, -6, 6);
  lv_obj_t *mark = lv_label_create(dot);
  lv_label_set_text(mark, ok ? LV_SYMBOL_OK : LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_font(mark, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(mark, lv_color_white(), 0);
  lv_obj_center(mark);
}

// --- Active scenes ---------------------------------------------------------------
//
// The Core tells the panel which Tuya scenes are active (scene_state command,
// lowercase scene names; see core-server-poc menu-tasks/tuya.js for how it
// knows). Tiles whose task payload names one of them as `tuyaScene` get a
// lit background. The panel asks only when a page with scene tiles opens;
// after a scene runs, its success reply lights the tile right away and
// nothing re-checks until the page is opened again.

std::vector<String> gActiveScenes;
bool gActiveScenesChanged = false;

void markSceneActive(const String &scene) {
  gActiveScenes.assign(1, scene);  // scenes set the same lights: one at a time
  gActiveScenesChanged = true;
}

bool sceneActive(JsonObjectConst node) {
  if (String(node["type"] | "") != "task") return false;
  String name = node["task"]["payload"]["tuyaScene"] | "";
  name.trim();
  name.toLowerCase();
  if (name.isEmpty()) return false;
  for (const String &a : gActiveScenes) {
    if (a == name) return true;
  }
  return false;
}

void requestSceneState() {
  JsonDocument node, spec;
  node["id"] = "scene-state";
  spec["payload"]["taskId"] = "scene-state";
  spec["qos"] = 0;
  String requestId;
  publishTask(node.as<JsonObjectConst>(), spec.as<JsonObjectConst>(), JsonObjectConst(), requestId);
}

bool pollSceneState() {
  if (!gActiveScenesChanged) return false;
  gActiveScenesChanged = false;
  return true;
}

// --- Switches (§5.2 `switch`) ------------------------------------------------------
//
// A two-state button: each tap flips it and publishes the new state as a
// task — `payload` + `state: "on"|"off"` + that state's own object (`on` /
// `off` in the config, e.g. a different Tuya scene per state). The state is
// the panel's own (kept in NVS across reboots) and shown right away; with
// expectsResult, a failed or missing reply flips it back.

constexpr uint32_t kSwitchReplyMs = 5000;

String switchKey(const char *id) { return String(id).substring(0, 15); }  // NVS key limit

bool switchState(JsonObjectConst node) {
  Preferences p;
  p.begin("switches", true);
  const bool on = p.getBool(switchKey(node["id"] | "?").c_str(), node["switch"]["default"] | false);
  p.end();
  return on;
}

void setSwitchState(const char *id, bool on) {
  Preferences p;
  p.begin("switches", false);
  p.putBool(switchKey(id).c_str(), on);
  p.end();
}

struct PendingSwitch {
  bool active = false;
  String requestId, id, label;
  bool previous = false;
  uint32_t deadline = 0;
} gPendingSwitch;

// The switch tapped last, and when: a state reading that lands soon after
// is older than the tap (Tuya reports a light's new state some seconds
// late), so it mustn't undo it.
constexpr uint32_t kTapWinsMs = 15000;
String gTappedSwitch;
uint32_t gTappedAt = 0;

// The Spotify "Liked" switch and the player's heart show the same thing: a
// switch whose task is "spotify-like".
constexpr uint32_t kLikedRed = 0xFF1744;    // a liked song's heart
constexpr uint32_t kUnlikedGrey = 0x2E2E2E;  // not liked: dark, so red stands out from afar
bool isLikeSwitch(JsonObjectConst n) {
  return String(n["type"] | "") == "switch" && String(n["switch"]["payload"]["taskId"] | "") == "spotify-like";
}
void playerLikedFromSwitch(bool on);  // Player section, below

void toggleSwitch(JsonObjectConst node) {
  const char *id = node["id"] | "?";
  const String label = node["label"] | id;
  JsonObjectConst spec = node["switch"];
  if (gPendingSwitch.active) {
    Serial.printf("[Switch] %s: still waiting for the last reply — ignored\n", gPendingSwitch.id.c_str());
    return;
  }
  if (!netMqttIsConnected()) {
    // Dimmed while offline; a tap just says so on the tile.
    TaskBadge &b = newBadge(id);
    b = {};
    b.id = id;
    setBadge(b, TaskBadge::Error, "offline, not switched");
    return;
  }
  const bool was = switchState(node);
  const bool on = !was;
  JsonDocument extra;
  extra["state"] = on ? "on" : "off";
  for (JsonPairConst kv : spec[on ? "on" : "off"].as<JsonObjectConst>()) extra[kv.key()] = kv.value();

  String requestId;
  if (!publishTask(node, spec, extra.as<JsonObjectConst>(), requestId)) {
    notice("switch-failed", label + "\nNot sent", LV_SYMBOL_CLOSE, lv_palette_main(LV_PALETTE_RED));
    return;
  }
  setSwitchState(id, on);
  gTappedSwitch = id;
  gTappedAt = millis();
  Serial.printf("[Switch] %s -> %s\n", id, on ? "on" : "off");
  if (isLikeSwitch(node)) playerLikedFromSwitch(on);
  if (spec["expectsResult"] | false) {
    gPendingSwitch = {true, requestId, id, label, was, millis() + kSwitchReplyMs};
  }
}

// Called from the menu loop. True if the screen must be redrawn (a reply
// undid the switch).
bool pollSwitchReply() {
  if (!gPendingSwitch.active) return false;
  PendingSwitch &p = gPendingSwitch;
  String resultJson;
  String message;
  if (appTakeTaskResult(p.requestId, resultJson)) {
    JsonDocument r;
    deserializeJson(r, resultJson);
    const bool ok = String(r["result"]["status"] | "ok") == "ok";
    message = r["result"]["message"] | (ok ? "Done" : "Failed");
    Serial.println("[Switch] " + p.id + " reply: " + message);
    p.active = false;
    if (ok) return false;
  } else if ((int32_t)(millis() - p.deadline) >= 0) {
    Serial.println("[Switch] " + p.id + ": no reply within 5s — switched back");
    message = "No reply (timeout)";
    p.active = false;
  } else {
    return false;
  }
  setSwitchState(p.id.c_str(), p.previous);
  notice("switch-error", p.label + "\n" + message, LV_SYMBOL_WARNING,
         lv_palette_main(LV_PALETTE_AMBER));
  return true;
}

// --- Switch state sync ----------------------------------------------------------------
//
// A switch's stored state can go stale (the lights were switched from the
// app or a wall switch). So the panel asks the Core for the real state —
// "switch-state", answered from the lights the switch's "on" scene acts on —
// once at boot (as soon as the server is reachable) and again on each screen
// wake, at most once per settingsSwitchSyncSec() (default 10 min; 0 = boot
// only). A reply that differs updates the tile.

constexpr uint32_t kSyncReplyMs = 10000;

struct SwitchSync {
  String requestId;
  JsonObjectConst node;
  uint32_t sentAt;
};
std::vector<SwitchSync> gSyncPending;
bool gSyncedOnce = false;
uint32_t gLastSync = 0;
uint32_t gSeenWake = 0;

void collectSwitches(JsonArrayConst nodes, std::vector<JsonObjectConst> &out) {
  for (JsonObjectConst n : nodes) {
    const String type = n["type"] | "";
    if (type == "switch") out.push_back(n);
    else if (type == "folder") collectSwitches(n["children"].as<JsonArrayConst>(), out);
  }
}

// Ask the Core for one switch's real state. Switches with their own
// `state` task (e.g. Spotify "liked") use it; others are read from the
// lights their tuyaScene "on" acts on. False if there's nothing to ask.
bool askSwitchState(JsonObjectConst n) {
  const char *id = n["id"] | "?";
  for (const SwitchSync &p : gSyncPending) {
    if (strcmp(p.node["id"] | "", id) == 0) return false;  // already asked
  }
  JsonDocument node, spec, extra;
  node["id"] = String(id) + "-state";
  spec["qos"] = 1;
  spec["expectsResult"] = true;
  JsonObjectConst own = n["switch"]["state"];
  if (!own.isNull()) {
    spec["payload"]["taskId"] = own["taskId"] | "";
    for (JsonPairConst kv : own) {
      if (strcmp(kv.key().c_str(), "taskId") != 0) extra[kv.key()] = kv.value();
    }
  } else {
    const char *onScene = n["switch"]["on"]["tuyaScene"] | "";
    if (!*onScene) return false;  // nothing the Core could read it from
    spec["payload"]["taskId"] = "switch-state";
    extra["onScene"] = onScene;
  }
  String requestId;
  if (!publishTask(node.as<JsonObjectConst>(), spec.as<JsonObjectConst>(),
                   extra.as<JsonObjectConst>(), requestId)) {
    return false;
  }
  gSyncPending.push_back({requestId, n, millis()});
  return true;
}

void syncSwitches(const char *why) {
  if (!netMqttIsConnected()) return;  // try again on the next trigger
  std::vector<JsonObjectConst> switches;
  collectSwitches(configMenu(), switches);
  int asked = 0;
  for (JsonObjectConst n : switches) asked += askSwitchState(n) ? 1 : 0;
  gSyncedOnce = true;
  gLastSync = millis();
  Serial.printf("[Switch] sync (%s): asked for %d switch state(s)\n", why, asked);
}

// "Live" switches (their own `state` task, e.g. the liked state of the
// song playing now) go stale by themselves, so the page showing them reads
// them whenever it opens and on every screen wake, not just every 10 min.
JsonArrayConst gVisibleNodes;
String gVisibleTitle;
uint32_t gLastLiveSync = 0;

void syncLiveSwitches(JsonArrayConst nodes, const char *why) {
  if (!netMqttIsConnected() || nodes.isNull()) return;
  if (gLastLiveSync && millis() - gLastLiveSync < 3000) return;  // a quick back-and-forth
  int asked = 0;
  for (JsonObjectConst n : nodes) {
    if (String(n["type"] | "") == "switch" && !n["switch"]["state"].isNull()) asked += askSwitchState(n) ? 1 : 0;
  }
  if (asked) {
    gLastLiveSync = millis();
    Serial.printf("[Switch] live sync (%s): %d\n", why, asked);
  }
}

// showLevel: this level is on screen (again). Reads its live switches when
// it wasn't the one shown last (opened, or come back to from a folder).
void noteVisibleLevel(JsonArrayConst nodes, const String &title) {
  if (title == gVisibleTitle && gVisibleNodes == nodes) return;
  gVisibleNodes = nodes;
  gVisibleTitle = title;
  if (gSyncedOnce) syncLiveSwitches(nodes, "open");
}

// Menu loop hook. True when a switch tile changed and the grid must redraw.
bool pollSwitchSync() {
  if (!gSyncedOnce) {
    syncSwitches("boot");
  } else if (displayWakeCount() != gSeenWake) {
    gSeenWake = displayWakeCount();
    const uint32_t every = settingsSwitchSyncSec();
    if (every > 0 && millis() - gLastSync >= every * 1000) syncSwitches("wake");
    else syncLiveSwitches(gVisibleNodes, "wake");
  }

  bool changed = false;
  for (size_t i = 0; i < gSyncPending.size();) {
    SwitchSync &p = gSyncPending[i];
    String json;
    const bool got = appTakeTaskResult(p.requestId, json);
    if (!got && millis() - p.sentAt < kSyncReplyMs) {
      i++;
      continue;
    }
    if (got) {
      JsonDocument r;
      deserializeJson(r, json);
      const char *id = p.node["id"] | "?";
      const String state = r["result"]["state"] | "";
      if (String(r["result"]["status"] | "") != "ok" || state.isEmpty()) {
        Serial.printf("[Switch] %s: state unknown (%s)\n", id, (r["result"]["message"] | "?"));
      } else if ((gPendingSwitch.active && gPendingSwitch.id == id) ||
                 (gTappedSwitch == id && millis() - gTappedAt < kTapWinsMs)) {
        // Just toggled: the tap wins over a reading taken around it.
        Serial.printf("[Switch] %s: %s ignored (just toggled)\n", id, state.c_str());
      } else if ((state == "on") != switchState(p.node)) {
        setSwitchState(id, state == "on");
        Serial.printf("[Switch] %s: now %s (%s)\n", id, state.c_str(), (r["result"]["message"] | ""));
        changed = true;
      } else {
        Serial.printf("[Switch] %s: %s, unchanged\n", id, state.c_str());
      }
    }
    gSyncPending.erase(gSyncPending.begin() + i);
  }
  return changed;
}

// --- Phone volume (local action "phoneVolume") ----------------------------------
//
// One control: a full-width slider, 0-100, with the value in large type
// above it. Drag it (or tap anywhere along it) and every phone volume step
// crossed sends one volume key press over BLE HID. A small back button sits
// top-left; BOOT, a knob push or a swipe right also close it. Stays open
// until closed unless the item says otherwise (KnobPage, below). The phone never reports its level, so the
// value is an estimate that starts mid-way and drifts if the phone's own
// buttons are used.

constexpr int kPhoneSteps = 16;   // iOS has 16 volume steps, Android media 15
constexpr uint32_t kVolumeIdleMs = 15000;
int gPhoneVolume = 50;            // 0-100, what the slider shows
int gPhoneStep = kPhoneSteps / 2; // the step last sent for it

int stepFor(int volume) { return (volume * kPhoneSteps + 50) / 100; }

// Back from the screen (the back button, a swipe down) arrives as a BOOT
// press; this tells the dashboard it was touch, where BOOT means "next page".
uint32_t gTouchBackAt = 0;
bool touchBackJustNow() { return gTouchBackAt && millis() - gTouchBackAt < 300; }

void onPageBack(lv_event_t *) {
  gTouchBackAt = millis();
  inputInject(InputEvent::ButtonPressShort);
}

// Header for single-control pages (Volume, Screen dimming): a small back
// button top-left (sends BOOT's "back") and a grey title beside it.
// Set while the dashboard draws a page with its header hidden: no back
// button, title or page dots (the dashboard then centres the content).
bool gHideHeader = false;

void makePageHeader(lv_obj_t *scr, const String &title) {
  if (gHideHeader) return;
  lv_obj_t *back = lv_button_create(scr);
  lv_obj_set_size(back, 56, 40);
  lv_obj_set_pos(back, 6, 6);
  lv_obj_set_style_radius(back, 10, 0);
  lv_obj_set_style_bg_color(back, lv_color_hex(0x2A2A2A), 0);
  lv_obj_set_style_bg_color(back, lv_color_hex(0x4A4A4A), LV_STATE_PRESSED);
  lv_obj_set_style_shadow_width(back, 0, 0);
  lv_obj_set_ext_click_area(back, 8);
  lv_obj_add_event_cb(back, onPageBack, LV_EVENT_CLICKED, nullptr);
  lv_obj_t *backL = lv_label_create(back);
  lv_label_set_text(backL, LV_SYMBOL_LEFT);
  lv_obj_center(backL);

  lv_obj_t *t = lv_label_create(scr);
  lv_label_set_text(t, title.c_str());
  lv_obj_set_style_text_color(t, lv_palette_main(LV_PALETTE_GREY), 0);
  lv_obj_align(t, LV_ALIGN_TOP_LEFT, 74, 16);
}

// The page's one slider: full width, big value label above it, owns every
// drag that starts on or near it.
lv_obj_t *makePageSlider(lv_obj_t *scr, int32_t min, int32_t max, int32_t value) {
  lv_obj_t *slider = lv_slider_create(scr);
  lv_slider_set_range(slider, min, max);
  lv_slider_set_value(slider, value, LV_ANIM_OFF);
  lv_obj_set_size(slider, 320 - 2 * 28, 14);
  lv_obj_align(slider, LV_ALIGN_TOP_MID, 0, 122);
  lv_obj_set_style_pad_all(slider, 10, LV_PART_KNOB);  // finger-sized knob
  lv_obj_set_ext_click_area(slider, 34);
  lv_obj_remove_flag(slider, LV_OBJ_FLAG_GESTURE_BUBBLE);
  lv_obj_remove_flag(slider, LV_OBJ_FLAG_SCROLL_CHAIN);
  return slider;
}

lv_obj_t *makePageValue(lv_obj_t *scr, const String &text) {
  lv_obj_t *v = lv_label_create(scr);
  lv_obj_set_style_text_font(v, &lv_font_montserrat_48, 0);
  lv_label_set_text(v, text.c_str());
  lv_obj_align(v, LV_ALIGN_TOP_MID, 0, 46);
  return v;
}

void onGesture(lv_event_t *);  // swipes -> input events (Navigation, below)
bool takeSwipe();              // true if the last turn/press came from a swipe

// Volume page: one slider for either target, chosen with a small switch at
// the top-right (off = phone, on = computer; remembered in settings), with
// the current target's icon beside it.
//   Phone    — BLE HID volume keys; relative, so the level is an estimate.
//   Computer — the Core's "player-volume" task sets the computer's output
//              volume (0-100, absolute) and reports the real level back.
// While dragging for the computer, the latest level goes out at most every
// kComputerSendMs (fire-and-forget); on release a final set asks for the real
// level back.

constexpr uint32_t kComputerSendMs = 150;
int gComputerVolume = -1;  // -1 = not known yet

struct VolumePage {
  lv_obj_t *slider = nullptr, *value = nullptr, *hint = nullptr, *toggle = nullptr;
  lv_obj_t *targetIcon = nullptr;
  uint8_t target = 0;  // kVolumeTargetPhone / kVolumeTargetComputer
  bool computerDirty = false, released = false, hintDirty = true;
  uint32_t lastSent = 0;
  String pendingReply;  // requestId of a computer get/set awaiting its level
};
VolumePage gVol;

String volumeText(int v) { return v < 0 ? String("-") : String(v); }

// Sends player-volume for the computer: level < 0 = just read it.
void sendComputerVolume(int level, bool wantReply) {
  JsonDocument node, spec, extra;
  node["id"] = "computer-volume";
  spec["payload"]["taskId"] = "player-volume";
  spec["qos"] = wantReply ? 1 : 0;
  spec["expectsResult"] = wantReply;
  if (level >= 0) extra["level"] = level;
  String requestId;
  if (publishTask(node.as<JsonObjectConst>(), spec.as<JsonObjectConst>(), extra.as<JsonObjectConst>(),
                  requestId) && wantReply) {
    gVol.pendingReply = requestId;
  }
}

void showVolumeTarget() {
  const bool phone = gVol.target == kVolumeTargetPhone;
  if (phone) lv_obj_remove_state(gVol.toggle, LV_STATE_CHECKED);
  else lv_obj_add_state(gVol.toggle, LV_STATE_CHECKED);
  if (const lv_image_dsc_t *img = iconImage(phone ? "icon_phone" : "icon_computer")) {
    lv_image_set_src(gVol.targetIcon, img);
    lv_obj_align_to(gVol.targetIcon, gVol.toggle, LV_ALIGN_OUT_LEFT_MID, -8, 0);
  }
  const int v = phone ? gPhoneVolume : gComputerVolume;
  lv_label_set_text(gVol.value, volumeText(v).c_str());
  lv_slider_set_value(gVol.slider, v < 0 ? 50 : v, LV_ANIM_OFF);
  lv_obj_add_flag(gVol.hint, LV_OBJ_FLAG_HIDDEN);
}

void onVolumeToggle(lv_event_t *e) {
  auto *sw = static_cast<lv_obj_t *>(lv_event_get_target(e));
  const uint8_t t = lv_obj_has_state(sw, LV_STATE_CHECKED) ? kVolumeTargetComputer
                                                           : kVolumeTargetPhone;
  if (t == gVol.target) return;
  gVol.target = t;
  settingsSetVolumeTarget(t);
  gVol.hintDirty = true;
  Serial.printf("[Volume] target: %s\n", t == kVolumeTargetPhone ? "phone" : "computer");
  showVolumeTarget();
  if (t == kVolumeTargetComputer) sendComputerVolume(-1, true);  // fetch the real level
}

void onVolumeSlider(lv_event_t *e) {
  auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
  const int v = lv_slider_get_value(slider);
  lv_label_set_text(gVol.value, String(v).c_str());
  if (gVol.target == kVolumeTargetComputer) {
    gComputerVolume = v;
    gVol.computerDirty = true;
    return;
  }
  gPhoneVolume = v;
  const int step = stepFor(gPhoneVolume);
  if (step != gPhoneStep) {
    phoneHidVolumeSteps(step - gPhoneStep);
    Serial.printf("[Volume] phone %d (step %d -> %d)%s\n", gPhoneVolume, gPhoneStep, step,
                  phoneHidConnected() ? "" : " — phone not paired, not sent");
    gPhoneStep = step;
  }
}

void onVolumeReleased(lv_event_t *) { gVol.released = true; }

void showHint(const String &text) {
  lv_label_set_text(gVol.hint, text.c_str());
  lv_obj_remove_flag(gVol.hint, LV_OBJ_FLAG_HIDDEN);
}

// --- Knob pages: Volume, Brightness ("level" items), the timeout settings -----
//
// Two per-item options in the config (config_store checks them):
//   "stayOpen"         default true: no idle timeout, the page stays until
//                      it's closed (back arrow, BOOT, push, swipe right,
//                      shortcut button). false: closes after 15 s idle.
//   "knobWakesScreen"  default true. false: on a dimmed or off screen, knob
//                      turns still act but don't wake it; anything else
//                      (touch, BOOT, a push, the shortcut) wakes it as usual.
struct KnobPage {
  bool stayOpen = true;
  // Holds "knobWakesScreen" for as long as the page is open.
  explicit KnobPage(JsonObjectConst n) : stayOpen(n["stayOpen"] | true) {
    inputSetKnobWakesScreen(n["knobWakesScreen"] | true);
  }
  ~KnobPage() { inputSetKnobWakesScreen(true); }
  KnobPage(const KnobPage &) = delete;
  KnobPage &operator=(const KnobPage &) = delete;
  // True when the page should close itself for being idle.
  bool idle(uint32_t lastActivity) const {
    return !stayOpen && millis() - lastActivity >= kVolumeIdleMs &&
           lv_display_get_inactive_time(nullptr) >= kVolumeIdleMs;
  }
};

void volumeScreen(JsonObjectConst node) {
  const String label = node["label"] | "Volume";
  KnobPage page(node);
  lv_obj_t *scr = uiBlankScreen("volume");
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);  // swipe right = back
  takeSwipe();
  makePageHeader(scr, label);
  gVol = {};
  gVol.target = settingsVolumeTarget();

  // Target switch top-right: off = phone, on = computer, icon beside it.
  gVol.toggle = lv_switch_create(scr);
  lv_obj_set_size(gVol.toggle, 50, 26);
  lv_obj_align(gVol.toggle, LV_ALIGN_TOP_RIGHT, -10, 13);
  lv_obj_set_ext_click_area(gVol.toggle, 10);
  lv_obj_set_style_bg_color(gVol.toggle, lv_palette_main(LV_PALETTE_BLUE),
                            LV_PART_INDICATOR | LV_STATE_CHECKED);
  gVol.targetIcon = lv_image_create(scr);  // placed by showVolumeTarget()
  lv_obj_add_event_cb(gVol.toggle, onVolumeToggle, LV_EVENT_VALUE_CHANGED, nullptr);

  gVol.value = makePageValue(scr, "");
  gVol.slider = makePageSlider(scr, 0, 100, 50);
  lv_obj_add_event_cb(gVol.slider, onVolumeSlider, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(gVol.slider, onVolumeReleased, LV_EVENT_RELEASED, nullptr);

  gVol.hint = lv_label_create(scr);
  lv_obj_set_style_text_color(gVol.hint, lv_palette_main(LV_PALETTE_GREY), 0);
  lv_obj_set_width(gVol.hint, 320 - 16);
  lv_obj_set_style_text_align(gVol.hint, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(gVol.hint, LV_LABEL_LONG_DOT);
  lv_obj_align(gVol.hint, LV_ALIGN_BOTTOM_MID, 0, -4);

  showVolumeTarget();
  if (gVol.target == kVolumeTargetComputer) sendComputerVolume(-1, true);

  Serial.println("[Volume] drag the slider ('+'/'-' = encoder, 5 per turn); back or 'b' closes");
  uint32_t lastActivity = millis();
  bool wasPaired = phoneHidConnected();
  bool wasOnline = netMqttIsConnected();
  while (true) {
    appPump();
    const bool phone = gVol.target == kVolumeTargetPhone;

    // Status line: why moves may not land.
    const bool paired = phoneHidConnected(), online = netMqttIsConnected();
    if (paired != wasPaired || online != wasOnline || gVol.hintDirty) {
      wasPaired = paired;
      wasOnline = online;
      gVol.hintDirty = false;
      // Computer goes through the Core: offline, the switch can't move to it
      // (it can still move back to the phone).
      if (phone && !online) lv_obj_add_state(gVol.toggle, LV_STATE_DISABLED);
      else lv_obj_remove_state(gVol.toggle, LV_STATE_DISABLED);
      if (phone && !paired) showHint(String("Pair '") + phoneHidName() + "' on your phone");
      else if (!phone && !online) showHint("No MQTT - computer volume unavailable");
      else lv_obj_add_flag(gVol.hint, LV_OBJ_FLAG_HIDDEN);
    }

    // Computer: confirm on release (one set that reports back); while still
    // dragging, stream the latest level.
    if (gVol.released) {
      gVol.released = false;
      if (!phone && gComputerVolume >= 0) {
        gVol.computerDirty = false;
        gVol.lastSent = millis();
        sendComputerVolume(gComputerVolume, true);
      }
    }
    if (!phone && gVol.computerDirty && millis() - gVol.lastSent >= kComputerSendMs) {
      gVol.computerDirty = false;
      gVol.lastSent = millis();
      sendComputerVolume(gComputerVolume, false);
    }
    String reply;
    if (!gVol.pendingReply.isEmpty() && appTakeTaskResult(gVol.pendingReply, reply)) {
      gVol.pendingReply = "";
      JsonDocument r;
      deserializeJson(r, reply);
      if (String(r["result"]["status"] | "") == "ok") {
        gComputerVolume = r["result"]["level"] | gComputerVolume;
        Serial.printf("[Volume] computer at %d%s\n", gComputerVolume,
                      (r["result"]["muted"] | false) ? " (muted)" : "");
        if (!phone && !lv_obj_has_state(gVol.slider, LV_STATE_PRESSED)) {
          lv_slider_set_value(gVol.slider, gComputerVolume, LV_ANIM_OFF);
          lv_label_set_text(gVol.value, volumeText(gComputerVolume).c_str());
          if (r["result"]["muted"] | false) showHint("Computer is muted");
          else lv_obj_add_flag(gVol.hint, LV_OBJ_FLAG_HIDDEN);
        }
      } else if (!phone) {
        showHint(r["result"]["message"] | "Computer volume failed");
      }
    }

    const InputEvent ev = inputPoll();
    if ((ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) && takeSwipe()) {
      if (ev == InputEvent::EncoderCCW) return;  // swipe right (outside the slider): back
    } else if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      const int cur = lv_slider_get_value(gVol.slider);
      lv_slider_set_value(gVol.slider, cur + (ev == InputEvent::EncoderCW ? 5 : -5), LV_ANIM_OFF);
      lv_obj_send_event(gVol.slider, LV_EVENT_VALUE_CHANGED, nullptr);
      gVol.released = true;  // a turn is a complete move
      lastActivity = millis();
    } else if (ev != InputEvent::None) {
      if (ev == InputEvent::ShortcutPress) inputInject(ev);  // close, then run it
      return;  // back button / BOOT / push
    }
    if (page.idle(lastActivity)) return;
    delay(5);
  }
}

// --- Level page ("level" items) ---------------------------------------------------
//
// A slider bound to a Core task, from the config:
//   { "type": "level", "level": { "taskId": "lights-brightness",
//                                 "min": 1, "max": 100, "step": 5, "unit": "%" } }
// Opening the page sends the task without a level to read the current value;
// the slider stays locked until that answer arrives, so nothing is set from a
// guess. A drag sends the new level on release; knob turns move it by `step`
// and send once the knob rests for kLevelSettleMs (one request per move, not
// per detent: the Core may be calling a slow cloud API). Replies carry
// { level, message }: the level moves the slider (unless a finger is on it)
// and the message shows underneath ("5 lights at 40%", "No lights on").
// Back / BOOT / push close it; it stays open otherwise unless the item's
// "stayOpen" is false (KnobPage).

constexpr uint32_t kLevelSettleMs = 400;

struct LevelPage {
  lv_obj_t *slider = nullptr, *value = nullptr, *hint = nullptr;
  String unit, pending;
  bool known = false, released = false;
  uint32_t turnedAt = 0;
};
LevelPage gLvl;

void levelShow(int v) {
  lv_label_set_text(gLvl.value, (String(v) + gLvl.unit).c_str());
}

void levelHint(const String &text, bool error = false) {
  lv_label_set_text(gLvl.hint, text.c_str());
  lv_obj_set_style_text_color(gLvl.hint, error ? lv_palette_main(LV_PALETTE_AMBER) : lv_palette_main(LV_PALETTE_GREY), 0);
}

// level < 0: just read it.
void sendLevel(JsonObjectConst node, int level) {
  JsonDocument spec, extra;
  spec["payload"]["taskId"] = node["level"]["taskId"] | "";
  spec["qos"] = node["level"]["qos"] | 1;
  spec["expectsResult"] = true;
  if (level >= 0) extra["level"] = level;
  String requestId;
  if (publishTask(node, spec.as<JsonObjectConst>(), extra.as<JsonObjectConst>(), requestId, level < 0)) {
    gLvl.pending = requestId;
  }
}

void onLevelSlider(lv_event_t *e) {
  levelShow(lv_slider_get_value(static_cast<lv_obj_t *>(lv_event_get_target(e))));
}
void onLevelReleased(lv_event_t *) { gLvl.released = true; }

bool runShortcutHere();   // Shortcut button section, below
bool pollShortcutHere();

void levelScreen(JsonObjectConst node) {
  KnobPage page(node);
  const int lo = node["level"]["min"] | 0;
  const int hi = node["level"]["max"] | 100;
  const int step = node["level"]["step"] | 5;
  const String label = node["label"] | "Level";

  lv_obj_t *scr = uiBlankScreen("level");
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);  // swipe right = back
  takeSwipe();
  makePageHeader(scr, label);
  gLvl = {};
  gLvl.unit = node["level"]["unit"] | "";
  gLvl.value = makePageValue(scr, "-");
  gLvl.slider = makePageSlider(scr, lo, hi, (lo + hi) / 2);
  lv_obj_add_state(gLvl.slider, LV_STATE_DISABLED);  // until the real value is in
  lv_obj_add_event_cb(gLvl.slider, onLevelSlider, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_add_event_cb(gLvl.slider, onLevelReleased, LV_EVENT_RELEASED, nullptr);
  gLvl.hint = lv_label_create(scr);
  lv_obj_set_width(gLvl.hint, 320 - 16);
  lv_obj_set_style_text_align(gLvl.hint, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(gLvl.hint, LV_LABEL_LONG_DOT);
  lv_obj_align(gLvl.hint, LV_ALIGN_BOTTOM_MID, 0, -4);

  bool online = netMqttIsConnected();
  if (online) {
    levelHint("Reading...");
    sendLevel(node, -1);
  } else {
    levelHint("No MQTT", true);
  }
  Serial.printf("[Level] %s: drag the slider ('+'/'-' = encoder, %d per turn); back or 'b' closes\n",
                label.c_str(), step);

  uint32_t lastActivity = millis();
  while (true) {
    appPump();

    // Reconnected: read again (nothing could be read or set meanwhile).
    const bool nowOnline = netMqttIsConnected();
    if (nowOnline != online) {
      online = nowOnline;
      if (online) {
        levelHint("Reading...");
        sendLevel(node, -1);
      } else {
        levelHint("No MQTT", true);
      }
    }

    // A drag ended, or the knob rested: send the level once.
    if (gLvl.released) {
      gLvl.released = false;
      if (gLvl.known && online) sendLevel(node, lv_slider_get_value(gLvl.slider));
    }
    if (gLvl.turnedAt && millis() - gLvl.turnedAt >= kLevelSettleMs) {
      gLvl.turnedAt = 0;
      if (online) sendLevel(node, lv_slider_get_value(gLvl.slider));
    }

    String reply;
    if (!gLvl.pending.isEmpty() && appTakeTaskResult(gLvl.pending, reply)) {
      gLvl.pending = "";
      JsonDocument r;
      deserializeJson(r, reply);
      JsonVariantConst res = r["result"];
      if (String(res["status"] | "") == "ok" && res["level"].is<int>()) {
        const int v = res["level"].as<int>();
        if (!gLvl.known) {
          gLvl.known = true;
          lv_obj_remove_state(gLvl.slider, LV_STATE_DISABLED);
        }
        // A newer move by hand or knob wins over this answer.
        if (!lv_obj_has_state(gLvl.slider, LV_STATE_PRESSED) && !gLvl.turnedAt) {
          lv_slider_set_value(gLvl.slider, v, LV_ANIM_OFF);
          levelShow(v);
        }
        levelHint(res["message"] | "");
        Serial.printf("[Level] %s: %d%s\n", label.c_str(), v, gLvl.unit.c_str());
      } else {
        levelHint(res["message"] | "No answer", true);
        Serial.printf("[Level] %s: %s\n", label.c_str(), (const char *)(res["message"] | "failed"));
      }
    }

    const InputEvent ev = inputPoll();
    if ((ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) && takeSwipe()) {
      if (ev == InputEvent::EncoderCCW) return;  // swipe right (outside the slider): back
    } else if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      if (gLvl.known) {
        const int cur = lv_slider_get_value(gLvl.slider);
        lv_slider_set_value(gLvl.slider, cur + (ev == InputEvent::EncoderCW ? step : -step), LV_ANIM_OFF);
        levelShow(lv_slider_get_value(gLvl.slider));
        gLvl.turnedAt = millis();
      }
      lastActivity = millis();
    } else if (ev == InputEvent::ShortcutPress) {
      if (runShortcutHere()) {  // a dialog replaced the page: open it again
        levelScreen(node);
        return;
      }
    } else if (ev != InputEvent::None) {
      return;  // back button / BOOT / push
    }
    if (pollShortcutHere()) {
      levelScreen(node);
      return;
    }
    if (page.idle(lastActivity)) return;
    delay(5);
  }
}

// --- Screen timeouts (local actions "screenDim", "screenOff") ----------------------
//
// How long without input before the backlight dims / the screen turns off: a
// slider over fixed choices, applied and saved as it moves. Back / BOOT
// closes. Any input wakes the screen (display.h), and that input does
// nothing else.

struct TimeoutSetting {
  const char *logName;
  const char *symbol;
  const char *hint;
  const uint32_t *choices;  // seconds; 0 = never
  int count;
  uint32_t (*get)();
  void (*set)(uint32_t);
  void (*apply)(uint32_t);
};

const uint32_t kDimChoices[] = {0, 10, 15, 30, 60, 120, 300, 600};
const uint32_t kOffChoices[] = {0, 30, 60, 120, 300, 600, 1800};

const TimeoutSetting kDimSetting = {
    "screen dim", LV_SYMBOL_EYE_CLOSE, "Dim the screen after this long idle", kDimChoices,
    sizeof(kDimChoices) / sizeof(kDimChoices[0]), settingsDimAfterSec, settingsSetDimAfterSec,
    displaySetAutoDim};
void applyNothing(uint32_t) {}  // read on the next screen wake

const uint32_t kSwitchSyncChoices[] = {0, 60, 300, 600, 1800, 3600};
const TimeoutSetting kSwitchSyncSetting = {
    "switch sync", LV_SYMBOL_REFRESH, "Recheck on wake; Never = boot only",
    kSwitchSyncChoices, sizeof(kSwitchSyncChoices) / sizeof(kSwitchSyncChoices[0]),
    settingsSwitchSyncSec, settingsSetSwitchSyncSec, applyNothing};

const TimeoutSetting kOffSetting = {
    "screen off", LV_SYMBOL_POWER, "Turn the screen off after this long idle", kOffChoices,
    sizeof(kOffChoices) / sizeof(kOffChoices[0]), settingsOffAfterSec, settingsSetOffAfterSec,
    displaySetAutoOff};

String timeoutText(uint32_t sec) {
  if (sec == 0) return "Never";
  if (sec < 60) return String(sec) + " s";
  return String(sec / 60) + " min";
}

int timeoutIndex(const TimeoutSetting &t, uint32_t sec) {
  int best = 0;
  for (int i = 0; i < t.count; i++) {
    if (t.choices[i] == sec) return i;
    if (t.choices[i] < sec) best = i;
  }
  return best;
}

struct TimeoutUi {
  const TimeoutSetting *setting;
  lv_obj_t *value;
};

void onTimeoutSlider(lv_event_t *e) {
  auto *slider = static_cast<lv_obj_t *>(lv_event_get_target(e));
  auto *ui = static_cast<TimeoutUi *>(lv_event_get_user_data(e));
  const TimeoutSetting &t = *ui->setting;
  const uint32_t sec = t.choices[lv_slider_get_value(slider)];
  if (sec == t.get()) return;
  t.set(sec);
  t.apply(sec);
  lv_label_set_text(ui->value, timeoutText(sec).c_str());
}

void timeoutScreen(const TimeoutSetting &t, JsonObjectConst node, const String &label) {
  KnobPage page(node);
  lv_obj_t *scr = uiBlankScreen("timeout-setting");
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);  // swipe right = back
  takeSwipe();
  makePageHeader(scr, String(t.symbol) + "  " + label);
  const uint32_t current = t.get();
  static TimeoutUi ui;
  ui = {&t, makePageValue(scr, timeoutText(current))};
  lv_obj_t *slider = makePageSlider(scr, 0, t.count - 1, timeoutIndex(t, current));
  lv_obj_add_event_cb(slider, onTimeoutSlider, LV_EVENT_VALUE_CHANGED, &ui);

  lv_obj_t *hint = lv_label_create(scr);
  lv_label_set_text(hint, t.hint);
  lv_obj_set_style_text_color(hint, lv_palette_main(LV_PALETTE_GREY), 0);
  lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -4);

  Serial.printf("[Settings] %s: drag the slider ('+'/'-' = encoder); back or 'b' closes\n",
                t.logName);
  uint32_t lastActivity = millis();
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if ((ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) && takeSwipe()) {
      if (ev == InputEvent::EncoderCCW) {  // swipe right (outside the slider): back
        Serial.printf("[Settings] %s: %s\n", t.logName, timeoutText(t.get()).c_str());
        return;
      }
    } else if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      const int idx = lv_slider_get_value(slider) + (ev == InputEvent::EncoderCW ? 1 : -1);
      lv_slider_set_value(slider, idx, LV_ANIM_OFF);
      lv_obj_send_event(slider, LV_EVENT_VALUE_CHANGED, nullptr);
      lastActivity = millis();
    } else if (ev != InputEvent::None) {
      if (ev == InputEvent::ShortcutPress) inputInject(ev);  // close, then run it
      Serial.printf("[Settings] %s: %s\n", t.logName, timeoutText(t.get()).c_str());
      return;
    }
    if (page.idle(lastActivity)) return;
    delay(5);
  }
}

// --- Screen brightness (local action "screenBrightness") ----------------------------
//
// The awake brightness, 5-100 % in steps of 5, applied as the slider moves.
// Saved when the page closes, and reported to the Core (event "brightness"),
// which keeps it for the console and sends it back when the panel comes online.

constexpr int kBrightnessMin = 5;
constexpr int kBrightnessStep = 5;

struct BrightnessUi {
  lv_obj_t *value = nullptr;
  int percent = 100;
};
BrightnessUi gBright;

void applyBrightness(int percent) {
  gBright.percent = percent;
  lv_label_set_text(gBright.value, (String(percent) + "%").c_str());
  displaySetNormalBrightness(brightnessLevel(percent));
  displaySetBrightness(brightnessLevel(percent));
}

void brightnessScreen(JsonObjectConst node, const String &label) {
  KnobPage page(node);
  lv_obj_t *scr = uiBlankScreen("brightness-setting");
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);  // swipe right = back
  takeSwipe();
  makePageHeader(scr, label);
  const int before = settingsBrightness();
  gBright = {makePageValue(scr, String(before) + "%"), before};
  lv_obj_t *slider = makePageSlider(scr, kBrightnessMin, 100, before);
  lv_obj_add_event_cb(slider, [](lv_event_t *e) {
    auto *sl = static_cast<lv_obj_t *>(lv_event_get_target(e));
    const int v = (lv_slider_get_value(sl) + kBrightnessStep / 2) / kBrightnessStep * kBrightnessStep;
    if (v != gBright.percent) applyBrightness(std::max(kBrightnessMin, v));
  }, LV_EVENT_VALUE_CHANGED, nullptr);
  lv_obj_t *hint = lv_label_create(scr);
  lv_label_set_text(hint, "Screen brightness when awake");
  lv_obj_set_style_text_color(hint, lv_palette_main(LV_PALETTE_GREY), 0);
  lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -4);

  Serial.println("[Settings] brightness: drag the slider ('+'/'-' = encoder); back or 'b' closes");
  uint32_t lastActivity = millis();
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if ((ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) && takeSwipe()) {
      if (ev == InputEvent::EncoderCCW) break;  // swipe right (outside the slider): back
    } else if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      const int v = std::min(100, std::max(kBrightnessMin, gBright.percent + (ev == InputEvent::EncoderCW ? 1 : -1) * kBrightnessStep));
      lv_slider_set_value(slider, v, LV_ANIM_OFF);
      if (v != gBright.percent) applyBrightness(v);
      lastActivity = millis();
    } else if (ev != InputEvent::None) {
      if (ev == InputEvent::ShortcutPress) inputInject(ev);  // close, then run it
      break;
    }
    if (page.idle(lastActivity)) break;
    delay(5);
  }
  const int p = gBright.percent;
  if (p != before) {
    settingsSetBrightness(p);
    const String ev = String("{\"componentId\":\"device\",\"eventType\":\"brightness\",\"value\":") + p + "}";
    const bool sent = netMqttIsConnected() && netMqttPublishEvent(ev, 1);
    Serial.printf("[Settings] brightness: %d%% (%s)\n", p, sent ? "sent to the Core" : "not sent: no MQTT");
  }
}

void shortcutPickerScreen(const String &title);  // Shortcut button section, below
void startViewPickerScreen(const String &title);
String startViewText();
void weatherScreen(int startPage = 0);           // Weather section, below
void dashboardScreen(bool asHome);               // Dashboard section, below
bool dashboardDue();
bool dashboardMode();
extern bool gDashboardEnter;

// --- Local actions (§5.2) -------------------------------------------------------

void runAction(JsonObjectConst node) {
  const String action = node["action"] | "";
  Serial.println("[Menu] action " + action);
  if (action == "volume" || action == "phoneVolume") {
    volumeScreen(node);
  } else if (action == "screenDim") {
    timeoutScreen(kDimSetting, node, node["label"] | "Screen dimming");
  } else if (action == "screenOff") {
    timeoutScreen(kOffSetting, node, node["label"] | "Screen off");
  } else if (action == "navigation") {
    // Switches in place (the list row shows the new value) to the other
    // layout than the one in use; until then the config's "navigation" applies.
    const uint8_t nav = settingsNavigation();
    const bool list = nav == kNavConfig ? configListNavigation() : nav == kNavList;
    settingsSetNavigation(list ? kNavTiles : kNavList);
    Serial.printf("[Settings] navigation: %s\n", list ? "tiles" : "list");
  } else if (action == "screenBrightness") {
    brightnessScreen(node, node["label"] | "Brightness");
  } else if (action == "weather") {
    weatherScreen();
  } else if (action == "dashboard") {
    dashboardScreen(false);
  } else if (action == "shortcut") {
    shortcutPickerScreen(node["label"] | "Shortcut button");
  } else if (action == "startView") {
    startViewPickerScreen(node["label"] | "Start view");
  } else if (action == "switchSync") {
    timeoutScreen(kSwitchSyncSetting, node, node["label"] | "Switch sync");
  } else if (action == "showAbout") {
    // Free-tier terms: Icons8 and Open-Meteo (CC BY 4.0) need a visible credit.
    notice("about", "About\nIcons by Icons8 - icons8.com\nWeather: Open-Meteo (CC BY 4.0),\nalerts: SMN Argentina",
           LV_SYMBOL_LIST, lv_color_white());
  } else if (action == "reprovision") {
    if (!confirm("Reset Wi-Fi/MQTT?\nPairing is erased", "Reset")) return;
    toast("reprovision", "Resetting...\nPair again after restart", LV_SYMBOL_REFRESH,
          lv_palette_main(LV_PALETTE_BLUE));
    provisioningForceReset();
    Serial.flush();
    ESP.restart();
  } else if (action == "restoreDefaultConfig") {
    if (!confirm("Restore config?", "Restore")) return;
    configRestoreDefault();
    toast("restore-config", "Default restored\nRestarting...", LV_SYMBOL_REFRESH,
          lv_palette_main(LV_PALETTE_BLUE));
    Serial.flush();
    ESP.restart();
  } else {
    notice("unknown-action", "Unknown action\n" + action, LV_SYMBOL_WARNING,
           lv_palette_main(LV_PALETTE_AMBER));
  }
}

// --- Shortcut button (PIN_SHORTCUT) --------------------------------------------------
//
// A physical button that runs one menu item, chosen in Settings > Shortcut
// button. Works from any menu page; other pages close first (they re-queue
// the press). Tasks and switches run in place, with a small status pill at
// the bottom of the screen (their tile may be on another page); local actions
// and folders simply open.

void openNode(JsonObjectConst node, const String &path);

// Menu nodes a shortcut can run, depth-first, with a "Folder / Item" path.
struct ShortcutChoice {
  JsonObjectConst node;
  String path;
};

// Items marked "shortcut" in the config (tasks and switches; config_store
// validates that).
bool shortcutEnabled(JsonObjectConst n) {
  JsonVariantConst sc = n["shortcut"];
  if (sc.isNull() || (sc.is<bool>() && !sc.as<bool>())) return false;
  const String type = n["type"] | "";
  return type == "task" || type == "switch";
}

bool shortcutToggles(JsonObjectConst n) {  // a task with an "off" press
  return String(n["type"] | "") == "task" && n["shortcut"]["off"].is<JsonObjectConst>();
}

void collectShortcutChoices(JsonArrayConst nodes, const String &prefix,
                            std::vector<ShortcutChoice> &out) {
  for (JsonObjectConst n : nodes) {
    const String type = n["type"] | "";
    const String label = n["label"] | "?";
    const String path = prefix.isEmpty() ? label : prefix + " / " + label;
    if (shortcutEnabled(n)) out.push_back({n, path});
    if (type == "folder") collectShortcutChoices(n["children"].as<JsonArrayConst>(), path, out);
  }
}

JsonObjectConst findNode(JsonArrayConst nodes, const String &id) {
  for (JsonObjectConst n : nodes) {
    if (String(n["id"] | "") == id) return n;
    if (String(n["type"] | "") == "folder") {
      JsonObjectConst hit = findNode(n["children"].as<JsonArrayConst>(), id);
      if (!hit.isNull()) return hit;
    }
  }
  return JsonObjectConst();
}

// Status pill on the top layer, so it survives screen changes.
struct ShortcutPill {
  lv_obj_t *obj = nullptr;
  String id, label;
  uint32_t resolvedAt = 0;  // 0 while waiting
} gPill;

void closePill() {
  if (gPill.obj) lv_obj_delete(gPill.obj);
  gPill = {};
}

void showPill(const String &text, lv_color_t bg) {
  if (!gPill.obj) {
    gPill.obj = lv_label_create(lv_layer_top());
    lv_obj_set_style_bg_opa(gPill.obj, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(gPill.obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(gPill.obj, 14, 0);
    lv_obj_set_style_pad_ver(gPill.obj, 6, 0);
    lv_obj_set_style_text_color(gPill.obj, lv_color_white(), 0);
    lv_obj_remove_flag(gPill.obj, LV_OBJ_FLAG_CLICKABLE);
  }
  lv_obj_set_style_bg_color(gPill.obj, bg, 0);
  lv_label_set_text(gPill.obj, text.c_str());
  lv_obj_align(gPill.obj, LV_ALIGN_BOTTOM_MID, 0, -8);
}

// Menu loop hook: follows the run's badge, then clears the pill.
void pollShortcutPill() {
  if (!gPill.obj) return;
  if (gPill.resolvedAt) {
    if (millis() - gPill.resolvedAt > 2500) closePill();
    return;
  }
  if (gPendingSwitch.active && gPendingSwitch.id == gPill.id) return;  // switch reply due
  const TaskBadge *b = badgeFor(gPill.id.c_str());
  if (b && b->state == TaskBadge::Busy) return;
  const bool ok = !b || b->state == TaskBadge::Ok;  // no badge: nothing to wait for
  showPill(String(ok ? LV_SYMBOL_OK "  " : LV_SYMBOL_CLOSE "  ") + gPill.label,
           lv_palette_main(ok ? LV_PALETTE_GREEN : LV_PALETTE_RED));
  gPill.resolvedAt = millis();
}

void runShortcut() {
  const String id = settingsShortcut();
  closePill();
  if (id.isEmpty()) {
    Serial.println("[Shortcut] pressed, but nothing assigned (Settings > Shortcut button)");
    showPill(LV_SYMBOL_WARNING "  Set it in Settings", lv_palette_main(LV_PALETTE_AMBER));
    gPill.resolvedAt = millis();
    return;
  }
  JsonObjectConst node = findNode(configMenu(), id);
  if (node.isNull()) {
    Serial.printf("[Shortcut] '%s' is no longer in the menu\n", id.c_str());
    showPill(LV_SYMBOL_WARNING "  Shortcut item missing", lv_palette_main(LV_PALETTE_AMBER));
    gPill.resolvedAt = millis();
    return;
  }
  if (!shortcutEnabled(node)) {
    Serial.printf("[Shortcut] '%s' isn't marked \"shortcut\" in the config\n", id.c_str());
    showPill(LV_SYMBOL_WARNING "  Pick another in Settings", lv_palette_main(LV_PALETTE_AMBER));
    gPill.resolvedAt = millis();
    return;
  }
  if (!confirmNode(node)) return;
  const String type = node["type"] | "";
  String label = node["label"] | id;
  // Scenes with an "off": press once to run the scene, again to turn it off.
  // "On" is whether the panel believes the scene is active (its last run, or
  // what the Core reported when a scenes page opened).
  const bool runOff = shortcutToggles(node) && sceneActive(node);
  if (runOff) label += " off";
  Serial.printf("[Shortcut] -> %s (%s)%s\n", id.c_str(), type.c_str(), runOff ? ", off" : "");
  gPill.id = id;
  gPill.label = label;
  showPill(String(LV_SYMBOL_REFRESH "  ") + label, lv_palette_main(LV_PALETTE_BLUE));
  if (type == "switch") toggleSwitch(node);
  else startTileTask(node, runOff ? node["shortcut"]["off"].as<JsonObjectConst>() : JsonObjectConst());
}

// Full-screen pages (player, level, weather, dashboard) run the shortcut
// button where they are, instead of closing for the menu to run it, so a
// start view stays up whatever the shortcut does. Its pill shows on the top
// layer; its switch reply or task result is polled here. A dialog (a
// confirmation, a failed switch's notice) replaces the page: true then, and
// the page redraws itself.
bool runShortcutHere() {
  lv_obj_t *before = lv_screen_active();
  runShortcut();
  return lv_screen_active() != before;
}

bool pollShortcutHere() {
  lv_obj_t *before = lv_screen_active();
  pollSwitchReply();
  pollTileTasks();
  pollShortcutPill();
  return lv_screen_active() != before;
}

// Settings > Shortcut button: a list of everything it can run, "None" first.
int gPickTapped = -1;

void onPickTap(lv_event_t *e) {
  gPickTapped = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
  inputInject(InputEvent::EncoderPressShort);
}

// A list to pick one row from (tap, or turn + push); back closes. Returns
// the row picked, or -1 if closed without picking.
int pickScreen(const String &title, const char *logTag, const std::vector<String> &texts, int selected) {
  lv_obj_t *scr = uiBlankScreen("picker");
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);  // swipe right = back
  takeSwipe();
  makePageHeader(scr, title);

  lv_obj_t *list = lv_obj_create(scr);
  lv_obj_remove_style_all(list);
  lv_obj_set_pos(list, 6, 52);
  lv_obj_set_size(list, 320 - 12, 172 - 52 - 4);
  lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(list, 4, 0);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);

  std::vector<lv_obj_t *> rows;
  for (size_t i = 0; i < texts.size(); i++) {
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, LV_PCT(100), 34);
    lv_obj_set_style_radius(row, 8, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1C1C1C), 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x3A3A3A), LV_STATE_PRESSED);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_GESTURE_BUBBLE);
    lv_obj_add_event_cb(row, onPickTap, LV_EVENT_CLICKED,
                        reinterpret_cast<void *>(static_cast<intptr_t>(i)));
    lv_obj_t *l = lv_label_create(row);
    lv_label_set_text(l, texts[i].c_str());
    lv_obj_set_width(l, LV_PCT(100) );
    lv_obj_set_style_pad_left(l, 10, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
    lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
    if (static_cast<int>(i) == selected) {
      lv_obj_set_style_text_color(l, lv_palette_main(LV_PALETTE_BLUE), 0);
      lv_obj_set_style_border_width(row, 2, 0);
      lv_obj_set_style_border_color(row, lv_palette_main(LV_PALETTE_BLUE), 0);
    }
    rows.push_back(row);
  }
  int focus = selected < 0 ? 0 : selected;
  auto showFocus = [&]() {
    for (size_t i = 0; i < rows.size(); i++) {
      lv_obj_set_style_bg_color(rows[i], lv_color_hex(static_cast<int>(i) == focus ? 0x2E3A4A : 0x1C1C1C), 0);
    }
    lv_obj_scroll_to_view(rows[focus], LV_ANIM_ON);
  };
  showFocus();

  Serial.printf("[%s] picker: %u choice(s); tap one, or turn + push; back closes\n", logTag,
                (unsigned)rows.size());
  gPickTapped = -1;
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      if (takeSwipe()) {
        if (ev == InputEvent::EncoderCCW) return -1;  // swipe right: back
        continue;
      }
      focus = (focus + (ev == InputEvent::EncoderCW ? 1 : static_cast<int>(rows.size()) - 1)) %
              static_cast<int>(rows.size());
      showFocus();
    } else if (ev == InputEvent::EncoderPressShort) {
      return gPickTapped >= 0 ? gPickTapped : focus;
    } else if (ev == InputEvent::ShortcutPress) {
      inputInject(ev);  // close, then the menu runs it
      return -1;
    } else if (ev != InputEvent::None) {
      return -1;  // back button / BOOT / swipe down
    }
    if (lv_display_get_inactive_time(nullptr) >= 30000) return -1;
    delay(5);
  }
}

void shortcutPickerScreen(const String &title) {
  std::vector<ShortcutChoice> choices;
  collectShortcutChoices(configMenu(), "", choices);
  const String current = settingsShortcut();
  std::vector<String> texts{LV_SYMBOL_CLOSE "  None"};
  int selected = 0;
  for (const ShortcutChoice &c : choices) {
    if (String(c.node["id"] | "") == current) selected = texts.size();
    texts.push_back(String(nodeSymbol(c.node)) + "  " + c.path);
  }
  const int pick = pickScreen(title, "Shortcut", texts, selected);
  if (pick < 0) return;
  settingsSetShortcut(pick == 0 ? String("") : String(choices[pick - 1].node["id"] | ""));
  Serial.printf("[Shortcut] assigned: %s\n", pick == 0 ? "none" : choices[pick - 1].path.c_str());
}

// --- Start view (local action "startView") ------------------------------------------
//
// The menu item opened at boot outside dashboard mode: the config's
// "startView" unless Settings > Start view picks the menu or another item
// (kept in NVS by node id).

void collectStartChoices(JsonArrayConst nodes, const String &prefix, std::vector<ShortcutChoice> &out) {
  for (JsonObjectConst n : nodes) {
    const String path = prefix.isEmpty() ? String(n["label"] | "?") : prefix + " / " + (n["label"] | "?");
    if (configStartable(n)) out.push_back({n, path});
    if (String(n["type"] | "") == "folder") collectStartChoices(n["children"].as<JsonArrayConst>(), path, out);
  }
}

// The start view in effect: a node, or null for the menu.
JsonObjectConst startViewNode() {
  const String s = settingsStartView();
  const String id = s == kStartConfig ? configStartView() : s == kStartMenu ? String("") : s;
  if (id.isEmpty()) return JsonObjectConst();
  JsonObjectConst n = findNode(configMenu(), id);
  return !n.isNull() && configStartable(n) ? n : JsonObjectConst();
}

String startViewText() {
  JsonObjectConst n = startViewNode();
  return n.isNull() ? String("Menu") : String(n["label"] | "?");
}

void startViewPickerScreen(const String &title) {
  std::vector<ShortcutChoice> choices;
  collectStartChoices(configMenu(), "", choices);
  const String current = settingsStartView();
  JsonObjectConst cfg = findNode(configMenu(), configStartView());
  std::vector<String> texts{String(LV_SYMBOL_SETTINGS "  Config: ") + (cfg.isNull() ? "Menu" : (cfg["label"] | "?")),
                            LV_SYMBOL_HOME "  Menu"};
  int selected = current == kStartConfig ? 0 : current == kStartMenu ? 1 : -1;
  for (const ShortcutChoice &c : choices) {
    if (String(c.node["id"] | "") == current) selected = texts.size();
    texts.push_back(String(nodeSymbol(c.node)) + "  " + c.path);
  }
  const int pick = pickScreen(title, "Start view", texts, selected < 0 ? 0 : selected);
  if (pick < 0) return;
  settingsSetStartView(pick == 0 ? String(kStartConfig) : pick == 1 ? String(kStartMenu)
                                                                  : String(choices[pick - 2].node["id"] | ""));
  Serial.printf("[Start view] %s\n", startViewText().c_str());
}

// --- Weather (local action "weather") ----------------------------------------------
//
// Data comes from the Core's weather extension (Open-Meteo forecast, SMN
// alerts): task "weather" returns a snapshot, task "weather-alert" one
// alert's details, and the Core pushes "weather_alert" whenever the active
// alerts change. Pages, swiped like Device details: Now, UV, 3 days, Alerts.

struct WeatherAlert {
  String id, event;
  int level = 1;          // 1 yellow, 2 orange, 3 red
  uint32_t startsAt = 0;  // millis()
  uint32_t endsAt = 0;
};
std::vector<WeatherAlert> gAlerts;
std::vector<String> gAlertPopups;  // new alerts to announce
bool gAlertsChanged = false;

lv_color_t alertColor(int level) {
  return lv_palette_main(level >= 3 ? LV_PALETTE_RED : level == 2 ? LV_PALETTE_ORANGE : LV_PALETTE_YELLOW);
}

const char *alertLevelName(int level) { return level >= 3 ? "Red" : level == 2 ? "Orange" : "Yellow"; }

void setAlerts(JsonArrayConst list) {
  gAlerts.clear();
  gAlertsChanged = true;
  if (!configWeatherAlerts()) return;  // the config turned alerts off
  const uint32_t now = millis();
  for (JsonObjectConst a : list) {
    WeatherAlert w;
    w.id = a["id"] | "";
    w.event = a["ev"] | "Alert";
    w.level = a["lv"] | 1;
    w.startsAt = now + (uint32_t)(a["st"] | 0) * 60000;
    w.endsAt = now + (uint32_t)(a["min"] | 0) * 60000;
    gAlerts.push_back(w);
  }
}

int activeAlertCount(int *maxLevel = nullptr) {
  int n = 0, lv = 0;
  if (maxLevel) *maxLevel = 0;
  if (!configWeatherAlerts()) return 0;
  for (const WeatherAlert &a : gAlerts) {
    if ((int32_t)(millis() - a.endsAt) >= 0) continue;  // over
    n++;
    lv = std::max(lv, a.level);
  }
  if (maxLevel) *maxLevel = lv;
  return n;
}

String minutesText(uint32_t ms) {
  const uint32_t m = ms / 60000;
  if (m < 60) return String(m) + " min";
  if (m < 48 * 60) return String((m + 30) / 60) + " h";
  return String((m + 720) / 1440) + " days";
}

String alertWhen(const WeatherAlert &a) {
  const uint32_t now = millis();
  if ((int32_t)(a.startsAt - now) > 60000) return "from " + minutesText(a.startsAt - now);
  return "until " + minutesText(a.endsAt - now);
}

// WMO weather code -> words and icon.
const char *wxText(int c) {
  if (c == 0) return "Clear";
  if (c <= 2) return "Partly cloudy";
  if (c == 3) return "Cloudy";
  if (c == 45 || c == 48) return "Fog";
  if (c >= 51 && c <= 57) return "Drizzle";
  if ((c >= 61 && c <= 67) || (c >= 80 && c <= 82)) return "Rain";
  if ((c >= 71 && c <= 77) || c == 85 || c == 86) return "Snow";
  if (c >= 95) return "Storm";
  return "-";
}

const char *wxIcon(int c, bool day) {
  if (c == 0) return day ? "icon_wx_sun" : "icon_wx_moon";
  if (c <= 2) return day ? "icon_wx_partly" : "icon_wx_moon";
  if (c == 3) return "icon_wx_cloud";
  if (c == 45 || c == 48) return "icon_wx_fog";
  if ((c >= 71 && c <= 77) || c == 85 || c == 86) return "icon_wx_snow";
  if (c >= 95) return "icon_wx_storm";
  return "icon_wx_rain";
}

const char *uvLevel(float uv) {
  if (uv < 3) return "Low";
  if (uv < 6) return "Moderate";
  if (uv < 8) return "High";
  if (uv < 11) return "Very high";
  return "Extreme";
}

lv_color_t uvColor(float uv) {
  if (uv < 3) return lv_palette_main(LV_PALETTE_GREEN);
  if (uv < 6) return lv_palette_main(LV_PALETTE_YELLOW);
  if (uv < 8) return lv_palette_main(LV_PALETTE_ORANGE);
  if (uv < 11) return lv_palette_main(LV_PALETTE_RED);
  return lv_palette_main(LV_PALETTE_PURPLE);
}

String num1(float x) { return String(x, (x == (int)x) ? 0 : 1); }

// Asks the Core for something weather-related and waits (pumping) up to 6s.
// Sends a weather task; its answer comes back by requestId (appTakeTaskResult).
bool weatherSend(const char *taskId, const char *alertId, String &requestId) {
  if (!netMqttIsConnected()) return false;
  JsonDocument node, spec, extra;
  node["id"] = "weather";
  spec["payload"]["taskId"] = taskId;
  spec["qos"] = 1;
  spec["expectsResult"] = true;
  if (alertId) extra["id"] = alertId;
  return publishTask(node.as<JsonObjectConst>(), spec.as<JsonObjectConst>(), extra.as<JsonObjectConst>(), requestId);
}

// The Core may fetch a fresh forecast before answering (seconds on a Pi), so
// screens wait up to kWeatherWaitMs; the boot-time read, which blocks the
// menu, waits less.
constexpr uint32_t kWeatherWaitMs = 20000;

// Asks and waits (pumping the app, so a spinner keeps turning).
bool weatherAsk(const char *taskId, const char *alertId, JsonDocument &out, uint32_t waitMs = kWeatherWaitMs) {
  String requestId;
  if (!weatherSend(taskId, alertId, requestId)) return false;
  const uint32_t start = millis();
  String json;
  while (millis() - start < waitMs) {
    appPump();
    if (appTakeTaskResult(requestId, json)) {
      out.clear();
      deserializeJson(out, json);
      return String(out["result"]["status"] | "") == "ok";
    }
    delay(5);
  }
  return false;
}

lv_obj_t *wxLabel(lv_obj_t *parent, const String &text, const lv_font_t *font, lv_color_t color,
                  int32_t x, int32_t y) {
  lv_obj_t *l = lv_label_create(parent);
  lv_label_set_text(l, text.c_str());
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, color, 0);
  lv_obj_set_pos(l, x, y);
  return l;
}

lv_obj_t *wxIconImg(lv_obj_t *parent, const char *id, int32_t x, int32_t y, uint16_t scale = 256) {
  const lv_image_dsc_t *img = iconImage(id);
  if (!img) return nullptr;
  lv_obj_t *o = lv_image_create(parent);
  lv_image_set_src(o, img);
  if (scale != 256) lv_image_set_scale(o, scale);
  lv_obj_set_pos(o, x, y);
  return o;
}

void weatherPageDots(lv_obj_t *scr, int page, int pages) {
  if (gHideHeader) return;
  for (int i = 0; i < pages; i++) {
    lv_obj_t *d = lv_obj_create(scr);
    lv_obj_remove_style_all(d);
    lv_obj_set_size(d, 8, 8);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(d, i == page ? lv_color_white() : lv_palette_darken(LV_PALETTE_GREY, 2), 0);
    lv_obj_set_pos(d, 320 - 14 - (pages - i) * 16 + 8, 22);
  }
}

int gWxTappedAlert = -1;
void onWxAlertTap(lv_event_t *e) {
  gWxTappedAlert = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
  inputInject(InputEvent::EncoderPressShort);
}

// A 24 px icon with a caption beside it, tinted alike (card headings).
void wxCaption(lv_obj_t *parent, const char *iconId, const char *text, lv_color_t color, int32_t x, int32_t y) {
  int32_t tx = x;
  if (lv_obj_t *ic = wxIconImg(parent, iconId, x, y - 1)) {
    lv_obj_set_style_image_recolor(ic, color, 0);
    lv_obj_set_style_image_recolor_opa(ic, LV_OPA_COVER, 0);
    tx = x + 24 + 6;
  }
  if (text && *text) wxLabel(parent, text, &lv_font_montserrat_20, color, tx, y);
}

constexpr int kWxPages = 6;
constexpr int kWxAlertsPage = kWxPages - 1;

// A temperature: the number, then a small ring as the degree sign (the
// built-in fonts have no "°"). Returns the label.
lv_obj_t *wxTemp(lv_obj_t *parent, int value, const lv_font_t *font, lv_color_t color, int32_t x, int32_t y) {
  lv_obj_t *l = wxLabel(parent, String(value), font, color, x, y);
  lv_obj_update_layout(l);
  const int32_t h = lv_font_get_line_height(font);
  const int32_t d = h >= 48 ? 12 : h >= 28 ? 8 : 6;  // ring size to suit the font
  lv_obj_t *ring = lv_obj_create(parent);
  lv_obj_remove_style_all(ring);
  lv_obj_set_size(ring, d, d);
  lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_border_width(ring, d >= 12 ? 3 : 2, 0);
  lv_obj_set_style_border_color(ring, color, 0);
  lv_obj_set_pos(ring, x + lv_obj_get_width(l) + 2, y + h / 6);
  return l;
}

// What the home header shows: the MQTT link (to the broker) needs Wi-Fi
// first, so a lost Wi-Fi reads as "No Wi-Fi" rather than "No MQTT"; with the
// broker up but
// the Core down (its core/status says offline), "No Core".
enum class Link { Online, NoCore, NoServer, NoWifi };

Link linkState() {
  if (netMqttIsConnected()) return netCoreState() == CoreState::Offline ? Link::NoCore : Link::Online;
  return netWifiConnected() ? Link::NoServer : Link::NoWifi;
}

const char *linkText(Link l) {
  return l == Link::Online ? "Online" : l == Link::NoCore ? "No Core" : l == Link::NoServer ? "No MQTT" : "No Wi-Fi";
}

// Minutes between "HH:MM" strings, -1 if unusable.
int minutesBetween(const char *a, const char *b) {
  int ah, am, bh, bm;
  if (sscanf(a, "%d:%d", &ah, &am) != 2 || sscanf(b, "%d:%d", &bh, &bm) != 2) return -1;
  return (bh * 60 + bm) - (ah * 60 + am);
}

// Page kWxOverview is only shown by the dashboard: today's weather and UV on
// one page. dots > 0: draw those page dots (the dashboard's) instead.
constexpr int kWxOverview = kWxPages;

// A weather page without data yet: a spinner and "Loading weather...".
void wxLoading(lv_obj_t *scr) {
  lv_obj_t *sp = lv_spinner_create(scr);
  lv_obj_set_size(sp, 32, 32);
  lv_obj_set_pos(sp, 16, 82);
  lv_obj_remove_flag(sp, LV_OBJ_FLAG_CLICKABLE);
  wxLabel(scr, "Loading weather...", &lv_font_montserrat_20, lv_palette_main(LV_PALETTE_GREY), 60, 88);
}

// Set while the data for a page drawn with no data is still on its way.
bool gWxLoading = false;
String gWxError;  // shown instead of "No weather data" (the Core's reason)

void drawWeatherPage(JsonObjectConst r, int page, lv_screen_load_anim_t anim, int dot = -1, int dots = 0) {
  static const char *kTitles[kWxPages + 1] = {"Weather", "Today", "UV index", "Sun", "3 days", "Alerts", "Weather"};
  lv_obj_t *scr = uiBlankScreen("weather", anim);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
  // Title only: a place name here ran into the page dots. The location is
  // named on the Alerts card ("No alerts for ...").
  makePageHeader(scr, kTitles[page]);
  if (dots > 0) weatherPageDots(scr, dot, dots);
  else if (page < kWxPages) weatherPageDots(scr, page, kWxPages);
  // The Weather screen (not the dashboard): a warning sign in the worst
  // alert's colour beside the page dots while alerts are active; the Alerts
  // page has the details.
  int worstLv = 0;
  if (dots <= 0 && page < kWxPages && page != kWxAlertsPage && !gHideHeader && activeAlertCount(&worstLv) > 0) {
    lv_obj_t *w = wxLabel(scr, LV_SYMBOL_WARNING, &lv_font_montserrat_20, alertColor(worstLv), 0, 13);
    lv_obj_set_x(w, 320 - 14 - kWxPages * 16 - 30);
  }
  const lv_color_t grey = lv_palette_main(LV_PALETTE_GREY), white = lv_color_white();
  const lv_color_t warm = lv_palette_lighten(LV_PALETTE_ORANGE, 1), cool = lv_palette_lighten(LV_PALETTE_BLUE, 1);

  if (r.isNull() && gWxLoading) {
    wxLoading(scr);
    return;
  }
  if (r.isNull()) {
    const Link l = linkState();
    wxLabel(scr, l != Link::Online ? linkText(l) : gWxError.isEmpty() ? "No weather data" : gWxError.c_str(),
            &lv_font_montserrat_28, grey, 16, 90);
    return;
  }
  JsonObjectConst now = r["now"];
  if (page == kWxOverview) {
    // Left: now (icon, temperature, condition), then today's max / min and
    // rain. Right: UV now, large in its colour, and today's UV max.
    // (Active alerts: the dashboard adds a strip along the bottom.)
    JsonObjectConst t = r["today"];
    wxIconImg(scr, wxIcon(now["c"] | 0, (now["d"] | 1) == 1), 10, 38);
    wxTemp(scr, now["t"] | 0, &lv_font_montserrat_48, white, 64, 34);
    lv_obj_t *cond = wxLabel(scr, wxText(now["c"] | 0), &lv_font_montserrat_20, white, 12, 92);
    lv_obj_set_width(cond, 160);
    lv_label_set_long_mode(cond, LV_LABEL_LONG_DOT);
    lv_obj_t *hi = wxTemp(scr, t["x"] | 0, &lv_font_montserrat_20, warm, 12, 120);
    lv_obj_update_layout(hi);
    lv_obj_t *sl = wxLabel(scr, "/", &lv_font_montserrat_20, grey, 12 + lv_obj_get_width(hi) + 12, 120);
    lv_obj_update_layout(sl);
    wxTemp(scr, t["n"] | 0, &lv_font_montserrat_20, cool, lv_obj_get_x(sl) + lv_obj_get_width(sl) + 6, 120);
    wxCaption(scr, "icon_ic_rain", (String(t["r"] | 0) + "% rain").c_str(), lv_palette_main(LV_PALETTE_BLUE), 12, 146);
    const float uv = r["uv"]["n"] | 0.0f, mx = r["uv"]["m"] | 0.0f;
    wxCaption(scr, "icon_ic_uv", "UV now", grey, 186, 36);
    wxLabel(scr, num1(uv), &lv_font_montserrat_48, uvColor(uv), 186, 58);
    wxLabel(scr, uvLevel(uv), &lv_font_montserrat_20, uvColor(uv), 186, 112);
    lv_obj_t *ml = wxLabel(scr, "Max", &lv_font_montserrat_20, grey, 186, 140);
    lv_obj_update_layout(ml);
    wxLabel(scr, num1(mx), &lv_font_montserrat_20, uvColor(mx), 186 + lv_obj_get_width(ml) + 8, 140);
  } else if (page == 0) {  // Now
    wxIconImg(scr, wxIcon(now["c"] | 0, (now["d"] | 1) == 1), 12, 58);
    wxTemp(scr, now["t"] | 0, &lv_font_montserrat_48, white, 70, 52);
    lv_obj_t *cond = wxLabel(scr, wxText(now["c"] | 0), &lv_font_montserrat_28, white, 12, 112);
    lv_obj_set_width(cond, 300);
    lv_label_set_long_mode(cond, LV_LABEL_LONG_DOT);
    lv_obj_t *fl = wxLabel(scr, "Feels", &lv_font_montserrat_20, grey, 12, 146);
    lv_obj_update_layout(fl);
    wxTemp(scr, now["f"] | 0, &lv_font_montserrat_20, grey, 12 + lv_obj_get_width(fl) + 8, 146);
    wxLabel(scr, String(LV_SYMBOL_TINT " ") + String(now["h"] | 0) + "%", &lv_font_montserrat_28, cool, 196, 54);
    wxCaption(scr, "icon_ic_wind", (String(now["w"] | 0) + " km/h").c_str(), white, 196, 92);
  } else if (page == 1) {  // Today: max / min
    // Three columns at the same size: Max, Min, Rain. The "%" is smaller so
    // "100%" still fits the last column.
    JsonObjectConst t = r["today"];
    wxCaption(scr, "icon_ic_tmax", "Max", grey, 12, 60);
    wxTemp(scr, t["x"] | 0, &lv_font_montserrat_48, warm, 12, 86);
    wxCaption(scr, "icon_ic_tmin", "Min", grey, 112, 60);
    wxTemp(scr, t["n"] | 0, &lv_font_montserrat_48, cool, 112, 86);
    wxCaption(scr, "icon_ic_rain", "Rain", grey, 210, 60);
    lv_obj_t *rain = wxLabel(scr, String(t["r"] | 0), &lv_font_montserrat_48, lv_palette_main(LV_PALETTE_BLUE), 210, 86);
    lv_obj_update_layout(rain);
    wxLabel(scr, "%", &lv_font_montserrat_28, lv_palette_main(LV_PALETTE_BLUE), 210 + lv_obj_get_width(rain) + 2, 100);
  } else if (page == 2) {  // UV
    const float uv = r["uv"]["n"] | 0.0f, mx = r["uv"]["m"] | 0.0f;
    wxCaption(scr, "icon_ic_uv", "Now", grey, 20, 56);
    wxLabel(scr, num1(uv), &lv_font_montserrat_48, uvColor(uv), 20, 78);
    wxLabel(scr, uvLevel(uv), &lv_font_montserrat_20, uvColor(uv), 20, 132);
    wxCaption(scr, "icon_ic_uv", "Max today", grey, 172, 56);
    wxLabel(scr, num1(mx), &lv_font_montserrat_48, uvColor(mx), 172, 78);
    wxLabel(scr, uvLevel(mx), &lv_font_montserrat_20, uvColor(mx), 172, 132);  // severity, like "Now"
  } else if (page == 3) {  // Sun
    const char *rise = r["sun"]["r"] | "--:--";
    const char *set = r["sun"]["s"] | "--:--";
    wxCaption(scr, "icon_ic_sunrise", "Sunrise", grey, 20, 56);
    wxLabel(scr, rise, &lv_font_montserrat_48, warm, 20, 78);
    wxCaption(scr, "icon_ic_sunset", "Sunset", grey, 172, 56);
    wxLabel(scr, set, &lv_font_montserrat_48, lv_palette_lighten(LV_PALETTE_DEEP_ORANGE, 1), 172, 78);
    const int len = minutesBetween(rise, set);
    if (len > 0) {
      // "Daylight" in grey, the duration highlighted.
      lv_obj_t *dl = wxLabel(scr, "Daylight", &lv_font_montserrat_20, grey, 20, 140);
      lv_obj_update_layout(dl);
      wxLabel(scr, String(len / 60) + " h " + String(len % 60) + " min", &lv_font_montserrat_20,
              lv_palette_main(LV_PALETTE_AMBER), 20 + lv_obj_get_width(dl) + 8, 140);
    }
  } else if (page == 4) {  // 3 days
    int i = 0;
    for (JsonArrayConst d : r["days"].as<JsonArrayConst>()) {
      const int32_t y = 52 + i * 40;
      wxLabel(scr, d[0] | "", &lv_font_montserrat_28, white, 12, y + 4);
      wxIconImg(scr, wxIcon(d[1] | 0, true), 104, y - 4, 171);  // 48 -> 32 px
      lv_obj_t *hi = wxTemp(scr, d[2] | 0, &lv_font_montserrat_28, warm, 150, y + 4);
      lv_obj_update_layout(hi);
      lv_obj_t *sl = wxLabel(scr, "/", &lv_font_montserrat_28, grey, 150 + lv_obj_get_width(hi) + 14, y + 4);
      lv_obj_update_layout(sl);
      wxTemp(scr, d[3] | 0, &lv_font_montserrat_28, cool, lv_obj_get_x(sl) + lv_obj_get_width(sl) + 6, y + 4);
      wxLabel(scr, String(d[4] | 0) + "%", &lv_font_montserrat_20, lv_palette_main(LV_PALETTE_BLUE), 266, y + 8);
      if (++i == 3) break;
    }
  } else {  // Alerts
    if (!configWeatherAlerts()) {
      wxLabel(scr, "Alerts are off", &lv_font_montserrat_28, grey, 16, 66);
      wxLabel(scr, "in this panel's config", &lv_font_montserrat_20, grey, 16, 104);
      return;
    }
    if (gAlerts.empty()) {
      wxLabel(scr, LV_SYMBOL_OK "  No alerts", &lv_font_montserrat_28, lv_palette_main(LV_PALETTE_GREEN), 16, 66);
      wxLabel(scr, String("for ") + (r["loc"] | "your area"), &lv_font_montserrat_20, grey, 16, 104);
      wxLabel(scr, "Source: SMN Argentina", &lv_font_montserrat_14, grey, 16, 150);
    }
    for (size_t i = 0; i < gAlerts.size() && i < 3; i++) {
      const WeatherAlert &a = gAlerts[i];
      lv_obj_t *row = lv_obj_create(scr);
      lv_obj_remove_style_all(row);
      lv_obj_set_pos(row, 6, 52 + i * 39);
      lv_obj_set_size(row, 308, 35);
      lv_obj_set_style_radius(row, 8, 0);
      lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
      lv_obj_set_style_bg_color(row, lv_color_hex(0x1C1C1C), 0);
      lv_obj_set_style_bg_color(row, lv_color_hex(0x3A3A3A), LV_STATE_PRESSED);
      lv_obj_set_style_border_side(row, LV_BORDER_SIDE_LEFT, 0);
      lv_obj_set_style_border_width(row, 6, 0);
      lv_obj_set_style_border_color(row, alertColor(a.level), 0);
      lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_add_flag(row, LV_OBJ_FLAG_GESTURE_BUBBLE);
      lv_obj_add_event_cb(row, onWxAlertTap, LV_EVENT_CLICKED,
                          reinterpret_cast<void *>(static_cast<intptr_t>(i)));
      lv_obj_t *l = lv_label_create(row);
      lv_label_set_text(l, (a.event + "  " + alertWhen(a)).c_str());
      lv_obj_set_width(l, 290);
      lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
      lv_obj_align(l, LV_ALIGN_LEFT_MID, 12, 0);
    }
  }
}

// One alert's headline and instructions, scrollable; any input closes.
void weatherAlertDetail(const WeatherAlert &a) {
  JsonDocument d;
  const bool ok = weatherAsk("weather-alert", a.id.c_str(), d);
  lv_obj_t *scr = uiBlankScreen("weather-alert");
  makePageHeader(scr, String(alertLevelName(a.level)) + " alert");
  lv_obj_t *box = lv_obj_create(scr);
  lv_obj_remove_style_all(box);
  lv_obj_set_pos(box, 8, 50);
  lv_obj_set_size(box, 304, 118);
  lv_obj_set_scroll_dir(box, LV_DIR_VER);
  lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *t = lv_label_create(box);
  lv_obj_set_width(t, 300);
  lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
  const String text = ok ? String(d["result"]["head"] | "") + "\n\n" + (d["result"]["text"] | "") +
                               "\n\nArea: " + (d["result"]["area"] | "")
                         : String(d["result"]["message"] | "Couldn't load the details");
  lv_label_set_text(t, text.c_str());
  lv_obj_set_style_text_color(t, lv_color_white(), 0);
  lv_obj_set_style_border_side(box, LV_BORDER_SIDE_LEFT, 0);
  Serial.printf("[Weather] alert %s details %s\n", a.id.c_str(), ok ? "shown" : "unavailable");
  takeSwipe();
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      if (takeSwipe()) {
        if (ev == InputEvent::EncoderCCW) return;  // swipe right: back
        continue;
      }
      lv_obj_scroll_by(box, 0, ev == InputEvent::EncoderCW ? -40 : 40, LV_ANIM_ON);  // knob scrolls
    } else if (ev == InputEvent::ShortcutPress) {
      inputInject(ev);
      return;
    } else if (ev != InputEvent::None) {
      return;
    }
    if (lv_display_get_inactive_time(nullptr) >= 60000) return;
    delay(5);
  }
}

void weatherScreen(int startPage) {
  JsonDocument d;
  // Loading page first: the answer can take a moment.
  lv_obj_t *scr = uiBlankScreen("weather");
  makePageHeader(scr, "Weather");
  if (netMqttIsConnected()) wxLoading(scr);
  displayTick();
  const bool ok = weatherAsk("weather", nullptr, d);
  JsonObjectConst r = ok ? d["result"].as<JsonObjectConst>() : JsonObjectConst();
  if (ok) setAlerts(r["alerts"].as<JsonArrayConst>());
  Serial.printf("[Weather] %s\n", ok ? (String(r["message"] | "") + ", alerts " + String(gAlerts.size())).c_str()
                                     : "no data");

  int page = startPage >= 0 && startPage < kWxPages ? startPage : 0;
  drawWeatherPage(r, page, LV_SCREEN_LOAD_ANIM_NONE);
  takeSwipe();
  gWxTappedAlert = -1;
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      const bool fwd = ev == InputEvent::EncoderCW;
      takeSwipe();
      if (!fwd && page == 0) return;  // swipe right / turn left on the first page: back
      page = (page + (fwd ? 1 : kWxPages - 1)) % kWxPages;
      drawWeatherPage(r, page, fwd ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT : LV_SCREEN_LOAD_ANIM_MOVE_RIGHT);
    } else if (ev == InputEvent::EncoderPressShort && page == kWxAlertsPage && !gAlerts.empty()) {
      const int i = gWxTappedAlert >= 0 ? gWxTappedAlert : 0;
      gWxTappedAlert = -1;
      if (i < (int)gAlerts.size()) weatherAlertDetail(gAlerts[i]);
      drawWeatherPage(r, page, LV_SCREEN_LOAD_ANIM_NONE);
    } else if (ev == InputEvent::ShortcutPress) {
      if (runShortcutHere()) drawWeatherPage(r, page, LV_SCREEN_LOAD_ANIM_NONE);
    } else if (ev != InputEvent::None && ev != InputEvent::EncoderPressShort) {
      return;  // back button / BOOT / swipe down
    }
    if (pollShortcutHere()) drawWeatherPage(r, page, LV_SCREEN_LOAD_ANIM_NONE);
    if (gAlertsChanged && page == kWxAlertsPage) {
      gAlertsChanged = false;
      drawWeatherPage(r, page, LV_SCREEN_LOAD_ANIM_NONE);
    }
    if (lv_display_get_inactive_time(nullptr) >= 60000) return;
    delay(5);
  }
}

// A new alert, announced over whatever is up. Any input closes it (OK, a tap
// or swipe anywhere, the knob, BOOT) and does only that: the input is used
// up here, and whatever follows within a moment (a touch's release, a
// bouncing BOOT) too, so BOOT doesn't also turn the dashboard's page.
void alertNotice(const WeatherAlert &a) {
  const UiView v = uiShow("weather-alert",
                          (String(alertLevelName(a.level)) + " weather alert\n" + a.event + "\n" + alertWhen(a)).c_str(),
                          LV_SYMBOL_WARNING, alertColor(a.level), {{"OK", InputEvent::EncoderPressShort}});
  uiSetContentAction(v, InputEvent::EncoderPressShort);
  lv_obj_add_event_cb(v.screen, [](lv_event_t *) { inputInject(InputEvent::EncoderPressShort); }, LV_EVENT_GESTURE,
                      nullptr);
  InputEvent ev;
  while ((ev = waitAny(60000)) == InputEvent::None) {
  }
  if (ev == InputEvent::ShortcutPress) return;  // closed, and the shortcut runs (waitAny queued it again)
  const uint32_t t0 = millis();
  while (millis() - t0 < 300) {
    appPump();
    const InputEvent late = inputPoll();
    if (late == InputEvent::ShortcutPress) {
      inputInject(late);
      break;
    }
    delay(5);
  }
  takeSwipe();
  gWxTappedAlert = -1;
  Serial.println("[Weather] alert notice closed");
}

// Home loop hook: announce new alerts (waking the screen).
bool pollWeatherAlerts() {
  bool redraw = false;
  if (gAlertsChanged) {
    gAlertsChanged = false;
    redraw = true;  // header badge
  }
  while (!gAlertPopups.empty()) {
    const String id = gAlertPopups.front();
    gAlertPopups.erase(gAlertPopups.begin());
    for (const WeatherAlert &a : gAlerts) {
      if (a.id != id) continue;
      displayNoteActivity();
      Serial.printf("[Weather] new alert: %s (%s)\n", a.event.c_str(), alertLevelName(a.level));
      alertNotice(a);
      redraw = true;
    }
  }
  return redraw;
}

// --- Device details (home header tap) ------------------------------------------------
//
// Full pages like the menu's: Connection (Wi-Fi, IP, signal, MQTT broker,
// Core version — asked from the Core when the page opens), Device (chip,
// memory, uptime, battery, firmware build) and Restart (a button, confirmed). Swipe left/right (or turn the
// encoder) to switch pages; back button, BOOT, swipe down, or swipe right /
// turn left on the first page closes; so does
// 30s without input. Values refresh every second.

constexpr uint32_t kDetailsIdleMs = 30000;
constexpr int kDetailsPages = 3;
constexpr int kRestartPage = 2;
constexpr int kDetailRows = 5;


// Battery: BAT_ADC on GPIO0 through a 200K/100K divider (VBAT = ADC x 3,
// Waveshare schematic). There is no battery-present signal: with no battery
// the charger (ETA6098) holds its battery pin near 4.2V, which reads exactly
// like a full one — so the top of the range is reported as "full or none".
String batteryText() {
  if (!BOARD_HAS_BATTERY_ADC) return "none";
  const uint32_t mv = analogReadMilliVolts(0) * 3;
  const String v = String(mv / 1000.0f, 2) + " V";
  if (mv < 2500) return "none";
  if (mv >= 4150) return v + " full/none";
  int pct = (int(mv) - 3300) * 100 / (4150 - 3300);
  pct = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
  return v + "  " + String(pct) + "%";
}

String uptimeText() {
  const uint32_t s = millis() / 1000;
  const uint32_t d = s / 86400, h = s / 3600 % 24, m = s / 60 % 60;
  if (d) return String(d) + "d " + String(h) + "h " + String(m) + "m";
  if (h) return String(h) + "h " + String(m) + "m";
  return String(m) + "m " + String(s % 60) + "s";
}

// One page: header (back + title + page dots) and kDetailRows label/value rows.
struct DetailsPage {
  lv_obj_t *values[kDetailRows] = {};
};

DetailsPage drawDetailsPage(int page, lv_screen_load_anim_t anim, int dot = -1, int dots = 0) {
  static const char *kTitles[kDetailsPages] = {"Connection", "Device", "Restart"};
  static const char *kLabels[kDetailsPages][kDetailRows] = {
      {"Wi-Fi", "IP", "Signal", "MQTT", "Core"},
      {"Chip", "Free RAM", "Uptime", "Battery", "Firmware"},
      {}};

  lv_obj_t *scr = uiBlankScreen("device-details", anim);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
  makePageHeader(scr, kTitles[page]);

  if (dots > 0) weatherPageDots(scr, dot, dots);  // the dashboard's dots instead
  for (int i = 0; i < kDetailsPages && dots <= 0; i++) {  // page dots, top-right
    lv_obj_t *d = lv_obj_create(scr);
    lv_obj_remove_style_all(d);
    lv_obj_set_size(d, 8, 8);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(d, i == page ? lv_color_white() : lv_palette_darken(LV_PALETTE_GREY, 2), 0);
    lv_obj_set_pos(d, 320 - 14 - (kDetailsPages - i) * 16 + 8, 22);
  }

  if (page == kRestartPage) {
    // One button; tapping it (or pushing the knob) asks first.
    lv_obj_t *hint = lv_label_create(scr);
    lv_label_set_text(hint, "Restarts the panel. Settings and the\nmenu are kept; it's back in ~10 s.");
    lv_obj_set_style_text_color(hint, lv_palette_main(LV_PALETTE_GREY), 0);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 44);
    lv_obj_t *btn = lv_obj_create(scr);
    lv_obj_remove_style_all(btn);
    lv_obj_set_size(btn, 200, 56);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, 0, 98);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, lv_palette_darken(LV_PALETTE_RED, 3), 0);
    lv_obj_set_style_bg_color(btn, lv_palette_main(LV_PALETTE_RED), LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, [](lv_event_t *) { inputInject(InputEvent::EncoderPressShort); }, LV_EVENT_SHORT_CLICKED,
                        nullptr);
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, LV_SYMBOL_REFRESH "  Restart");
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_obj_center(l);
    return {};
  }

  // Labels first, measured, so the value column starts past the widest one
  // ("Firmware") with a clear gap, whatever the font renders it at.
  lv_obj_t *labels[kDetailRows];
  int32_t labelW = 0;
  for (int i = 0; i < kDetailRows; i++) {
    labels[i] = lv_label_create(scr);
    lv_label_set_text(labels[i], kLabels[page][i]);
    lv_obj_set_style_text_color(labels[i], lv_palette_main(LV_PALETTE_GREY), 0);
    lv_obj_set_pos(labels[i], 12, 54 + i * 23);
    lv_obj_update_layout(labels[i]);
    labelW = std::max(labelW, lv_obj_get_width(labels[i]));
  }
  const int32_t valueX = 12 + labelW + 14;

  DetailsPage p;
  for (int i = 0; i < kDetailRows; i++) {
    lv_obj_t *v = lv_label_create(scr);
    lv_obj_set_width(v, 320 - valueX - 10);
    // Values that don't fit (a long Wi-Fi name, a broker hostname) scroll
    // slowly round; ones that fit stay still.
    lv_label_set_long_mode(v, LV_LABEL_LONG_SCROLL_CIRCULAR);
    // For scrolling labels anim_duration is a speed: 25 px/s, 1-20 s per pass.
    lv_obj_set_style_anim_duration(v, lv_anim_speed_clamped(25, 1000, 20000), 0);
    lv_obj_set_pos(v, valueX, 54 + i * 23);
    p.values[i] = v;
  }
  return p;
}

void setValue(lv_obj_t *l, const String &text, lv_color_t color = lv_color_white()) {
  // Re-setting the same text would restart a scrolling label every refresh.
  if (text != lv_label_get_text(l)) lv_label_set_text(l, text.c_str());
  lv_obj_set_style_text_color(l, color, 0);
}

void fillDetailsPage(int page, const DetailsPage &p, const String &coreText) {
  if (page == kRestartPage) return;
  const lv_color_t white = lv_color_white(), bad = lv_palette_main(LV_PALETTE_RED);
  if (page == 0) {
    const bool wifi = WiFi.status() == WL_CONNECTED;
    const bool mqtt = netMqttIsConnected();
    setValue(p.values[0], wifi ? WiFi.SSID() : String("not connected"), wifi ? white : bad);
    setValue(p.values[1], wifi ? WiFi.localIP().toString() : String("-"));
    setValue(p.values[2], wifi ? String(WiFi.RSSI()) + " dBm" : String("-"));
    setValue(p.values[3], appBrokerHost().isEmpty() ? String("-") : appBrokerHost(),
             mqtt ? lv_palette_main(LV_PALETTE_GREEN) : bad);
    setValue(p.values[4], coreText, mqtt ? white : bad);
  } else {
    setValue(p.values[0], String(ESP.getChipModel()) + ", " +
                              String(ESP.getFlashChipSize() / (1024 * 1024)) + " MB");
    setValue(p.values[1], String(ESP.getFreeHeap() / 1024) + " KB free");
    setValue(p.values[2], uptimeText());
    setValue(p.values[3], batteryText());
    setValue(p.values[4], __DATE__);
  }
}

void deviceDetailsScreen() {
  int page = 0;
  DetailsPage p = drawDetailsPage(page, LV_SCREEN_LOAD_ANIM_NONE);
  takeSwipe();

  // Ask the Core who it is.
  String coreText = netMqttIsConnected() ? "asking..." : "offline";
  String coreRequest;
  const uint32_t coreAskedAt = millis();
  if (netMqttIsConnected()) {
    JsonDocument node, spec;
    node["id"] = "core-info";
    spec["payload"]["taskId"] = "core-info";
    spec["qos"] = 1;
    spec["expectsResult"] = true;
    publishTask(node.as<JsonObjectConst>(), spec.as<JsonObjectConst>(), JsonObjectConst(), coreRequest);
  }

  Serial.println("[Details] swipe or +/- for pages; back, swipe down or 'b' closes");
  uint32_t lastRefresh = 0;
  while (true) {
    appPump();

    String reply;
    if (!coreRequest.isEmpty() && appTakeTaskResult(coreRequest, reply)) {
      coreRequest = "";
      JsonDocument r;
      deserializeJson(r, reply);
      coreText = String("v") + (r["result"]["version"] | "?");
      lastRefresh = 0;
      Serial.printf("[Details] Core %s | battery %s | up %s\n", coreText.c_str(),
                    batteryText().c_str(), uptimeText().c_str());
    } else if (!coreRequest.isEmpty() && millis() - coreAskedAt > kResultTimeoutMs) {
      coreRequest = "";
      coreText = "no reply";
      lastRefresh = 0;
    }

    if (lastRefresh == 0 || millis() - lastRefresh >= 1000) {
      lastRefresh = millis();
      fillDetailsPage(page, p, coreText);
    }

    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      const bool fwd = ev == InputEvent::EncoderCW;
      takeSwipe();
      if (!fwd && page == 0) return;  // swipe right / turn left on the first page: back
      page = (page + (fwd ? 1 : kDetailsPages - 1)) % kDetailsPages;
      p = drawDetailsPage(page, fwd ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT : LV_SCREEN_LOAD_ANIM_MOVE_RIGHT);
      lastRefresh = 0;
      Serial.printf("[Details] page %d/%d\n", page + 1, kDetailsPages);
    } else if (ev == InputEvent::EncoderPressShort && page == kRestartPage) {
      // The button (or the knob's push): ask, then restart.
      if (confirm("Restart the panel?", "Restart")) {
        uiShow("restarting", "Restarting...", LV_SYMBOL_REFRESH, lv_color_white());
        Serial.println("[Details] restart");
        for (int i = 0; i < 30; i++) {  // draw it, and let the log reach the console
          appPump();
          delay(10);
        }
        ESP.restart();
      }
      p = drawDetailsPage(page, LV_SCREEN_LOAD_ANIM_NONE);
      lastRefresh = 0;
    } else if (ev != InputEvent::None) {
      if (ev == InputEvent::ShortcutPress) inputInject(ev);  // close, then run it
      return;  // back button / BOOT / swipe down
    }
    if (lv_display_get_inactive_time(nullptr) >= kDetailsIdleMs) return;
    delay(5);
  }
}

// --- Navigation (§6.2 NAVIGATE) ------------------------------------------------
//
// Two items per page, one per screen half: big icon on top, label below.
// Touch: tap an item to open it, swipe left/right to page (pages slide),
// swipe down, swipe right on a folder's first page, or tap the "< Folder"
// header to go back. Encoder: turn moves a highlighted
// selection item by item, push opens it. BOOT = back. The root level is the
// home screen: it never closes, and its header shows the connection state
// (tap it for details).

void openNode(JsonObjectConst node, const String &path);

constexpr int32_t kW = 320;
constexpr int32_t kH = 172;
constexpr int32_t kHeaderH = 30;
constexpr int32_t kCellM = 4;

// Touch state for the current grid screen. A swipe starts with a press on a
// cell, so LVGL may still report a click on release; a detected gesture
// marks the press as used up.
int gTappedCell = -1;
bool gGestured = false;

void onCellPressed(lv_event_t *) { gGestured = false; }

// Swipes arrive as encoder turns (left = CW, right = CCW). Pages that treat
// a swipe differently from a real knob turn ask here; it also clears the flag.
bool takeSwipe() {
  const bool was = gGestured;
  gGestured = false;
  return was;
}

void onCellClicked(lv_event_t *e) {
  if (gGestured) return;
  gTappedCell = static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
  inputInject(InputEvent::EncoderPressShort);
}

void onGesture(lv_event_t *) {
  const lv_dir_t dir = lv_indev_get_gesture_dir(lv_indev_active());
  gGestured = true;
  if (dir == LV_DIR_LEFT) inputInject(InputEvent::EncoderCW);         // next page
  else if (dir == LV_DIR_RIGHT) inputInject(InputEvent::EncoderCCW);  // previous page
  else if (dir == LV_DIR_BOTTOM) {  // back
    gTouchBackAt = millis();
    inputInject(InputEvent::ButtonPressShort);
  }
  else return;
  lv_indev_wait_release(lv_indev_active());
}

void onHeaderClicked(lv_event_t *e) {
  inputInject(static_cast<InputEvent>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
}

bool isFolder(JsonObjectConst n) {
  return String(n["type"] | "") == "folder" && String(n["binding"] | "") != "message_inbox";
}


// With an alias, the header leads with it: "uv" when online (the green Wi-Fi
// says the rest), "uv - No MQTT" otherwise.
void showLinkState(lv_obj_t *label, Link l) {
  const String alias = settingsAlias();
  const char *state = linkText(l);
  const String text = String(l == Link::NoWifi ? LV_SYMBOL_WARNING : LV_SYMBOL_WIFI) + "  " +
                      (alias.isEmpty() ? String(state) : l == Link::Online ? alias : alias + " - " + state);
  if (!alias.isEmpty()) {
    lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);  // a long alias ends in "..."
    lv_obj_set_width(label, 150);  // leaves room for the alert badge
  }
  const lv_palette_t c = l == Link::Online ? LV_PALETTE_GREEN
                         : l == Link::NoServer || l == Link::NoCore ? LV_PALETTE_AMBER
                                               : LV_PALETTE_RED;
  lv_label_set_text(label, text.c_str());
  lv_obj_set_style_text_color(label, lv_palette_main(c), 0);
}

// Set by menuSetAlias() (end of file): the home header redraws.
bool gAliasChanged = false;

// --- Messages inbox (the "message_inbox" folder binding, §6.4) -------------------
// The Core keeps the messages (its own notices, e.g. the Pi reconnecting its
// Wi-Fi) and tells the panel the newest id; the tile shows how many arrived
// since the inbox was last opened. Opening it asks the Core for the list.
uint32_t gMsgLatest = 0;
bool gMsgChanged = false;  // the unread count changed: redraw the menu

uint32_t unreadMessages() {
  const uint32_t seen = settingsMessagesSeen();
  return gMsgLatest > seen ? gMsgLatest - seen : 0;
}

bool isInbox(JsonObjectConst n) { return String(n["binding"] | "") == "message_inbox"; }

// A blue count at a tile's top-right corner (a list row: its right end).
void drawUnreadBadge(lv_obj_t *cell, uint32_t n, bool row) {
  lv_obj_t *dot = lv_obj_create(cell);
  lv_obj_remove_style_all(dot);
  lv_obj_set_size(dot, 26, 26);
  lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(dot, lv_palette_main(LV_PALETTE_BLUE), 0);
  lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
  if (row) lv_obj_align(dot, LV_ALIGN_RIGHT_MID, -36, 0);
  else lv_obj_align(dot, LV_ALIGN_TOP_RIGHT, -6, 6);
  lv_obj_t *t = lv_label_create(dot);
  lv_label_set_text(t, n > 9 ? "9+" : String(n).c_str());
  lv_obj_set_style_text_font(t, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(t, lv_color_white(), 0);
  lv_obj_center(t);
}

// --- Connection screen ---------------------------------------------------------
//
// When the saved server stops answering for 20 s, the panel searches the
// network for nodrige (net.h, broker discovery). Meanwhile this screen says
// so: a spinner and a line each for Wi-Fi, MQTT (the broker) and
// the Core. It also comes up when the broker is reachable but the Core says
// it's down. Once everything is back it shows "Connected" briefly and closes;
// any input closes it sooner (the panel works offline), and then it stays
// away until the connection has been fine again and is lost again.
constexpr uint32_t kConnScreenAfterMs = 20000;
uint32_t gConnDismissed = 0;  // the outage (netOutageSince) the screen was closed for

bool connectionOk() { return linkState() == Link::Online; }

bool connectionScreenDue() {
  const uint32_t since = netOutageSince();
  if (!since || since == gConnDismissed) return false;
  return millis() - since >= kConnScreenAfterMs;
}

enum class ConnRow { Ok, Busy, Bad };

struct ConnUi {
  lv_obj_t *title = nullptr, *spinner = nullptr, *hint = nullptr;
  lv_obj_t *icon[3] = {}, *text[3] = {};
};

void connRow(ConnUi &u, int k, ConnRow st, const String &text) {
  lv_label_set_text(u.icon[k], st == ConnRow::Ok ? LV_SYMBOL_OK : st == ConnRow::Busy ? LV_SYMBOL_REFRESH : LV_SYMBOL_CLOSE);
  lv_obj_set_style_text_color(u.icon[k],
                              lv_palette_main(st == ConnRow::Ok     ? LV_PALETTE_GREEN
                                              : st == ConnRow::Busy ? LV_PALETTE_AMBER
                                                                    : LV_PALETTE_RED),
                              0);
  lv_label_set_text(u.text[k], text.c_str());
}

void connFill(ConnUi &u) {
  const NetSearch s = netSearchStatus();
  const bool wifi = netWifiConnected();
  const bool broker = s.phase == NetSearch::Connected;
  const CoreState core = netCoreState();
  const bool ok = wifi && broker && core != CoreState::Offline;

  lv_label_set_text(u.title, ok ? "Connected" : broker ? "Waiting for the Core" : "Searching for nodrige");
  if (ok) lv_obj_add_flag(u.spinner, LV_OBJ_FLAG_HIDDEN);
  else lv_obj_remove_flag(u.spinner, LV_OBJ_FLAG_HIDDEN);

  if (wifi) connRow(u, 0, ConnRow::Ok, "Wi-Fi: " + WiFi.localIP().toString());
  else connRow(u, 0, ConnRow::Busy, "Wi-Fi: reconnecting...");

  const String secs = String((s.nextSearchMs + 999) / 1000) + " s";
  if (!wifi) connRow(u, 1, ConnRow::Bad, "MQTT: needs Wi-Fi");
  else switch (s.phase) {
    case NetSearch::Connected: connRow(u, 1, ConnRow::Ok, "MQTT: " + s.host); break;
    case NetSearch::Saved:
      connRow(u, 1, ConnRow::Busy, "MQTT: " + s.savedHost + " not answering" + (s.nextSearchMs ? ", search in " + secs : ""));
      break;
    case NetSearch::Asking: connRow(u, 1, ConnRow::Busy, "MQTT: asking the network..."); break;
    case NetSearch::Scanning:
      connRow(u, 1, ConnRow::Busy,
              "MQTT: scanning the network " + String(s.scanTotal ? s.scanDone * 100 / s.scanTotal : 0) + "%");
      break;
    case NetSearch::Trying: connRow(u, 1, ConnRow::Busy, "MQTT: logging in at " + s.host); break;
    case NetSearch::Waiting:
      // The Core answered the search but its broker didn't: say so (the Core
      // runs, the broker beside it doesn't).
      if (!s.coreHost.isEmpty()) {
        connRow(u, 1, ConnRow::Bad, "MQTT: broker on " + s.coreHost + " not answering, again in " + secs);
        break;
      }
      connRow(u, 1, ConnRow::Bad,
              "MQTT: " + (s.lastOutcome.isEmpty()           ? String("not found")
                            : s.lastOutcome == "not answering" ? s.savedHost + " not answering"
                                                               : s.lastOutcome) +
                  ", again in " + secs);
      break;
    case NetSearch::None: connRow(u, 1, ConnRow::Bad, "MQTT: not set up"); break;
  }

  if (broker) {
    if (core == CoreState::Online) connRow(u, 2, ConnRow::Ok, "Core: online");
    else if (core == CoreState::Offline) connRow(u, 2, ConnRow::Bad, "Core: not running on " + s.host);
    else connRow(u, 2, ConnRow::Busy, "Core: waiting for it...");
  } else if (!s.coreHost.isEmpty()) {
    connRow(u, 2, ConnRow::Ok, "Core: answered from " + s.coreHost);
  } else if (s.phase == NetSearch::Asking) {
    connRow(u, 2, ConnRow::Busy, "Core: asking...");
  } else if (s.phase == NetSearch::Scanning || s.phase == NetSearch::Trying || s.phase == NetSearch::Waiting) {
    connRow(u, 2, ConnRow::Bad, "Core: no answer");
  } else {
    connRow(u, 2, ConnRow::Busy, "Core: needs MQTT");
  }
}

void connectionScreen() {
  Serial.println("[Menu] connection lost: showing the search for nodrige");
  lv_obj_t *scr = uiBlankScreen("connection", LV_SCREEN_LOAD_ANIM_FADE_IN);
  lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);  // a tap closes it, like a button
  lv_obj_add_event_cb(scr, onHeaderClicked, LV_EVENT_CLICKED,
                      reinterpret_cast<void *>(static_cast<intptr_t>(InputEvent::ButtonPressShort)));
  ConnUi u;
  u.title = lv_label_create(scr);
  lv_obj_set_style_text_font(u.title, &lv_font_montserrat_20, 0);
  lv_obj_set_style_text_color(u.title, lv_color_white(), 0);
  lv_obj_align(u.title, LV_ALIGN_TOP_MID, 0, 8);
  u.spinner = lv_spinner_create(scr);
  lv_obj_set_size(u.spinner, 44, 44);
  lv_obj_set_pos(u.spinner, 14, 58);
  lv_obj_remove_flag(u.spinner, LV_OBJ_FLAG_CLICKABLE);
  for (int k = 0; k < 3; k++) {
    u.icon[k] = lv_label_create(scr);
    lv_obj_set_pos(u.icon[k], 70, 44 + k * 32);
    u.text[k] = lv_label_create(scr);
    lv_obj_set_pos(u.text[k], 92, 44 + k * 32);
    lv_obj_set_width(u.text[k], 320 - 92 - 6);
    lv_label_set_long_mode(u.text[k], LV_LABEL_LONG_DOT);
    lv_obj_set_style_text_font(u.text[k], &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(u.text[k], lv_color_white(), 0);
  }
  u.hint = lv_label_create(scr);
  lv_label_set_text(u.hint, "Press a button to use the panel offline");
  lv_obj_set_style_text_font(u.hint, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(u.hint, lv_palette_main(LV_PALETTE_GREY), 0);
  lv_obj_align(u.hint, LV_ALIGN_BOTTOM_MID, 0, -6);
  connFill(u);

  uint32_t filledAt = millis(), okAt = 0;
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev != InputEvent::None && ev != InputEvent::SecondaryAction) {
      if (!okAt) {
        gConnDismissed = netOutageSince();
        Serial.println("[Menu] connection screen closed: continuing offline");
      }
      break;
    }
    if (millis() - filledAt >= 250) {
      connFill(u);
      filledAt = millis();
    }
    if (connectionOk()) {
      if (!okAt) {
        okAt = millis();
        connFill(u);
        lv_obj_add_flag(u.hint, LV_OBJ_FLAG_HIDDEN);
        Serial.println("[Menu] connected again");
      } else if (millis() - okAt >= 1500) {
        break;
      }
    } else {
      okAt = 0;
      lv_obj_remove_flag(u.hint, LV_OBJ_FLAG_HIDDEN);
    }
    delay(5);
  }
  displayNoteActivity();
}

// Tiles that need the Core (tasks, switches) are dimmed while it's unreachable.
bool needsCore(JsonObjectConst n) {
  const String t = n["type"] | "";
  return t == "task" || t == "switch" || t == "level";
}

// --- Player page -------------------------------------------------------------------
//
// A "player" item fills a whole page of its folder: what's playing, a
// progress bar, and prev / play-pause / next buttons. Its task
// (player.taskId, e.g. "spotify-player") gets { cmd } and replies with the
// player state: active, playing, song, by, device, progress, duration (ms),
// volume (null: the device has none). While the page is on screen the panel
// reads the state every 5 s; progress ticks locally in between.

bool isPlayer(JsonObjectConst n) { return String(n["type"] | "") == "player"; }

constexpr uint32_t kPlayerPollMs = 5000;
constexpr uint32_t kPlayerReplyMs = 6000;
constexpr uint32_t kPlayerNoteMs = 3000;

struct Player {
  String nodeId;  // whose state this is
  bool known = false, active = false, playing = false;
  String song, by, device;
  int volume = -1;                         // -1: no volume control
  int liked = -1;                          // the song in Liked Songs: 1 / 0, -1 unknown or can't be
  bool volDirty = false;                   // the knob moved it: send `volume` when free
  uint32_t volAt = 0;                      // when the knob last moved it
  uint32_t progress = 0, duration = 0, at = 0;  // progress (ms) as read at millis() `at`
  String note;                             // last error, shown for a moment
  uint32_t noteUntil = 0;
  String requestId;                        // reply being waited for
  uint32_t askedAt = 0;
} gPlayer;

struct PlayerUi {
  lv_obj_t *song = nullptr, *by = nullptr, *bar = nullptr, *time = nullptr, *total = nullptr, *play = nullptr;
  lv_obj_t *heart = nullptr;  // full-screen player only
  lv_obj_t *like = nullptr;  // its top-right heart button
} gPlayerUi;

// The full-screen player has no back button (swipe right or down, BOOT or a
// long push go back): the song title runs from the left edge to the heart.
constexpr int32_t kCornerY = 4, kSongX = 12, kSongRight = 58;



JsonDocument gPlayerNode;  // the node on screen (its id and task), for polling
const char *gPlayerCmd = nullptr;  // the button just tapped

void playerAsk(JsonObjectConst node, const char *cmd) {
  if (!netMqttIsConnected()) {
    gPlayer.note = "Offline";
    gPlayer.noteUntil = millis() + kPlayerNoteMs;
    return;
  }
  JsonDocument spec, extra;
  spec["payload"]["taskId"] = node["player"]["taskId"] | "";
  spec["qos"] = node["player"]["qos"] | 1;
  spec["expectsResult"] = true;
  extra["cmd"] = cmd;
  if (!strcmp(cmd, "volume")) extra["volume"] = gPlayer.volume;
  if (!strcmp(cmd, "like")) extra["state"] = gPlayer.liked == 1 ? "on" : "off";  // already flipped (playerCommand)
  String id;
  // The 5 s state reads stay out of the log (they'd crowd out everything
  // else in the console's log buffer); commands are logged.
  const bool poll = !strcmp(cmd, "state");
  if (publishTask(node, spec.as<JsonObjectConst>(), extra.as<JsonObjectConst>(), id, poll)) gPlayer.requestId = id;
  gPlayer.askedAt = millis();
}

uint32_t playerProgress() {
  if (!gPlayer.playing) return gPlayer.progress;
  const uint32_t p = gPlayer.progress + (millis() - gPlayer.at);
  return gPlayer.duration && p > gPlayer.duration ? gPlayer.duration : p;
}

String mmss(uint32_t ms) {
  const uint32_t s = ms / 1000;
  char b[12];
  snprintf(b, sizeof b, "%lu:%02lu", (unsigned long)(s / 60), (unsigned long)(s % 60));
  return b;
}

// Fills the on-screen player from gPlayer (no redraw).
void playerRefresh() {
  if (!gPlayerUi.song) return;
  const bool noting = !gPlayer.note.isEmpty() && (int32_t)(gPlayer.noteUntil - millis()) > 0;
  const char *song = !gPlayer.known ? "Loading..." : gPlayer.active ? gPlayer.song.c_str() : "Nothing playing";
  if (strcmp(lv_label_get_text(gPlayerUi.song), song) != 0) lv_label_set_text(gPlayerUi.song, song);
  String by = noting ? gPlayer.note
              : !gPlayer.known ? String("")
              : gPlayer.active ? gPlayer.by + (gPlayer.device.isEmpty() ? "" : "  -  " + gPlayer.device)
                               : String("Start Spotify on a device");
  if (strcmp(lv_label_get_text(gPlayerUi.by), by.c_str()) != 0) lv_label_set_text(gPlayerUi.by, by.c_str());
  lv_obj_set_style_text_color(gPlayerUi.by, noting ? lv_palette_main(LV_PALETTE_AMBER) : lv_palette_main(LV_PALETTE_GREY), 0);
  const uint32_t p = playerProgress();
  const bool timed = gPlayer.active && gPlayer.duration;
  lv_bar_set_value(gPlayerUi.bar, timed ? (int32_t)((uint64_t)p * 1000 / gPlayer.duration) : 0, LV_ANIM_OFF);
  lv_label_set_text(gPlayerUi.time, timed ? mmss(p).c_str() : "");
  lv_label_set_text(gPlayerUi.total, timed ? mmss(gPlayer.duration).c_str() : "");
  lv_label_set_text(gPlayerUi.play, gPlayer.playing ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY);
  if (gPlayerUi.heart) {
    // Red when the song is in Liked Songs, grey when not, faint when it
    // can't be liked (or isn't known yet).
    const bool can = gPlayer.active && gPlayer.liked >= 0;
    lv_obj_set_style_image_recolor(gPlayerUi.heart,
                                   gPlayer.liked == 1 ? lv_color_hex(kLikedRed) : lv_color_hex(kUnlikedGrey), 0);
    lv_obj_set_style_image_opa(gPlayerUi.heart, can ? LV_OPA_COVER : LV_OPA_30, 0);
  }
}

// The player's heart -> the Liked switches (tiles and rows), saved only when
// it changed. -1: unknown, nothing to say.
void syncLikeSwitches(int liked) {
  static int synced = -1;
  if (liked < 0 || liked == synced) return;
  synced = liked;
  std::function<void(JsonArrayConst)> walk = [&](JsonArrayConst nodes) {
    for (JsonObjectConst n : nodes) {
      if (isLikeSwitch(n) && switchState(n) != (liked == 1)) {
        setSwitchState(n["id"] | "?", liked == 1);
        Serial.printf("[Switch] %s -> %s (the player's heart)\n", n["id"] | "?", liked ? "on" : "off");
      }
      walk(n["children"].as<JsonArrayConst>());
    }
  };
  walk(configMenu());
}

// A Liked switch was flipped: the heart follows (the next state read confirms).
void playerLikedFromSwitch(bool on) {
  if (!gPlayer.active) return;
  gPlayer.liked = on ? 1 : 0;
  syncLikeSwitches(gPlayer.liked);
}

// The knob on a full-screen player: the volume, 5 % a detent, shown at once
// and sent (coalesced) by pollPlayer.
void playerKnob(bool up) {
  if (!gPlayer.active || gPlayer.volume < 0) {
    // Spotify can't set this device's volume (a phone): the phone's own
    // volume keys over the panel's Bluetooth link, one phone step a detent.
    // The phone never says its level, so the one shown is an estimate.
    if (phoneHidConnected()) {
      gPhoneStep = std::max(0, std::min(kPhoneSteps, gPhoneStep + (up ? 1 : -1)));
      gPhoneVolume = gPhoneStep * 100 / kPhoneSteps;
      phoneHidVolumeSteps(up ? 1 : -1);
      gPlayer.note = String("Phone volume ") + (up ? "+" : "-") + "  (~" + gPhoneVolume + "%)";
      gPlayer.noteUntil = millis() + 1500;
      Serial.printf("[Player] phone volume %s\n", up ? "up" : "down");
    } else {
      gPlayer.note = gPlayer.active ? String("No volume control: pair '") + phoneHidName() + "' on the phone"
                                    : String("Nothing playing");
      gPlayer.noteUntil = millis() + kPlayerNoteMs;
    }
    playerRefresh();
    return;
  }
  gPlayer.volume = std::max(0, std::min(100, gPlayer.volume + (up ? 5 : -5)));
  gPlayer.volDirty = true;
  gPlayer.volAt = millis();
  gPlayer.note = "Volume " + String(gPlayer.volume) + "%";
  gPlayer.noteUntil = millis() + 1500;
  playerRefresh();
}

// Grid loop hook while a player page is on screen: replies, polling, ticking.
void pollPlayer() {
  if (!gPlayerUi.song) return;
  JsonObjectConst node = gPlayerNode.as<JsonObjectConst>();
  String json;
  if (!gPlayer.requestId.isEmpty() && appTakeTaskResult(gPlayer.requestId, json)) {
    gPlayer.requestId = "";
    JsonDocument d;
    deserializeJson(d, json);
    JsonObjectConst r = d["result"];
    if (String(r["status"] | "") != "ok") {
      gPlayer.note = r["message"] | "Player error";
      gPlayer.noteUntil = millis() + kPlayerNoteMs;
      gPlayer.known = true;
    } else {
      gPlayer.known = true;
      gPlayer.active = r["active"] | false;
      gPlayer.playing = r["playing"] | false;
      gPlayer.song = r["song"] | "";
      gPlayer.by = r["by"] | "";
      gPlayer.device = r["device"] | "";
      // While the knob is turning, its level wins over the replies.
      if (!gPlayer.volDirty && millis() - gPlayer.volAt > 2000) {
        gPlayer.volume = r["volume"].is<int>() ? r["volume"].as<int>() : -1;
      }
      gPlayer.liked = r["liked"].is<bool>() ? (r["liked"].as<bool>() ? 1 : 0) : -1;
      syncLikeSwitches(gPlayer.liked);
      gPlayer.progress = r["progress"] | 0;
      gPlayer.duration = r["duration"] | 0;
      gPlayer.at = millis();
      const String msg = r["message"] | "";
      if (msg.startsWith("Volume") || msg.indexOf("no volume") >= 0) {
        gPlayer.note = msg;
        gPlayer.noteUntil = millis() + kPlayerNoteMs;
      }
    }
  } else if (!gPlayer.requestId.isEmpty() && millis() - gPlayer.askedAt > kPlayerReplyMs) {
    gPlayer.requestId = "";
    gPlayer.note = "No reply from the server";
    gPlayer.noteUntil = millis() + kPlayerNoteMs;
  }
  if (gPlayer.volDirty && gPlayer.requestId.isEmpty() && millis() - gPlayer.volAt >= 150) {
    gPlayer.volDirty = false;
    playerAsk(node, "volume");
  }
  if (gPlayer.requestId.isEmpty()) {
    const bool ended = gPlayer.playing && gPlayer.duration && playerProgress() >= gPlayer.duration &&
                       millis() - gPlayer.askedAt > 1500;
    if (millis() - gPlayer.askedAt >= kPlayerPollMs || ended) playerAsk(node, "state");
  }
  static uint32_t lastTick = 0;
  if (millis() - lastTick >= 250) {
    lastTick = millis();
    playerRefresh();
  }
}

// A button on the player: run its command (via the grid loop, like a tap).
void onPlayerButton(lv_event_t *e) {
  if (gGestured) return;
  gPlayerCmd = static_cast<const char *>(lv_event_get_user_data(e));
  gTappedCell = 0x7fff;  // marks a touch; the loop knows which item from the page
  inputInject(InputEvent::EncoderPressShort);
}

// Runs a player command now, showing its likely effect until the reply.
void playerCommand(JsonObjectConst node, const char *cmd) {
  Serial.printf("[Player] %s\n", cmd);
  if (!strcmp(cmd, "toggle") && gPlayer.active) {
    gPlayer.progress = playerProgress();
    gPlayer.at = millis();
    gPlayer.playing = !gPlayer.playing;
  }
  if (!strcmp(cmd, "like")) {
    if (gPlayer.liked < 0) {  // nothing that can be liked
      gPlayer.note = gPlayer.active ? "This can't be liked" : "Nothing playing";
      gPlayer.noteUntil = millis() + kPlayerNoteMs;
      playerRefresh();
      return;
    }
    gPlayer.liked = gPlayer.liked == 1 ? 0 : 1;
    syncLikeSwitches(gPlayer.liked);
  }
  playerAsk(node, cmd);
  playerRefresh();
}

// Player layout, straight on the screen (no card), under the 30px header:
//   song      33..63   28px, scrolls when long
//   artist    66..83   14px grey: "Artist - Device", or a note in amber
//   progress  86..100  elapsed | full-width bar | length
//   buttons  110..166  prev | play/pause | next
// full: the player's own page (menu, or opened from a list): no header, a
// back button top-left and the like heart top-right, the song between them:
//   back | song (scrolls) | heart   6..42
//   artist / note                   50..67
//   progress                        72..86
//   buttons                        100..164
void drawPlayer(lv_obj_t *scr, JsonObjectConst node, bool selected, bool full = false) {
  if (gPlayer.nodeId != String(node["id"] | "")) {
    gPlayer = {};
    gPlayer.nodeId = node["id"] | "";
  }
  gPlayerNode.set(node);
  const bool dimmed = !netMqttIsConnected();
  const lv_color_t grey = lv_palette_main(LV_PALETTE_GREY);
  (void)selected;  // the knob's push plays/pauses; nothing else to highlight

  gPlayerUi.song = lv_label_create(scr);
  lv_obj_set_style_text_font(gPlayerUi.song, &lv_font_montserrat_28, 0);
  lv_obj_set_style_text_color(gPlayerUi.song, dimmed ? lv_palette_darken(LV_PALETTE_GREY, 2) : lv_color_white(), 0);
  lv_obj_set_width(gPlayerUi.song, full ? kW - kSongX - kSongRight : kW - 24);
  lv_label_set_long_mode(gPlayerUi.song, LV_LABEL_LONG_SCROLL_CIRCULAR);
  lv_obj_set_style_anim_duration(gPlayerUi.song, lv_anim_speed_clamped(30, 1000, 20000), 0);
  lv_label_set_text(gPlayerUi.song, "");
  lv_obj_set_pos(gPlayerUi.song, 12, full ? 9 : 33);
  const int32_t dy = full ? -16 : 0;  // the rows below, moved up into the header's space

  if (full) {
    // The heart: a 48 x 40 target with some room around it.
    auto corner = [&](int32_t x) {
      lv_obj_t *b = lv_obj_create(scr);
      lv_obj_remove_style_all(b);
      lv_obj_set_size(b, 48, 40);
      lv_obj_set_pos(b, x, kCornerY);
      lv_obj_add_flag(b, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_set_ext_click_area(b, 6);
      lv_obj_set_style_radius(b, 10, 0);
      lv_obj_set_style_bg_color(b, lv_color_hex(0x3A3A3A), LV_STATE_PRESSED);
      lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_STATE_PRESSED);
      lv_obj_add_event_cb(b, onCellPressed, LV_EVENT_PRESSED, nullptr);
      return b;
    };
    lv_obj_t *like = corner(kW - 52);
    lv_obj_add_event_cb(like, onPlayerButton, LV_EVENT_CLICKED, const_cast<char *>("like"));
    if (const lv_image_dsc_t *img = iconImage("icon_heart")) {
      gPlayerUi.heart = lv_image_create(like);
      lv_image_set_src(gPlayerUi.heart, img);
      lv_image_set_scale(gPlayerUi.heart, 112);  // 64 -> 28 px
      lv_obj_set_size(gPlayerUi.heart, 28, 28);
      lv_image_set_inner_align(gPlayerUi.heart, LV_IMAGE_ALIGN_CENTER);
      lv_obj_set_style_image_recolor_opa(gPlayerUi.heart, LV_OPA_COVER, 0);
      lv_obj_remove_flag(gPlayerUi.heart, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_center(gPlayerUi.heart);
    }
    gPlayerUi.like = like;
  }

  gPlayerUi.by = lv_label_create(scr);
  lv_obj_set_style_text_font(gPlayerUi.by, &lv_font_montserrat_14, 0);
  lv_obj_set_width(gPlayerUi.by, kW - 24);
  lv_label_set_long_mode(gPlayerUi.by, LV_LABEL_LONG_SCROLL_CIRCULAR);  // one line, scrolls when long
  lv_obj_set_style_anim_duration(gPlayerUi.by, lv_anim_speed_clamped(30, 1000, 20000), 0);
  lv_label_set_text(gPlayerUi.by, "");
  lv_obj_set_pos(gPlayerUi.by, 12, 66 + dy);

  gPlayerUi.time = lv_label_create(scr);  // elapsed, left of the bar
  lv_obj_set_style_text_font(gPlayerUi.time, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(gPlayerUi.time, grey, 0);
  lv_obj_set_width(gPlayerUi.time, 40);
  lv_label_set_text(gPlayerUi.time, "");
  lv_obj_set_pos(gPlayerUi.time, 12, 86 + dy);

  gPlayerUi.total = lv_label_create(scr);  // length, right of the bar
  lv_obj_set_style_text_font(gPlayerUi.total, &lv_font_montserrat_14, 0);
  lv_obj_set_style_text_color(gPlayerUi.total, grey, 0);
  lv_obj_set_width(gPlayerUi.total, 40);
  lv_obj_set_style_text_align(gPlayerUi.total, LV_TEXT_ALIGN_RIGHT, 0);
  lv_label_set_text(gPlayerUi.total, "");
  lv_obj_set_pos(gPlayerUi.total, kW - 12 - 40, 86 + dy);

  gPlayerUi.bar = lv_bar_create(scr);
  lv_obj_set_size(gPlayerUi.bar, kW - 2 * 58, 4);
  lv_obj_set_pos(gPlayerUi.bar, 58, 93 + dy);
  lv_bar_set_range(gPlayerUi.bar, 0, 1000);
  lv_obj_set_style_bg_color(gPlayerUi.bar, lv_color_hex(0x3A3A3A), 0);
  lv_obj_set_style_bg_opa(gPlayerUi.bar, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(gPlayerUi.bar, lv_palette_main(LV_PALETTE_GREEN), LV_PART_INDICATOR);

  // prev | play/pause | next, centred, pill-shaped.
  struct Btn { const char *cmd, *sym; int32_t w; };
  static const Btn kBtns[] = {{"prev", LV_SYMBOL_PREV, 84}, {"toggle", LV_SYMBOL_PLAY, 104}, {"next", LV_SYMBOL_NEXT, 84}};
  const int32_t kGap = 12, kTop = full ? 100 : 110, kBtnH = full ? 62 : 56;
  int32_t x = (kW - (84 + 104 + 84 + 2 * kGap)) / 2;
  for (const Btn &b : kBtns) {
    lv_obj_t *btn = lv_obj_create(scr);
    lv_obj_remove_style_all(btn);
    lv_obj_set_pos(btn, x, kTop);
    lv_obj_set_size(btn, b.w, kBtnH);
    x += b.w + kGap;
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    const bool main = !strcmp(b.cmd, "toggle");
    lv_obj_set_style_bg_color(btn, main ? lv_palette_darken(LV_PALETTE_GREEN, 2) : lv_color_hex(0x1C1C1C), 0);
    lv_obj_set_style_bg_color(btn, main ? lv_palette_main(LV_PALETTE_GREEN) : lv_color_hex(0x3A3A3A), LV_STATE_PRESSED);
    lv_obj_add_event_cb(btn, onCellPressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(btn, onPlayerButton, LV_EVENT_CLICKED, const_cast<char *>(b.cmd));
    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, b.sym);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_28, 0);
    // Play/pause: the side buttons inverted, their dark grey on the green;
    // prev / next: light grey, quieter than the play button.
    lv_obj_set_style_text_color(l, dimmed ? lv_palette_darken(LV_PALETTE_GREY, 2)
                                   : main ? lv_color_hex(0x1C1C1C) : lv_color_hex(0xB4B4B4), 0);
    lv_obj_center(l);
    if (main) gPlayerUi.play = l;
  }
  playerRefresh();
}

// Which items each page shows: two per page, except a player, which takes
// a page of its own.
struct PageSpan {
  size_t start, count;
};

std::vector<PageSpan> pageSpans(JsonArrayConst nodes) {
  std::vector<PageSpan> out;
  const size_t n = nodes.size();
  for (size_t i = 0; i < n;) {
    size_t c = 1;
    if (!isPlayer(nodes[i]) && i + 1 < n && !isPlayer(nodes[i + 1])) c = 2;
    out.push_back({i, c});
    i += c;
  }
  if (out.empty()) out.push_back({0, 0});
  return out;
}

size_t pageOf(const std::vector<PageSpan> &spans, size_t idx) {
  for (size_t p = 0; p < spans.size(); p++) {
    if (idx < spans[p].start + spans[p].count) return p;
  }
  return 0;
}

struct Grid {
  lv_obj_t *status = nullptr;  // root only: connection label
};

bool gAlertBadgeTapped = false;  // the home header's alert badge was tapped
std::vector<int> activeAlerts();  // Dashboard section, below

// The alert badge: one alert opens its details; more open the Weather
// screen's Alerts page, where each can be tapped.
void openAlertsFromBadge() {
  const std::vector<int> act = activeAlerts();
  Serial.printf("[Menu] alert badge: %u active alert(s)\n", (unsigned)act.size());
  if (act.size() == 1) {
    const WeatherAlert a = gAlerts[act[0]];
    weatherAlertDetail(a);
  } else if (!act.empty()) {
    weatherScreen(kWxAlertsPage);
  }
}

// --- List navigation --------------------------------------------------------------
//
// A menu level as a scrolling list, one row per item, using the whole screen:
// the header (connection state on home, "< Folder" elsewhere) is the first
// row and scrolls away with the rest. Used for folders of local actions only
// (Settings) and, with the config's "navigation": "list" or Settings >
// Navigation, for every level. Same input as tiles: the knob moves the
// highlight, its push or a tap opens; back, BOOT, a swipe right or down close.

bool isSettingsFolder(JsonArrayConst children) {
  if (children.size() == 0) return false;
  for (JsonObjectConst c : children) {
    if (String(c["type"] | "") != "action") return false;
  }
  return true;
}

// What a row shows on the right: the setting's value, or "" (a chevron).
String settingValue(JsonObjectConst n) {
  const String a = n["action"] | "";
  if (a == "screenBrightness") return String(settingsBrightness()) + "%";
  if (a == "screenDim") return timeoutText(settingsDimAfterSec());
  if (a == "screenOff") return timeoutText(settingsOffAfterSec());
  if (a == "switchSync") return timeoutText(settingsSwitchSyncSec());
  if (a == "navigation") {
    const uint8_t nav = settingsNavigation();
    return (nav == kNavConfig ? configListNavigation() : nav == kNavList) ? "List" : "Tiles";
  }
  if (a == "startView") return startViewText();
  if (a == "shortcut") {
    const String id = settingsShortcut();
    if (id.isEmpty()) return "None";
    JsonObjectConst t = findNode(configMenu(), id);
    return t.isNull() ? String("None") : String(t["label"] | id.c_str());
  }
  return "";
}

// In a list, an item's "listView": "card" keeps it a tile, two to a page as
// in tiles navigation (a player alone, its whole page); "row" makes it a
// list row. Players are cards unless set otherwise, everything else rows.
// Runs of rows share a list page.
bool cardInList(JsonObjectConst n) {
  const String v = n["listView"] | "";
  return v == "card" || (isPlayer(n) && v != "row");
}

std::vector<PageSpan> listSpans(JsonArrayConst nodes) {
  std::vector<PageSpan> out;
  const size_t n = nodes.size();
  for (size_t i = 0; i < n;) {
    size_t c = 1;
    if (cardInList(nodes[i])) {
      if (!isPlayer(nodes[i]) && i + 1 < n && cardInList(nodes[i + 1]) && !isPlayer(nodes[i + 1])) c = 2;
    } else {
      while (i + c < n && !cardInList(nodes[i + c])) c++;
    }
    out.push_back({i, c});
    i += c;
  }
  if (out.empty()) out.push_back({0, 0});
  return out;
}

bool listNavFor(JsonArrayConst nodes, bool root) {
  if (!root && isSettingsFolder(nodes)) return true;
  const uint8_t nav = settingsNavigation();
  if (nav != kNavConfig) return nav == kNavList;
  return configListNavigation();
}

constexpr int32_t kListRowH = 44;
lv_obj_t *gList = nullptr;  // the list on screen (null once deleted)
int32_t gListY = 0;         // its scroll position, kept across redraws of the same level

void drawList(JsonArrayConst nodes, const PageSpan &span, size_t page, size_t pages, int selected, const String &title,
              bool root, lv_screen_load_anim_t anim) {
  gPlayerUi = {};
  lv_obj_t *scr = uiBlankScreen(root ? "home" : "menu", anim);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
  lv_obj_t *list = lv_obj_create(scr);
  lv_obj_remove_style_all(list);
  lv_obj_set_size(list, kW, kH);
  lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
  lv_obj_set_style_pad_row(list, 4, 0);
  lv_obj_set_style_pad_hor(list, 6, 0);
  lv_obj_set_style_pad_bottom(list, 6, 0);
  lv_obj_set_scroll_dir(list, LV_DIR_VER);
  lv_obj_set_scrollbar_mode(list, LV_SCROLLBAR_MODE_ACTIVE);
  gList = list;
  lv_obj_add_event_cb(list, [](lv_event_t *) { gList = nullptr; }, LV_EVENT_DELETE, nullptr);

  // First row: the header. Home: connection state (tap: device details) and
  // the alert badge; a folder: "< Title" (tap: back).
  lv_obj_t *hdr = lv_obj_create(list);
  lv_obj_remove_style_all(hdr);
  lv_obj_set_size(hdr, kW - 12, 36);
  lv_obj_add_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_remove_flag(hdr, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_set_style_radius(hdr, 8, 0);
  lv_obj_set_style_bg_color(hdr, lv_palette_main(LV_PALETTE_GREY), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(hdr, LV_OPA_30, LV_STATE_PRESSED);
  lv_obj_add_event_cb(hdr, onCellPressed, LV_EVENT_PRESSED, nullptr);
  lv_obj_add_event_cb(hdr, [](lv_event_t *e) {
    if (gGestured) return;
    inputInject(static_cast<InputEvent>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e))));
  }, LV_EVENT_CLICKED,
                      reinterpret_cast<void *>(static_cast<intptr_t>(root ? InputEvent::SecondaryAction
                                                                          : InputEvent::ButtonPressShort)));
  lv_obj_t *ht = lv_label_create(hdr);
  if (root) {
    showLinkState(ht, linkState());
    int maxLv = 0;
    if (const int na = activeAlertCount(&maxLv)) {
      lv_obj_t *pill = lv_obj_create(hdr);
      lv_obj_remove_style_all(pill);
      lv_obj_set_size(pill, 60, 36);
      lv_obj_align(pill, LV_ALIGN_RIGHT_MID, 0, 0);
      lv_obj_set_style_radius(pill, 8, 0);
      lv_obj_set_style_bg_color(pill, alertColor(maxLv), LV_STATE_PRESSED);
      lv_obj_set_style_bg_opa(pill, LV_OPA_30, LV_STATE_PRESSED);
      lv_obj_add_flag(pill, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_set_ext_click_area(pill, 6);
      lv_obj_add_event_cb(pill, [](lv_event_t *) {
        if (!gGestured) gAlertBadgeTapped = true;
      }, LV_EVENT_CLICKED, nullptr);
      lv_obj_t *b = lv_label_create(pill);
      lv_label_set_text(b, (String(LV_SYMBOL_WARNING " ") + na).c_str());
      lv_obj_set_style_text_color(b, alertColor(maxLv), 0);
      lv_obj_center(b);
    }
  } else {
    lv_label_set_text(ht, (String(LV_SYMBOL_LEFT "  ") + title).c_str());
    lv_obj_set_style_text_font(ht, &lv_font_montserrat_20, 0);
    lv_obj_set_width(ht, kW - 40);
    lv_label_set_long_mode(ht, LV_LABEL_LONG_DOT);
  }
  lv_obj_align(ht, LV_ALIGN_LEFT_MID, 8, 0);
  // More than one page (a player has its own): page dots, left of the badge.
  if (pages > 1) {
    constexpr int32_t kDot = 7, kGap = 6;
    const int32_t right = root && activeAlertCount() ? 66 : 8;
    for (size_t i = 0; i < pages; i++) {
      lv_obj_t *d = lv_obj_create(hdr);
      lv_obj_remove_style_all(d);
      lv_obj_set_size(d, kDot, kDot);
      lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
      lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
      lv_obj_set_style_bg_color(d, i == page ? lv_color_white() : lv_palette_darken(LV_PALETTE_GREY, 2), 0);
      lv_obj_align(d, LV_ALIGN_RIGHT_MID, -(right + (int32_t)(pages - 1 - i) * (kDot + kGap)), 0);
    }
    if (!root) lv_obj_set_width(ht, kW - 60 - pages * 13);
  }

  const lv_color_t dimGrey = lv_palette_darken(LV_PALETTE_GREY, 2);
  lv_obj_t *selRow = nullptr;
  for (size_t k = span.start; k < span.start + span.count; k++) {
    JsonObjectConst node = nodes[k];
    const String type = node["type"] | "";
    const bool isSwitch = type == "switch";
    const bool on = isSwitch && switchState(node);
    const bool dimmed = needsCore(node) && !netMqttIsConnected();
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, kW - 12, kListRowH);
    lv_obj_remove_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(row, 10, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
    const bool scene = sceneActive(node);  // the scene the lights are in right now
    lv_obj_set_style_bg_color(row, scene ? lv_color_hex(0x5A4300) : lv_color_hex(0x1C1C1C), 0);
    lv_obj_set_style_bg_color(row, scene ? lv_color_hex(0x7A5C00) : lv_color_hex(0x3A3A3A), LV_STATE_PRESSED);
    if (static_cast<int>(k) == selected) {
      lv_obj_set_style_border_width(row, 2, 0);
      lv_obj_set_style_border_color(row, lv_palette_main(LV_PALETTE_BLUE), 0);
      selRow = row;
    }
    lv_obj_add_event_cb(row, onCellPressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(row, onCellClicked, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(k)));

    // Icon: the config's artwork at 32 px, else its symbol; switches lit
    // amber when on, everything grey when it needs the Core and it's away.
    const lv_color_t iconColor = dimmed      ? dimGrey
                                 : !isSwitch ? lv_color_white()
                                 : on        ? (isLikeSwitch(node) ? lv_color_hex(kLikedRed) : lv_palette_main(LV_PALETTE_AMBER))
                                 : isLikeSwitch(node) ? lv_color_hex(kUnlikedGrey)
                                             : lv_palette_darken(LV_PALETTE_GREY, 1);
    if (const lv_image_dsc_t *art = iconImage(node["icon"] | "")) {
      lv_obj_t *icon = lv_image_create(row);
      lv_image_set_src(icon, art);
      lv_image_set_scale(icon, 128);  // 64 -> 32 px
      lv_obj_set_size(icon, 32, 32);
      lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CENTER);
      if (isSwitch || dimmed) {
        lv_obj_set_style_image_recolor(icon, iconColor, 0);
        lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);
      }
      lv_obj_align(icon, LV_ALIGN_LEFT_MID, 8, 0);
    } else {
      lv_obj_t *icon = lv_label_create(row);
      lv_label_set_text(icon, nodeSymbol(node));
      lv_obj_set_style_text_font(icon, &lv_font_montserrat_20, 0);
      lv_obj_set_style_text_color(icon, dimmed || isSwitch ? iconColor : lv_palette_main(LV_PALETTE_GREY), 0);
      lv_obj_align(icon, LV_ALIGN_LEFT_MID, 14, 0);
    }

    // Right: a switch's toggle, a setting's value, or a chevron for what
    // opens a page; tasks keep their status badge there.
    lv_obj_t *right = nullptr;
    const String value = type == "action" ? settingValue(node) : String("");
    if (isSwitch && !isLikeSwitch(node)) {  // the like switch is just its heart
      right = lv_switch_create(row);
      lv_obj_set_size(right, 44, 22);
      lv_obj_remove_flag(right, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_set_style_bg_color(right, lv_palette_main(LV_PALETTE_AMBER), LV_PART_INDICATOR | LV_STATE_CHECKED);
      if (on) lv_obj_add_state(right, LV_STATE_CHECKED);
      if (dimmed) lv_obj_add_state(right, LV_STATE_DISABLED);
    } else if (!value.isEmpty()) {
      right = lv_label_create(row);
      lv_label_set_text(right, value.c_str());
      lv_obj_set_style_text_color(right, lv_palette_lighten(LV_PALETTE_BLUE, 2), 0);
      lv_obj_set_style_text_font(right, &lv_font_montserrat_20, 0);
      lv_label_set_long_mode(right, LV_LABEL_LONG_DOT);
      lv_obj_set_style_max_width(right, 120, 0);
      lv_obj_set_height(right, lv_font_get_line_height(&lv_font_montserrat_20));  // one line, "..." past it
    } else if (type != "task") {
      right = lv_label_create(row);
      lv_label_set_text(right, LV_SYMBOL_RIGHT);
      lv_obj_set_style_text_color(right, dimGrey, 0);
    }
    if (right) lv_obj_align(right, LV_ALIGN_RIGHT_MID, -12, 0);
    if (const TaskBadge *b = badgeFor(node["id"] | "")) {
      drawBadge(row, *b);
      lv_obj_align(lv_obj_get_child(row, -1), LV_ALIGN_RIGHT_MID, -10, 0);
    }
    if (isInbox(node) && unreadMessages()) drawUnreadBadge(row, unreadMessages(), true);

    lv_obj_t *name = lv_label_create(row);
    lv_label_set_text(name, node["label"] | "?");
    lv_obj_set_style_text_font(name, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(name, dimmed ? dimGrey : lv_color_white(), 0);
    lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
    int32_t rightW = 36;
    if (right) {
      lv_obj_update_layout(right);
      rightW = lv_obj_get_width(right) + 24;
    }
    lv_obj_set_width(name, kW - 12 - 52 - rightW);
    lv_obj_align(name, LV_ALIGN_LEFT_MID, 52, 0);
  }

  lv_obj_update_layout(list);
  lv_obj_scroll_to_y(list, gListY, LV_ANIM_OFF);
  if (selRow) lv_obj_scroll_to_view(selRow, LV_ANIM_OFF);
}

// A player item shown as a row in a list ("listView": "row"), opened: the
// same full-screen player as its page. The knob is the volume, its push
// plays / pauses; back, a long push or a swipe right close it.
void playerScreen(JsonObjectConst node) {
  lv_obj_t *scr = uiBlankScreen("player", LV_SCREEN_LOAD_ANIM_MOVE_LEFT);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
  drawPlayer(scr, node, false, true);
  playerRefresh();
  takeSwipe();
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderPressShort) {
      playerCommand(node, gPlayerCmd ? gPlayerCmd : "like");  // the knob's push: like / unlike
      gPlayerCmd = nullptr;
    } else if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      if (takeSwipe()) {
        if (ev == InputEvent::EncoderCCW) break;  // swipe right: back
      } else {
        playerKnob(ev == InputEvent::EncoderCW);  // the knob: volume
      }
    } else if (ev == InputEvent::EncoderPressLong) {
      break;  // a long push: back (the knob's turn is the volume here)
    } else if (ev == InputEvent::ShortcutPress) {
      if (runShortcutHere()) {  // a dialog replaced the player: open it again
        gPlayerUi = {};
        playerScreen(node);
        return;
      }
    } else if (ev != InputEvent::None && ev != InputEvent::SecondaryAction) {
      break;  // back, BOOT, swipe down
    }
    if (pollShortcutHere()) {
      gPlayerUi = {};
      playerScreen(node);
      return;
    }
    pollPlayer();
    if (dashboardDue()) break;
    delay(5);
  }
  gPlayerUi = {};
}

Grid drawGrid(JsonArrayConst nodes, const std::vector<PageSpan> &spans, size_t page, int selected,
              const String &title, bool root, lv_screen_load_anim_t anim) {
  const size_t pages = spans.size();
  const PageSpan span = spans[page];
  Grid g;
  gPlayerUi = {};
  lv_obj_t *scr = uiBlankScreen(root ? "home" : "menu", anim);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);

  // A player's page is all player: no header (it has its own back button).
  if (span.count == 1 && isPlayer(nodes[span.start])) {
    drawPlayer(scr, nodes[span.start], static_cast<int>(span.start) == selected, true);
    return g;
  }

  // Header: connection state (root) or "< Folder" (back), page dots right.
  lv_obj_t *hdr = lv_obj_create(scr);
  lv_obj_remove_style_all(hdr);
  lv_obj_set_pos(hdr, 0, 0);
  lv_obj_set_size(hdr, 200, kHeaderH);
  lv_obj_add_flag(hdr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_set_style_bg_color(hdr, lv_palette_main(LV_PALETTE_GREY), LV_STATE_PRESSED);
  lv_obj_set_style_bg_opa(hdr, LV_OPA_30, LV_STATE_PRESSED);
  lv_obj_set_style_radius(hdr, 8, 0);
  lv_obj_add_event_cb(hdr, onHeaderClicked, LV_EVENT_CLICKED,
                      reinterpret_cast<void *>(static_cast<intptr_t>(
                          root ? InputEvent::SecondaryAction : InputEvent::ButtonPressShort)));
  lv_obj_t *ht = lv_label_create(hdr);
  if (root) {
    showLinkState(ht, linkState());
    g.status = ht;
    int maxLv = 0;
    if (const int n = activeAlertCount(&maxLv)) {
      // Weather alert badge: its own tap target (a pill with some room
      // around it), opening the alert, or the Alerts page if there are more.
      lv_obj_t *pill = lv_obj_create(hdr);
      lv_obj_remove_style_all(pill);
      lv_obj_set_size(pill, 60, kHeaderH);
      lv_obj_align(pill, LV_ALIGN_RIGHT_MID, 0, 0);
      lv_obj_set_style_radius(pill, 8, 0);
      lv_obj_set_style_bg_color(pill, alertColor(maxLv), LV_STATE_PRESSED);
      lv_obj_set_style_bg_opa(pill, LV_OPA_30, LV_STATE_PRESSED);
      lv_obj_add_flag(pill, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_set_ext_click_area(pill, 8);
      lv_obj_add_event_cb(pill, [](lv_event_t *) {
        if (!gGestured) gAlertBadgeTapped = true;
      }, LV_EVENT_CLICKED, nullptr);
      lv_obj_t *b = lv_label_create(pill);
      lv_label_set_text(b, (String(LV_SYMBOL_WARNING " ") + n).c_str());
      lv_obj_set_style_text_color(b, alertColor(maxLv), 0);
      lv_obj_center(b);
    }
  } else {
    lv_label_set_text(ht, (String(LV_SYMBOL_LEFT "  ") + title).c_str());
    lv_obj_set_width(ht, 190);
    lv_label_set_long_mode(ht, LV_LABEL_LONG_DOT);
  }
  lv_obj_align(ht, LV_ALIGN_LEFT_MID, 8, 0);

  if (pages > 1) {
    constexpr int32_t kDot = 7, kGap = 6;
    for (size_t i = 0; i < pages; i++) {
      lv_obj_t *d = lv_obj_create(scr);
      lv_obj_remove_style_all(d);
      lv_obj_set_size(d, kDot, kDot);
      lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
      lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
      lv_obj_set_style_bg_color(d, i == page ? lv_color_white() : lv_palette_darken(LV_PALETTE_GREY, 2), 0);
      lv_obj_set_pos(d, kW - 10 - (pages - i) * (kDot + kGap) + kGap, (kHeaderH - kDot) / 2);
    }
  }

  // The two cells.
  const int32_t cellW = kW / 2 - 2 * kCellM;
  const int32_t cellH = kH - kHeaderH - kCellM;
  for (size_t c = 0; c < span.count; c++) {
    const size_t idx = span.start + c;
    JsonObjectConst node = nodes[idx];
    lv_obj_t *cell = lv_obj_create(scr);
    lv_obj_remove_style_all(cell);
    lv_obj_set_pos(cell, c * (kW / 2) + kCellM, kHeaderH);
    lv_obj_set_size(cell, cellW, cellH);
    lv_obj_remove_flag(cell, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(cell, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_radius(cell, 12, 0);
    lv_obj_set_style_bg_opa(cell, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(cell, lv_color_hex(0x1C1C1C), 0);
    lv_obj_set_style_bg_color(cell, lv_color_hex(0x3A3A3A), LV_STATE_PRESSED);
    if (sceneActive(node)) {  // the scene the lights are in right now
      lv_obj_set_style_bg_color(cell, lv_color_hex(0x5A4300), 0);
      lv_obj_set_style_bg_color(cell, lv_color_hex(0x7A5C00), LV_STATE_PRESSED);
    }
    if (static_cast<int>(idx) == selected) {
      lv_obj_set_style_border_width(cell, 2, 0);
      lv_obj_set_style_border_color(cell, lv_palette_main(LV_PALETTE_BLUE), 0);
    }
    lv_obj_add_event_cb(cell, onCellPressed, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(cell, onCellClicked, LV_EVENT_CLICKED,
                        reinterpret_cast<void *>(static_cast<intptr_t>(idx)));

    // Switches: icon lit amber when on, dimmed when off, and a toggle under
    // the label. To give the toggle clear space (12px above, 8px below) the
    // icon draws at 48px instead of 64 and the label keeps to one line:
    //   icon 8..56 | label 64..~94 | gap | toggle 106..130 | 8px
    // The Spotify like switch is just its heart (full size, red when liked,
    // grey when not), no toggle.
    const bool likeTile = isLikeSwitch(node);
    const bool isSwitch = String(node["type"] | "") == "switch";
    const bool on = isSwitch && switchState(node);
    const bool withToggle = isSwitch && !likeTile;
    const bool dimmed = needsCore(node) && !netMqttIsConnected();
    const lv_color_t dimGrey = lv_palette_darken(LV_PALETTE_GREY, 2);
    const int32_t top = withToggle ? 0 : 12;  // switch: 64px box, art drawn at 48 inside it
    const lv_color_t iconColor = dimmed    ? dimGrey
                                 : !isSwitch ? lv_color_white()
                                 : on        ? (likeTile ? lv_color_hex(kLikedRed) : lv_palette_main(LV_PALETTE_AMBER))
                                 : likeTile  ? lv_color_hex(kUnlikedGrey)
                                             : lv_palette_darken(LV_PALETTE_GREY, 1);

    // Config icon artwork (64px, §12) when it exists, else a 48px symbol in
    // the same 64px slot so labels line up across cells.
    const lv_image_dsc_t *art = iconImage(node["icon"] | "");
    lv_obj_t *icon;
    if (art) {
      icon = lv_image_create(cell);
      lv_image_set_src(icon, art);
      if (withToggle) lv_image_set_scale(icon, 192);  // 75%: 64 -> 48px, centred in its 64px box
      if (isSwitch || dimmed) {
        lv_obj_set_style_image_recolor(icon, iconColor, 0);
        lv_obj_set_style_image_recolor_opa(icon, LV_OPA_COVER, 0);
      }
      lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, top);
    } else {
      icon = lv_label_create(cell);
      lv_label_set_text(icon, nodeSymbol(node));
      lv_obj_set_style_text_font(icon, &lv_font_montserrat_48, 0);
      lv_obj_set_style_text_color(icon, iconColor, 0);
      lv_obj_align(icon, LV_ALIGN_TOP_MID, 0, withToggle ? 4 : top + 6);
    }

    if (withToggle) {
      // Display only: taps land on the cell, which toggles it.
      lv_obj_t *toggle = lv_switch_create(cell);
      lv_obj_set_size(toggle, 48, 24);
      lv_obj_remove_flag(toggle, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_add_flag(toggle, LV_OBJ_FLAG_EVENT_BUBBLE);
      lv_obj_set_style_bg_color(toggle, lv_palette_main(LV_PALETTE_AMBER),
                                LV_PART_INDICATOR | LV_STATE_CHECKED);
      if (on) lv_obj_add_state(toggle, LV_STATE_CHECKED);
      if (dimmed) lv_obj_add_state(toggle, LV_STATE_DISABLED);
      lv_obj_align(toggle, LV_ALIGN_BOTTOM_MID, 0, -8);
    }

    const String label = node["label"] | "?";
    lv_obj_t *name = lv_label_create(cell);
    lv_label_set_text(name, label.c_str());
    // Short labels at 28px; longer ones at 20px over up to two lines.
    const bool big = label.length() <= 9;
    lv_obj_set_style_text_font(name, big ? &lv_font_montserrat_28 : &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
    if (dimmed) lv_obj_set_style_text_color(name, dimGrey, 0);
    lv_obj_set_width(name, cellW - 12);
    if (!big) {
      lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
      lv_obj_set_height(name, (withToggle ? 1 : 2) * lv_font_get_line_height(&lv_font_montserrat_20));
    }
    lv_obj_align(name, LV_ALIGN_TOP_MID, 0, withToggle ? 64 : top + 64 + 8);

    if (const TaskBadge *b = badgeFor(node["id"] | "")) drawBadge(cell, *b);
    if (isInbox(node) && unreadMessages()) drawUnreadBadge(cell, unreadMessages(), false);
  }
  return g;
}

// Shows one level until the user backs out. The root level never returns.
void showLevel(JsonArrayConst nodes, const String &title, bool root) {
  const size_t n = nodes.size();
  if (n == 0 && !root) {
    notice("menu-empty", title + "\n(empty)", LV_SYMBOL_DIRECTORY, lv_color_white());
    return;
  }

  int selected = -1;  // encoder highlight; touch use leaves it off
  // How the next redraw arrives: entering a folder slides in from the right,
  // paging slides with the swipe, coming back from a folder slides from the left.
  lv_screen_load_anim_t anim = root ? LV_SCREEN_LOAD_ANIM_NONE : LV_SCREEN_LOAD_ANIM_MOVE_LEFT;
  // Tiles (two per page) or a list (one page), decided again on every
  // redraw: Settings > Navigation may change it while a folder is open.
  bool list = listNavFor(nodes, root);
  std::vector<PageSpan> spans = list ? listSpans(nodes) : pageSpans(nodes);
  size_t pages = spans.size();
  int32_t listY = 0;  // this level's list scroll position
  // The page on screen is a player's: the knob is its volume there.
  size_t page = 0;
  auto playerPage = [&]() {
    return page < spans.size() && spans[page].count == 1 && n && isPlayer(nodes[spans[page].start]) &&
           (!list || cardInList(nodes[spans[page].start]));
  };
  // In a list, the page on screen is tiles (card items), not rows.
  auto cardPage = [&]() { return n && page < spans.size() && cardInList(nodes[spans[page].start]); };
  // Opening a page with scene tiles: ask the Core which scene is active.
  for (JsonObjectConst node : nodes) {
    if (!String(node["task"]["payload"]["tuyaScene"] | "").isEmpty()) {
      requestSceneState();
      break;
    }
  }
  bool redraw = true;
  Link drawnLink = linkState();
  while (true) {
    gTappedCell = -1;
    gGestured = false;
    if (redraw) {
      noteVisibleLevel(nodes, title);
      if (listNavFor(nodes, root) != list) {
        list = !list;
        spans = list ? listSpans(nodes) : pageSpans(nodes);
        pages = spans.size();
        page = 0;
        selected = -1;
        listY = 0;
      }
      if (list && !cardPage()) {
        gListY = listY;
        drawList(nodes, spans[page], page, pages, selected, title, root, anim);
      } else {
        drawGrid(nodes, spans, page, selected, title, root, anim);
      }
      anim = LV_SCREEN_LOAD_ANIM_NONE;
      if (n == 0) uiShow("home-empty", "No menu items\nin the active config", LV_SYMBOL_LIST);
      drawnLink = linkState();
    }
    redraw = true;

    InputEvent ev = InputEvent::None;
    while (ev == InputEvent::None) {
      appPump();
      ev = inputPoll();
      if (ev == InputEvent::None) {
        const bool switchUndone = pollSwitchReply();
        const bool tasks = pollTileTasks();
        const bool synced = pollSwitchSync();
        pollShortcutPill();
        pollPlayer();
        if (pollWeatherAlerts()) break;  // new alert shown / badge changed: redraw
        if (pollSceneState() || tasks || switchUndone || synced) break;  // a tile changed: redraw
      }
      if (gAlertBadgeTapped) {
        gAlertBadgeTapped = false;
        openAlertsFromBadge();
        break;  // back on the menu: redraw it
      }
      if (gAliasChanged) {
        gAliasChanged = false;
        break;  // redraw the header
      }
      if (gMsgChanged) {
        gMsgChanged = false;
        break;  // redraw: the Messages tile's unread count
      }
      // Dashboard mode: after 30 s idle (or at boot / when switched on) the
      // dashboard takes over; folders close back to the top first.
      if (dashboardDue()) {
        if (!root) return;
        dashboardScreen(true);
        break;  // back on the menu: redraw it
      }
      if (connectionScreenDue()) {
        connectionScreen();
        break;  // redraw the menu
      }
      if (linkState() != drawnLink) {
        Serial.printf("[Menu] link: %s\n", linkText(linkState()));
        break;  // redraw: header text, and remote tiles dim or light up
      }
      delay(5);
    }
    if (list && gList) listY = lv_obj_get_scroll_y(gList);  // kept across the redraw
    const bool touched = gTappedCell >= 0;
    switch (ev) {
      case InputEvent::EncoderCW:
      case InputEvent::EncoderCCW: {
        if (n == 0) break;
        const bool fwd = ev == InputEvent::EncoderCW;
        if (!gGestured && playerPage()) {  // a player's page: the knob is its volume
          playerKnob(fwd);
          redraw = false;
          break;
        }
        if (gGestured) {  // swipe: whole page
          if (!fwd && page == 0 && !root) {
            // Swiping right on a folder's first page backs out, like a
            // back gesture, instead of wrapping to its last page.
            Serial.println("[Menu] swipe -> back");
            return;
          }
          page = fwd ? (page + 1) % pages : (page + pages - 1) % pages;
          selected = -1;
          if (pages > 1) anim = fwd ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT : LV_SCREEN_LOAD_ANIM_MOVE_RIGHT;
          Serial.printf("[Menu] swipe -> page %u/%u\n", page + 1, pages);
        } else {          // encoder: item by item
          // Turning left past the first item backs out of a folder, like
          // the swipe does (home has nowhere to go back to: it wraps).
          if (!fwd && !root && (selected == 0 || (selected < 0 && page == 0))) {
            Serial.println("[Menu] encoder -> back");
            return;
          }
          const size_t before = page;
          selected = selected < 0 ? static_cast<int>(spans[page].start)
                                  : (fwd ? (selected + 1) % n : (selected + n - 1) % n);
          page = pageOf(spans, selected);
          if (page != before) anim = fwd ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT : LV_SCREEN_LOAD_ANIM_MOVE_RIGHT;
        }
        break;
      }
      case InputEvent::EncoderPressShort: {
        if (n == 0) break;
        const PageSpan &sp = spans[page];
        if (playerPage()) {
          // Player: a button runs its command; the knob's push plays/pauses.
          // It updates in place, without a redraw.
          // The knob's push likes / unlikes the song (play / pause is its button).
          playerCommand(nodes[sp.start], touched && gPlayerCmd ? gPlayerCmd : "like");
          gPlayerCmd = nullptr;
          redraw = false;
          break;
        }
        const int idx = touched ? gTappedCell : (selected >= 0 ? selected : static_cast<int>(sp.start));
        if (!touched) selected = idx;
        openNode(nodes[idx], title);  // then redraw this level
        if (isFolder(nodes[idx])) anim = LV_SCREEN_LOAD_ANIM_MOVE_RIGHT;  // back from it
        break;
      }
      case InputEvent::ButtonPressShort:
      case InputEvent::ButtonPressLong:
        if (!root) return;
        if (dashboardMode() && !touchBackJustNow()) {
          gDashboardEnter = true;  // BOOT on the menu: back to the dashboard
          break;
        }
        if (page != 0) anim = LV_SCREEN_LOAD_ANIM_MOVE_RIGHT;
        page = 0;  // home: back = first page (or the top of the list)
        selected = -1;
        listY = 0;
        break;
      case InputEvent::EncoderPressLong:
        // On a player's page (where turning is the volume): the next page.
        if (playerPage() && pages > 1) {
          page = (page + 1) % pages;
          selected = static_cast<int>(spans[page].start);
          anim = LV_SCREEN_LOAD_ANIM_MOVE_LEFT;
        } else {
          redraw = false;
        }
        break;
      case InputEvent::SecondaryAction:
        if (root) deviceDetailsScreen();
        break;
      case InputEvent::ShortcutPress:
        runShortcut();  // then redraw this level (a switch may have flipped)
        break;
      default:
        break;
    }
  }
}

// Asks the Core a task as if from item `nodeId` and waits for the answer
// (pumping the app). True on an "ok" reply.
bool coreAsk(const char *nodeId, const char *taskId, uint32_t id, JsonDocument &out, uint32_t waitMs = 8000) {
  if (!netMqttIsConnected()) return false;
  JsonDocument node, spec, extra;
  node["id"] = nodeId;
  spec["payload"]["taskId"] = taskId;
  spec["qos"] = 1;
  spec["expectsResult"] = true;
  if (id) extra["id"] = id;
  String requestId, json;
  if (!publishTask(node.as<JsonObjectConst>(), spec.as<JsonObjectConst>(), extra.as<JsonObjectConst>(), requestId))
    return false;
  const uint32_t start = millis();
  while (millis() - start < waitMs) {
    appPump();
    if (appTakeTaskResult(requestId, json)) {
      out.clear();
      deserializeJson(out, json);
      return String(out["result"]["status"] | "") == "ok";
    }
    delay(5);
  }
  return false;
}

// One message, full text; the knob or a drag scrolls. Back, a push or BOOT
// return to the list.
void messageScreen(uint32_t id) {
  JsonDocument d;
  lv_obj_t *scr = uiBlankScreen("message");
  makePageHeader(scr, "Message");
  wxLoading(scr);
  displayTick();
  const bool ok = coreAsk("messages", "message", id, d);
  scr = uiBlankScreen("message");
  makePageHeader(scr, ok ? String(d["result"]["ti"] | "Message") : String("Message"));
  lv_obj_t *box = lv_obj_create(scr);
  lv_obj_remove_style_all(box);
  lv_obj_set_pos(box, 8, 50);
  lv_obj_set_size(box, 304, 118);
  lv_obj_set_scroll_dir(box, LV_DIR_VER);
  lv_obj_add_flag(box, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_t *t = lv_label_create(box);
  lv_obj_set_width(t, 300);
  lv_label_set_long_mode(t, LV_LABEL_LONG_WRAP);
  const String ago = d["result"]["ago"] | "";
  const String text = ok ? String(d["result"]["tx"] | "") + "\n\n" + (ago == "now" ? String("Just now") : ago + " ago")
                         : String(d["result"]["message"] | "Couldn't load the message");
  lv_label_set_text(t, text.c_str());
  lv_obj_set_style_text_color(t, lv_color_white(), 0);
  Serial.printf("[Inbox] message %u %s\n", (unsigned)id, ok ? "shown" : "unavailable");
  takeSwipe();
  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      if (takeSwipe()) {
        if (ev == InputEvent::EncoderCCW) return;  // swipe right: back
        continue;
      }
      lv_obj_scroll_by(box, 0, ev == InputEvent::EncoderCW ? -40 : 40, LV_ANIM_ON);  // knob scrolls
    } else if (ev == InputEvent::ShortcutPress) {
      inputInject(ev);
      return;
    } else if (ev != InputEvent::None) {
      return;
    }
    if (lv_display_get_inactive_time(nullptr) >= 60000) return;
    delay(5);
  }
}

// The inbox: newest first, unread ones marked; picking one shows it, then
// the list again. Opening it marks everything read.
void inboxScreen(const String &title) {
  while (true) {
    lv_obj_t *scr = uiBlankScreen("inbox");
    makePageHeader(scr, title);
    if (netMqttIsConnected()) wxLoading(scr);
    displayTick();
    JsonDocument d;
    if (!coreAsk("messages", "messages", 0, d)) {
      notice("inbox", title + (netMqttIsConnected() ? "\nCouldn't load messages" : "\nNot connected"),
             LV_SYMBOL_ENVELOPE, lv_color_white());
      return;
    }
    JsonArrayConst items = d["result"]["items"].as<JsonArrayConst>();
    const uint32_t last = d["result"]["last"] | 0;
    const uint32_t seenBefore = settingsMessagesSeen();
    gMsgLatest = last;
    settingsSetMessagesSeen(last);
    gMsgChanged = true;
    if (items.size() == 0) {
      notice("inbox", title + "\nNo messages", LV_SYMBOL_ENVELOPE, lv_color_white());
      return;
    }
    std::vector<String> texts;
    std::vector<uint32_t> ids;
    for (JsonObjectConst m : items) {
      const uint32_t id = m["id"] | 0;
      String t = id > seenBefore ? LV_SYMBOL_BULLET " " : "";
      if (String(m["lv"] | "") == "w") t += LV_SYMBOL_WARNING " ";
      t += String(m["ti"] | "") + "  " + (m["ago"] | "");
      texts.push_back(t);
      ids.push_back(id);
    }
    const int pick = pickScreen(title, "Inbox", texts, -1);
    if (pick < 0) return;
    messageScreen(ids[pick]);
  }
}

void openNode(JsonObjectConst node, const String &path) {
  const String type = node["type"] | "";
  const String label = node["label"] | "";
  Serial.println("[Menu] open " + String(node["id"] | "?") + " (" + type + ")");
  if ((type == "task" || type == "switch" || type == "action") && !confirmNode(node)) return;
  if (type == "task") {
    startTileTask(node);
  } else if (type == "switch") {
    toggleSwitch(node);
  } else if (type == "action") {
    runAction(node);
  } else if (type == "level") {
    levelScreen(node);
  } else if (type == "player") {
    playerScreen(node);  // from a list (tiles show the player in place)
  } else if (type == "folder") {
    if (isInbox(node)) {
      inboxScreen(label);
    } else {
      showLevel(node["children"].as<JsonArrayConst>(), label, false);
    }
  }
}


// --- Dashboard ------------------------------------------------------------------------
//
// The config's "dashboard" pages, one after another, each for its "seconds":
// weather pages (including the Overview), a player or level item (read-only
// here), and the device details pages. Data is re-read when a page comes up
// if it's older than refreshMinutes, and while a single page stays up.
//
// Two ways in: the "dashboard" action (back closes it), or dashboard mode, a
// config setting ("enabled"): the panel then boots into it and returns to it
// after 30 s without input. BOOT steps to the next page; holding BOOT opens
// the menu (or closes it), as do back and a swipe down; BOOT on the menu
// goes back to the dashboard. The encoder (or a swipe) steps pages too.
// "autoRotate": false leaves page changes to those. The screen stays on.

bool gDashboardEnter = false;            // dashboard mode: enter at the next chance
bool gDashHideHeader = false;           // this dashboard's hideHeader
constexpr uint32_t kDashboardIdleMs = 30000;

// Dashboard mode: the config's dashboard says "enabled": true.
bool dashboardMode() { return configDashboard()["enabled"] | false; }

bool dashboardDue() {
  if (!dashboardMode()) return false;
  return gDashboardEnter || lv_display_get_inactive_time(nullptr) >= kDashboardIdleMs;
}

// A read that failed (no server then) is tried again soon once the link is
// back, not only at the next refresh: otherwise "No MQTT" stays up for
// the whole refresh time after the panel has reconnected.
constexpr uint32_t kDashRetryMs = 10000;
constexpr int kDashLoadingTries = 9;  // ~90 s of retries before "No weather data"
bool dashRetryDue(bool ok, uint32_t at) {
  return !ok && linkState() == Link::Online && (!at || millis() - at >= kDashRetryMs);
}

struct DashState {
  JsonDocument wx;           // last weather snapshot ({} until read)
  bool wxOk = false;         // wx holds a snapshot
  uint32_t wxAt = 0;         // millis() of the last read (or failed one), 0 = never
  String wxPending;          // requestId of the read on its way ("" = none)
  uint32_t wxAskedAt = 0;
  int wxFails = 0;           // failed reads in a row while there's no data yet
  String wxError;            // the Core's message for the last failed read
  DetailsPage details;       // device pages: value labels
  int detailsPage = -1;
  uint32_t detailsAt = 0;
  bool level = false;        // a level page is up (gLvl in use)
  uint32_t levelAt = 0;
  int total = 0;             // pages shown: the config's, then one per active alert
  std::vector<int> alerts;   // those alerts (indexes in gAlerts), in page order
  int alertK = -1;           // the alert whose page is up (index in gAlerts), -1 = none
  std::vector<std::pair<String, String>> heads;  // alert id -> headline ("" = couldn't read it)
  String headPending, headFor;                   // the headline read on its way, and for which alert
  uint32_t headAskedAt = 0;
};

// The active alerts' indexes in gAlerts, worst first.
std::vector<int> activeAlerts() {
  std::vector<int> v;
  if (!configWeatherAlerts()) return v;
  for (size_t k = 0; k < gAlerts.size(); k++) {
    if ((int32_t)(millis() - gAlerts[k].endsAt) < 0) v.push_back((int)k);
  }
  std::stable_sort(v.begin(), v.end(), [](int x, int y) { return gAlerts[x].level > gAlerts[y].level; });
  return v;
}

const String *dashHead(const DashState &st, const String &id) {
  for (const auto &h : st.heads) {
    if (h.first == id) return &h.second;
  }
  return nullptr;
}

// The Alerts page's headlines (task "weather-alert"), one read at a time,
// while any alert is active. True when one arrived (redraw the page).
bool dashPollHeads(DashState &st) {
  if (!st.headPending.isEmpty()) {
    String json;
    String head;
    if (appTakeTaskResult(st.headPending, json)) {
      JsonDocument d;
      deserializeJson(d, json);
      if (String(d["result"]["status"] | "") == "ok") head = d["result"]["head"] | "";
    } else if (millis() - st.headAskedAt < kWeatherWaitMs) {
      return false;
    }
    st.heads.push_back({st.headFor, head});
    Serial.printf("[Dashboard] alert %s headline %s\n", st.headFor.c_str(), head.isEmpty() ? "unavailable" : "read");
    st.headPending = "";
    return true;
  }
  if (linkState() != Link::Online) return false;
  for (int k : activeAlerts()) {
    if (dashHead(st, gAlerts[k].id)) continue;
    st.headFor = gAlerts[k].id;
    if (!weatherSend("weather-alert", st.headFor.c_str(), st.headPending)) {
      st.headPending = "";
      return false;
    }
    st.headAskedAt = millis();
    return false;
  }
  return false;
}

// An icon for an alert, by its event's words (SMN's, in Spanish, or
// English): {id, scale}. The 48 px weather icons, or a 24 px one doubled.
std::pair<const char *, uint16_t> alertIcon(const String &event) {
  String e = event;
  e.toLowerCase();
  auto has = [&](std::initializer_list<const char *> words) {
    for (const char *w : words) {
      if (e.indexOf(w) >= 0) return true;
    }
    return false;
  };
  if (has({"torment", "storm", "thunder", "granizo", "hail"})) return {"icon_wx_storm", 256};
  if (has({"viento", "wind", "zonda", "gale"})) return {"icon_ic_wind", 512};
  if (has({"nev", "snow", "nieve", "helada", "frost", "ice"})) return {"icon_wx_snow", 256};
  if (has({"niebla", "fog", "humo", "smoke", "polvo", "dust"})) return {"icon_wx_fog", 256};
  if (has({"calor", "heat", "alta"})) return {"icon_ic_tmax", 512};
  if (has({"frio", "cold", "baja"})) return {"icon_ic_tmin", 512};
  if (has({"lluvia", "rain", "precip", "inund", "flood"})) return {"icon_wx_rain", 256};
  return {nullptr, 256};
}

// One alert's page, only in the dashboard and only while it's active: its
// icon in a tile of its colour, the event large, its level and when, and its
// headline. Pushing the knob (or tapping) opens its details.
void dashDrawAlert(DashState &st, int k, int dot, int dots, lv_screen_load_anim_t anim) {
  const WeatherAlert &a = gAlerts[k];
  const lv_color_t col = alertColor(a.level);
  lv_obj_t *scr = uiBlankScreen("dashboard-alert", anim);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
  lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_add_event_cb(scr, onWxAlertTap, LV_EVENT_CLICKED, reinterpret_cast<void *>(static_cast<intptr_t>(k)));
  makePageHeader(scr, String(alertLevelName(a.level)) + " alert");
  if (dots > 0) weatherPageDots(scr, dot, dots);
  const int32_t top = gHideHeader ? 6 : 42;

  // Icon tile: the alert's colour, faint, with the icon in full colour.
  lv_obj_t *tile = lv_obj_create(scr);
  lv_obj_remove_style_all(tile);
  lv_obj_set_size(tile, 64, 64);
  lv_obj_set_pos(tile, 10, top);
  lv_obj_set_style_radius(tile, 14, 0);
  lv_obj_set_style_bg_opa(tile, LV_OPA_20, 0);
  lv_obj_set_style_bg_color(tile, col, 0);
  lv_obj_set_style_border_width(tile, 2, 0);
  lv_obj_set_style_border_color(tile, col, 0);
  lv_obj_remove_flag(tile, LV_OBJ_FLAG_CLICKABLE);
  const auto icon = alertIcon(a.event);
  const lv_image_dsc_t *img = iconImage(icon.first);
  if (img) {
    lv_obj_t *o = lv_image_create(tile);
    lv_image_set_src(o, img);
    if (icon.second != 256) lv_image_set_scale(o, icon.second);
    lv_obj_set_style_image_recolor(o, col, 0);
    lv_obj_set_style_image_recolor_opa(o, LV_OPA_COVER, 0);
    lv_obj_center(o);
  } else {
    lv_obj_t *w = lv_label_create(tile);
    lv_label_set_text(w, LV_SYMBOL_WARNING);
    lv_obj_set_style_text_font(w, &lv_font_montserrat_28, 0);
    lv_obj_set_style_text_color(w, col, 0);
    lv_obj_center(w);
  }

  // Beside it: the event, large (two lines if it needs them), then when.
  lv_obj_t *ev = wxLabel(scr, a.event, &lv_font_montserrat_28, lv_color_white(), 86, top - 2);
  lv_obj_set_width(ev, 226);
  lv_label_set_long_mode(ev, LV_LABEL_LONG_DOT);
  lv_obj_update_layout(ev);
  const bool twoLines = lv_obj_get_height(ev) > 40;
  if (twoLines) lv_obj_set_height(ev, 64);  // two lines at most, then "..."
  String when = alertWhen(a);  // "until 5 h" -> "Until 5 h"
  when.setCharAt(0, toupper(when[0]));
  lv_obj_t *wl = wxLabel(scr, when, &lv_font_montserrat_20, col, twoLines ? 10 : 86, twoLines ? top + 70 : top + 34);
  lv_obj_set_width(wl, twoLines ? 300 : 226);
  lv_label_set_long_mode(wl, LV_LABEL_LONG_DOT);

  // Below: the headline, as much as fits.
  const String *h = dashHead(st, a.id);
  const bool reading = !h && st.headFor == a.id && !st.headPending.isEmpty();
  const String head = h ? *h : reading ? String("Reading...") : String("");
  if (!head.isEmpty()) {
    const int32_t y = twoLines ? top + 96 : top + 72;
    const int32_t bottom = 164;  // above the alert strip
    lv_obj_t *hl = wxLabel(scr, head, &lv_font_montserrat_20, reading ? lv_palette_main(LV_PALETTE_GREY) : lv_color_white(),
                           10, y);
    lv_obj_set_width(hl, 300);
    lv_label_set_long_mode(hl, LV_LABEL_LONG_DOT);
    lv_obj_update_layout(hl);
    const int32_t lineH = lv_font_get_line_height(&lv_font_montserrat_20);
    const int32_t room = std::max<int32_t>(lineH, (bottom - y) / lineH * lineH);
    if (lv_obj_get_height(hl) > room) lv_obj_set_height(hl, room);
  }
}


// Asks for the weather without waiting: the page shows "Loading weather..."
// (or the last snapshot) until dashPollWeather() takes the answer.
bool dashAskWeather(DashState &st) {
  if (!st.wxPending.isEmpty()) return false;
  // The Core is still starting (or down): asking now would be lost. The
  // page keeps loading; dashRetryDue() asks once it's online.
  if (netMqttIsConnected() && netCoreState() == CoreState::Offline) {
    st.wxAt = 0;  // ask as soon as it's online
    return false;
  }
  if (!weatherSend("weather", nullptr, st.wxPending)) {
    st.wxPending = "";
    st.wxAt = millis();
    Serial.println("[Dashboard] weather not available (no server)");
    return false;
  }
  st.wxAskedAt = millis();
  return true;
}

// True when the read in progress ended (answer, error or timeout): redraw.
// A failed refresh keeps the last snapshot on screen.
bool dashPollWeather(DashState &st) {
  if (st.wxPending.isEmpty()) return false;
  String json;
  if (appTakeTaskResult(st.wxPending, json)) {
    JsonDocument d;
    deserializeJson(d, json);
    const bool ok = String(d["result"]["status"] | "") == "ok";
    if (ok) {
      st.wx = d["result"];
      st.wxOk = true;
      st.wxFails = 0;
      setAlerts(st.wx["alerts"].as<JsonArrayConst>());
    } else {
      st.wxFails++;
      st.wxError = d["result"]["message"] | "";
    }
    Serial.printf("[Dashboard] weather %s (%u ms)\n", ok ? "read" : String(d["result"]["message"] | "not available").c_str(),
                  (unsigned)(millis() - st.wxAskedAt));
  } else if (millis() - st.wxAskedAt >= kWeatherWaitMs) {
    Serial.println("[Dashboard] weather: no answer");
    st.wxFails++;
    st.wxError = "";
  } else {
    return false;
  }
  st.wxPending = "";
  st.wxAt = millis();
  return true;
}

void dashDrawLevel(JsonObjectConst node, int dot, int dots, lv_screen_load_anim_t anim) {
  lv_obj_t *scr = uiBlankScreen("dashboard-level", anim);
  lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
  makePageHeader(scr, node["label"] | "Level");
  if (dots > 0) weatherPageDots(scr, dot, dots);
  const int lo = node["level"]["min"] | 0, hi = node["level"]["max"] | 100;
  gLvl = {};
  gLvl.unit = node["level"]["unit"] | "";
  gLvl.value = makePageValue(scr, "-");
  gLvl.slider = makePageSlider(scr, lo, hi, (lo + hi) / 2);
  lv_obj_add_state(gLvl.slider, LV_STATE_DISABLED);  // shown, not set, here
  gLvl.hint = lv_label_create(scr);
  lv_obj_set_width(gLvl.hint, 320 - 16);
  lv_obj_set_style_text_align(gLvl.hint, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(gLvl.hint, LV_LABEL_LONG_DOT);
  lv_obj_align(gLvl.hint, LV_ALIGN_BOTTOM_MID, 0, -4);
}

void dashPollLevel(JsonObjectConst node, DashState &st, uint32_t refreshMs) {
  if (gLvl.pending.isEmpty() &&
      (!st.levelAt || millis() - st.levelAt >= refreshMs || dashRetryDue(gLvl.known, st.levelAt))) {
    st.levelAt = millis();
    if (netMqttIsConnected()) {
      if (!gLvl.known) levelHint("Reading...");
      sendLevel(node, -1);
    } else {
      levelHint("No MQTT", true);
    }
  }
  String reply;
  if (!gLvl.pending.isEmpty() && appTakeTaskResult(gLvl.pending, reply)) {
    gLvl.pending = "";
    JsonDocument r;
    deserializeJson(r, reply);
    JsonVariantConst res = r["result"];
    if (String(res["status"] | "") == "ok" && res["level"].is<int>()) {
      gLvl.known = true;
      lv_slider_set_value(gLvl.slider, res["level"].as<int>(), LV_ANIM_OFF);
      levelShow(res["level"].as<int>());
      levelHint(res["message"] | "");
    } else {
      levelHint(res["message"] | "No answer", true);
    }
  }
}

struct DashState;
void dashDrawPage(JsonArrayConst pages, int i, DashState &st, uint32_t refreshMs, lv_screen_load_anim_t anim);

// Header hidden: moves the page's content (everything on the screen but
// objects flagged USER_1) so it sits centred on the full 172 px height.
void dashCentre(lv_obj_t *scr) {
  if (!scr) return;
  lv_obj_update_layout(scr);
  int32_t top = INT32_MAX, bottom = INT32_MIN;
  const uint32_t n = lv_obj_get_child_count(scr);
  for (uint32_t k = 0; k < n; k++) {
    lv_obj_t *c = lv_obj_get_child(scr, k);
    if (lv_obj_has_flag(c, LV_OBJ_FLAG_USER_1) || lv_obj_has_flag(c, LV_OBJ_FLAG_HIDDEN)) continue;
    top = std::min(top, lv_obj_get_y(c));
    bottom = std::max(bottom, lv_obj_get_y(c) + lv_obj_get_height(c));
  }
  if (top == INT32_MAX) return;
  const int32_t shift = (172 - (bottom - top)) / 2 - top;
  for (uint32_t k = 0; k < n; k++) {
    lv_obj_t *c = lv_obj_get_child(scr, k);
    if (lv_obj_has_flag(c, LV_OBJ_FLAG_USER_1)) continue;
    // The y style is the position, or the offset for aligned objects.
    lv_obj_set_y(c, lv_obj_get_style_y(c, LV_PART_MAIN) + shift);
  }
}

// Draws page i of the dashboard. Item pages are looked up in the menu.
void dashDraw(JsonArrayConst pages, int i, DashState &st, uint32_t refreshMs, lv_screen_load_anim_t anim) {
  gHideHeader = gDashHideHeader;
  lv_obj_t *before = uiLastScreen();
  dashDrawPage(pages, i, st, refreshMs, anim);
  // Only a screen this draw made (a notice via uiShow isn't one).
  if (gHideHeader && uiLastScreen() != before) dashCentre(uiLastScreen());
  gHideHeader = false;
  // While an alert is active: a strip along the bottom of every page, in the
  // worst alert's colour (on an alert's own page, in that alert's).
  int worst = 0;
  if (uiLastScreen() != before && activeAlertCount(&worst) > 0) {
    lv_obj_t *strip = lv_obj_create(uiLastScreen());
    lv_obj_remove_style_all(strip);
    lv_obj_set_size(strip, 320, 4);
    lv_obj_set_pos(strip, 0, 168);
    lv_obj_set_style_bg_opa(strip, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(strip, alertColor(st.alertK >= 0 ? gAlerts[st.alertK].level : worst), 0);
    lv_obj_add_flag(strip, LV_OBJ_FLAG_USER_1);
  }
}

void dashDrawPage(JsonArrayConst pages, int i, DashState &st, uint32_t refreshMs, lv_screen_load_anim_t anim) {
  JsonObjectConst pg = pages[i];
  const String show = pg["show"] | "";
  const int n = st.total;
  const int dots = n > 1 && n <= 8 ? n : 0;  // more would run into the title
  gPlayerUi = {};
  st.detailsPage = -1;
  st.level = false;
  st.alertK = i >= (int)pages.size() && i - (int)pages.size() < (int)st.alerts.size()
                  ? st.alerts[i - pages.size()]
                  : -1;
  if (st.alertK >= 0) {
    dashDrawAlert(st, st.alertK, i, dots, anim);
  } else if (show == "weather") {
    if (!st.wxAt || millis() - st.wxAt >= refreshMs || dashRetryDue(st.wxOk, st.wxAt)) dashAskWeather(st);
    const int wp = dashboardWeatherPage(pg["page"] | "");
    // No data yet: keep loading while a read is on its way, the Core is still
    // starting, or through the first few "not ready" answers (a Core that
    // just started may need a minute for its location and forecast).
    gWxLoading = !st.wxOk && linkState() != Link::NoServer && linkState() != Link::NoWifi &&
                 st.wxFails < kDashLoadingTries;
    gWxError = st.wxError;
    drawWeatherPage(st.wxOk ? st.wx.as<JsonObjectConst>() : JsonObjectConst(), wp < 0 ? kWxOverview : wp, anim, i,
                    dots);
    gWxLoading = false;
    gWxError = "";
  } else if (show == "device") {
    st.detailsPage = String(pg["page"] | "") == "device" ? 1 : 0;
    st.details = drawDetailsPage(st.detailsPage, anim, i, dots);
    fillDetailsPage(st.detailsPage, st.details, netMqttIsConnected() ? "connected" : "offline");
    st.detailsAt = millis();
  } else {
    JsonObjectConst node = findNode(configMenu(), pg["item"] | "");
    const String type = node["type"] | "";
    if (type == "player") {
      lv_obj_t *scr = uiBlankScreen("dashboard-player", anim);
      lv_obj_add_event_cb(scr, onGesture, LV_EVENT_GESTURE, nullptr);
      makePageHeader(scr, node["label"] | "Player");
      if (dots > 0) weatherPageDots(scr, i, dots);
      drawPlayer(scr, node, false);
      playerRefresh();
    } else if (type == "level") {
      dashDrawLevel(node, i, dots, anim);
      st.level = true;
      st.levelAt = 0;
    } else {
      const String msg = "Dashboard page " + String(i + 1) + ":\nno item '" + String(pg["item"] | "") + "'";
      uiShow("dashboard-missing", msg.c_str(), LV_SYMBOL_WARNING);
    }
  }
}

void dashboardScreen(bool asHome) {
  gDashboardEnter = false;
  JsonObjectConst dash = configDashboard();
  JsonArrayConst pages = dash["pages"];
  if (pages.isNull() || pages.size() == 0) {
    Serial.println("[Dashboard] this config has no dashboard pages");
    uiShow("dashboard-empty", "No dashboard pages\nin this config", LV_SYMBOL_LIST);
    // Shown until any input (or 30 s, so dashboard mode can't trap the panel).
    const uint32_t t0 = millis();
    while (millis() - t0 < kDashboardIdleMs) {
      appPump();
      if (inputPoll() != InputEvent::None) break;
      delay(5);
    }
    return;
  }
  const uint32_t refreshMs = (uint32_t)(dash["refreshMinutes"] | 10) * 60000UL;
  gDashHideHeader = dash["hideHeader"] | false;
  const bool autoRotate = dash["autoRotate"] | true;  // false: pages change by BOOT / knob / swipe only
  const int n = pages.size();
  Serial.printf("[Dashboard] %d page(s), %s, refresh every %u min; BOOT: next page, hold: %s\n", n,
                autoRotate ? "rotating" : "manual", (unsigned)(refreshMs / 60000), asHome ? "the menu" : "close");

  // Screen stays on while the dashboard runs.
  displayNoteActivity();
  displaySetAutoDim(0);
  displaySetAutoOff(0);
  displaySetBrightness(displayNormalBrightness());

  DashState st;
  // While alerts are active, a page for each follows the config's pages.
  st.alerts = activeAlerts();
  st.total = n + (int)st.alerts.size();
  int i = 0;
  dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
  uint32_t shownAt = millis();
  takeSwipe();
  gWxTappedAlert = -1;
  auto step = [&](int delta) {
    i = (i + delta + st.total) % st.total;
    dashDraw(pages, i, st, refreshMs, delta > 0 ? LV_SCREEN_LOAD_ANIM_MOVE_LEFT : LV_SCREEN_LOAD_ANIM_MOVE_RIGHT);
    shownAt = millis();
  };

  while (true) {
    appPump();
    const InputEvent ev = inputPoll();
    JsonObjectConst pg = pages[i];
    const String show = pg["show"] | "";
    if (ev == InputEvent::EncoderCW || ev == InputEvent::EncoderCCW) {
      takeSwipe();
      if (st.total > 1) step(ev == InputEvent::EncoderCW ? 1 : -1);
    } else if (ev == InputEvent::EncoderPressShort && st.alertK >= 0) {
      // This alert's details, then back here.
      const int k = st.alertK;
      gWxTappedAlert = -1;
      if (k >= 0 && k < (int)gAlerts.size()) {
        const WeatherAlert a = gAlerts[k];
        weatherAlertDetail(a);
      }
      dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
      shownAt = millis();
    } else if (ev == InputEvent::EncoderPressShort) {
      gWxTappedAlert = -1;
      if (gPlayerUi.song) playerCommand(findNode(configMenu(), pg["item"] | ""), gPlayerCmd ? gPlayerCmd : "toggle");
      gPlayerCmd = nullptr;
    } else if (ev == InputEvent::ButtonPressShort && !touchBackJustNow()) {
      if (st.total > 1) step(1);  // BOOT: next page (with or without auto-rotation)
      Serial.printf("[Dashboard] BOOT: page %d/%d\n", i + 1, st.total);
    } else if (ev == InputEvent::ShortcutPress) {
      if (runShortcutHere()) dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
    } else if (ev != InputEvent::None && ev != InputEvent::SecondaryAction) {
      break;  // BOOT held, back, swipe down: the menu (or wherever it was opened from)
    }

    // Next page when this one's time is up (unless rotation is manual).
    const uint32_t secs = pg["seconds"] | kDashboardDefaultSeconds;
    if (autoRotate && st.total > 1 && millis() - shownAt >= secs * 1000UL) step(1);

    // Alerts began, changed or ended: their pages join or leave the rotation.
    // An alert's page that's up stays up while it's active.
    std::vector<int> act = activeAlerts();
    bool same = act.size() == st.alerts.size();
    for (size_t k = 0; same && k < act.size(); k++) same = gAlerts[act[k]].id == gAlerts[st.alerts[k]].id;
    if (!same || gAlertsChanged) {
      const String upId = st.alertK >= 0 && st.alertK < (int)gAlerts.size() ? gAlerts[st.alertK].id : String("");
      st.alerts = act;
      st.total = n + (int)act.size();
      if (i >= n) {
        i = 0;
        for (size_t k = 0; k < act.size(); k++) {
          if (gAlerts[act[k]].id == upId) i = n + (int)k;
        }
      }
      if (!same) Serial.printf("[Dashboard] %u active alert(s): %d page(s)\n", (unsigned)act.size(), st.total);
      if (!same || i >= n) {
        gAlertsChanged = false;
        dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
        if (!same) shownAt = millis();
      }
    }
    if (!st.alerts.empty() && dashPollHeads(st) && st.alertK >= 0) dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);

    // Live data on the page that's up.
    if (connectionScreenDue()) {
      connectionScreen();
      dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
      shownAt = millis();
      continue;
    }
    const bool wxDone = dashPollWeather(st);  // also off the weather pages: the answer is taken
    if (show == "weather") {
      const bool fetch = st.wxPending.isEmpty() && (millis() - st.wxAt >= refreshMs || dashRetryDue(st.wxOk, st.wxAt));
      if (fetch) dashAskWeather(st);
      // Redraw when an answer lands (or a read gives up) and when alerts
      // change; while loading, the spinner is already up.
      if (wxDone || gAlertsChanged) {
        gAlertsChanged = false;
        dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
      }
    } else if (st.detailsPage >= 0 && millis() - st.detailsAt >= 1000) {
      fillDetailsPage(st.detailsPage, st.details, netMqttIsConnected() ? "connected" : "offline");
      st.detailsAt = millis();
    } else if (st.level) {
      dashPollLevel(findNode(configMenu(), pg["item"] | ""), st, refreshMs);
    }
    if (pollShortcutHere()) dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);
    pollPlayer();
    if (pollWeatherAlerts()) dashDraw(pages, i, st, refreshMs, LV_SCREEN_LOAD_ANIM_NONE);  // a new alert was shown
    delay(5);
  }

  gPlayerUi = {};
  displaySetAutoDim(settingsDimAfterSec());
  displaySetAutoOff(settingsOffAfterSec());
  displayNoteActivity();  // the menu's idle timer starts now
  Serial.println("[Dashboard] closed");
}

} // namespace

void menuSetActiveScenes(JsonArrayConst names) {
  gActiveScenes.clear();
  for (JsonVariantConst n : names) {
    String v = n | "";
    v.trim();
    v.toLowerCase();
    if (!v.isEmpty()) gActiveScenes.push_back(v);
  }
  gActiveScenesChanged = true;
  Serial.printf("[Scenes] active: %u\n", (unsigned)gActiveScenes.size());
}

void menuWeatherAlerts(JsonVariantConst push) {
  setAlerts(push["alerts"].as<JsonArrayConst>());
  if (configWeatherAlerts() && configWeatherPopup()) {
    for (JsonVariantConst id : push["new"].as<JsonArrayConst>()) gAlertPopups.push_back(id | "");
  }
  Serial.printf("[Weather] alerts pushed: %u active, %u new\n", (unsigned)gAlerts.size(),
                (unsigned)push["new"].size());
}

void menuHome() {
  Serial.println("[Menu] home: tap an item to open, swipe left/right to page, swipe down or "
                 "tap the header to go back; encoder +/- selects, 's' opens, 'b' back, "
                 "'a' shows status");
  displaySetAutoDim(settingsDimAfterSec());
  displaySetAutoOff(settingsOffAfterSec());
  // Which scene is active, once at boot: the shortcut button's on/off scenes
  // need it before any scenes page has been opened.
  if (netMqttIsConnected()) requestSceneState();
  // Current weather alerts for the header badge (no page shown).
  // (In dashboard mode the dashboard reads it at once anyway.)
  if (!dashboardMode()) {
    JsonDocument d;
    if (weatherAsk("weather", nullptr, d, 3000)) setAlerts(d["result"]["alerts"].as<JsonArrayConst>());
  }
  if (dashboardMode()) {
    gDashboardEnter = true;  // boots into the dashboard
  } else {
    // The start view: opened over the menu, so back lands on the menu.
    JsonObjectConst start = startViewNode();
    if (!start.isNull()) {
      Serial.printf("[Menu] start view: %s\n", (const char *)(start["id"] | "?"));
      openNode(start, "");
    }
  }
  showLevel(configMenu(), "Menu", true);
}

bool uiEditInt(const String &title, int &value, int minValue, int maxValue, int step,
               int initialSteps, std::function<String()> footer) {
  UiView v = uiShow("edit-int", nullptr, nullptr, lv_color_white(),
                    {{LV_SYMBOL_MINUS, InputEvent::EncoderCCW}, {LV_SYMBOL_PLUS, InputEvent::EncoderCW}});
  uiSetContentAction(v, InputEvent::EncoderPressShort);

  lv_obj_t *titleL = lv_label_create(v.content);
  lv_label_set_text(titleL, title.c_str());
  lv_obj_set_width(titleL, LV_PCT(100));
  lv_label_set_long_mode(titleL, LV_LABEL_LONG_DOT);
  lv_obj_align(titleL, LV_ALIGN_TOP_LEFT, 6, 4);

  lv_obj_t *hint = lv_label_create(v.content);
  lv_obj_set_style_text_color(hint, lv_palette_main(LV_PALETTE_GREY), 0);

  lv_obj_t *valueL = lv_label_create(v.content);
  lv_obj_set_style_text_font(valueL, &lv_font_montserrat_48, 0);

  auto clampv = [&](int x) { return x < minValue ? minValue : (x > maxValue ? maxValue : x); };
  int pending = clampv(value + initialSteps * step);
  auto refresh = [&]() {
    const bool dirty = pending != value;
    lv_label_set_text(valueL, String(pending).c_str());
    lv_obj_set_style_text_color(valueL, dirty ? lv_palette_main(LV_PALETTE_AMBER) : lv_color_white(),
                                0);
    lv_obj_align(valueL, LV_ALIGN_CENTER, 0, -6);
    lv_label_set_text(hint, dirty ? "Tap here to set" : (footer ? footer() : String("Tap to keep")).c_str());
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -2);
  };
  refresh();
  Serial.printf("[Edit] %s: -/+ adjust (%d..%d), tap value or encoder push sets, BOOT or %us "
                "idle cancels\n",
                title.c_str(), minValue, maxValue, kIdleCancelMs / 1000);

  uint32_t lastActivity = millis();
  while (true) {
    appPump();
    int steps = 0;
    const InputEvent ev = inputPoll();
    if (ev == InputEvent::EncoderCW) {
      steps = 1;
    } else if (ev == InputEvent::EncoderCCW) {
      steps = -1;
    } else if (ev == InputEvent::EncoderPressShort) {
      const bool changed = pending != value;
      value = pending;
      Serial.printf("[Edit] %s: set %d%s\n", title.c_str(), value, changed ? "" : " (unchanged)");
      return true;
    } else if (ev != InputEvent::None) {
      Serial.printf("[Edit] %s: cancelled (pending %d discarded)\n", title.c_str(), pending);
      return false;
    }

    if (steps != 0) {
      pending = clampv(pending + steps * step);
      lastActivity = millis();
      refresh();
    } else if (footer && pending == value) {
      // The footer may show live data (e.g. the Core's last echo); redraw only
      // when it actually changes, not every loop.
      static String lastFooter;
      const String f = footer();
      if (f != lastFooter) {
        lastFooter = f;
        refresh();
      }
    }

    if (millis() - lastActivity >= kIdleCancelMs &&
        lv_display_get_inactive_time(nullptr) >= kIdleCancelMs) {
      Serial.printf("[Edit] %s: idle — cancelled%s\n", title.c_str(),
                    pending != value ? (" (pending " + String(pending) + " discarded)").c_str() : "");
      return false;
    }
    delay(5);
  }
}

// The Core sent a (new) alias: saved, and the home header redraws.
void menuSetAlias(const String &alias) {
  if (alias.substring(0, 60) == settingsAlias()) return;
  settingsSetAlias(alias);
  Serial.println(alias.isEmpty() ? String("[Menu] alias cleared") : "[Menu] alias: " + alias);
  gAliasChanged = true;
}

void menuSetMessagesLatest(uint32_t id) {
  // Fewer than seen: the Core's messages were reset; start counting again.
  if (id < settingsMessagesSeen()) settingsSetMessagesSeen(id);
  if (id == gMsgLatest) return;
  gMsgLatest = id;
  gMsgChanged = true;
  Serial.printf("[Inbox] newest message %u, %u unread\n", (unsigned)id, (unsigned)unreadMessages());
}

// Screen brightness from the console (5-100 %): saved and applied now.
void menuSetBrightness(int percent) {
  const uint8_t p = percent < 5 ? 5 : percent > 100 ? 100 : percent;
  if (p != settingsBrightness()) settingsSetBrightness(p);
  displaySetNormalBrightness(brightnessLevel(p));
  Serial.printf("[Menu] brightness %u%%\n", p);
}
