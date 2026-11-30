#pragma once

#include <Arduino.h>
#include <functional>

struct WifiResult {
  bool connected = false;
  String ip;
  String errorReason;
};

struct MqttResult {
  bool connected = false;
  bool echoOk = false; // subscribe+publish+receive round trip (docs/POC.md §3)
  String errorReason;
};

// `onPoll`, if given, is invoked repeatedly while these functions wait. Both
// block for many seconds, and nothing else on this task runs meanwhile — so
// without it any on-screen animation freezes for the whole attempt, which
// looks exactly like a crash. Callers that have no UI can omit it.
WifiResult netConnectWifi(const String &ssid, const String &password, uint32_t timeoutMs,
                           const std::function<void()> &onPoll = nullptr);

// Connects, then runs the pub/sub echo test on `<clientId>/poc-echo`.
// TLS verification is skipped when useTls is set (POC simplification —
// see net.cpp; the real app pins a CA cert per docs/ARCHITECTURE.md §8).
//
// This module owns exactly ONE MQTT client. Calling this again stops and
// destroys any previous client first: two live clients sharing a clientId
// make the broker evict one, which auto-reconnects and evicts the other, in
// an endless takeover loop. On success the client is KEPT running so the
// device-topic functions below can use it; on failure it is destroyed.
MqttResult netConnectMqttAndTestEcho(const String &host, uint16_t port, bool useTls,
                                      const String &clientId, const String &username,
                                      const String &password, uint32_t timeoutMs,
                                      const std::function<void()> &onPoll = nullptr);

// --- Device application traffic (nodrige docs/00-poc-implementation-guide.md §0.6) ---

struct DeviceTopics {
  String commands;        // subscribed: commands for this device
  String messages;        // published: task invocations (CoreEvents)
  String config;          // subscribed: config pushes (docs/ARCHITECTURE.md §5.3)
  String commandResults;  // published: results, incl. config apply outcomes
  String status;          // published, retained: {"state":"online",...}; last will "offline"
  String telemetry;       // published: CPU, memory, uptime... (diag.cpp)
  String log;             // published while the console asks: the serial log
};

// Extra JSON fields for the retained "online" status message, without
// braces, e.g. "\"fw\":\"Nov 18 2026\",\"configVersion\":21". Set before
// netMqttBegin(); sent on every (re)connect.
void netMqttSetStatusInfo(const String &jsonFields);

// Subscribes to the commands and config topics on the live client
// (re-subscribed automatically after any reconnect) and records the publish
// topics. Requires a prior successful netConnectMqttAndTestEcho().
bool netMqttStartDeviceTopics(const DeviceTopics &topics);

// The panel's long-lived client: starts the one MQTT client with the device
// topics and returns at once. It connects, and reconnects after any drop,
// by itself (every 5s while the broker or Wi-Fi is away), re-subscribing
// each time; netMqttIsConnected() tells the current state. False only if the
// config is unusable.
bool netMqttBegin(const String &host, uint16_t port, bool useTls, const String &clientId,
                  const String &username, const String &password, const DeviceTopics &topics);

// Keeps Wi-Fi up in the background after boot: call netWifiKeepConnected()
// once with the stored credentials, then netWifiPoll() from the main loop
// (appPump does). Retries every 20s while disconnected.
void netWifiKeepConnected(const String &ssid, const String &password);
void netWifiPoll();
bool netWifiConnected();

// Pops the oldest message received on the commands topic (FIFO of 4; if it
// overflows, the oldest are dropped).
bool netMqttTakeCommand(String &payloadOut);

// Publishes a JSON event (CoreEvent wire shape) to the messages topic —
// task invocations travel this way (device -> Core).
bool netMqttPublishEvent(const String &json, int qos = 1);

// Returns true (once) with a complete config document received on the config
// topic. Messages larger than one MQTT buffer arrive in fragments and are
// reassembled first; documents over 8 KB are dropped (and logged).
bool netMqttTakeConfig(String &payloadOut);

// Publishes a JSON payload to the commandResults topic (QoS 1).
bool netMqttPublishResult(const String &json);

// Publishes to the telemetry or log topic (QoS 0, not retained). Never
// prints, so it's safe to call while streaming the log.
enum class DiagTopic { Telemetry, Log };
bool netMqttPublishDiag(DiagTopic topic, const char *payload, size_t len);

bool netMqttIsConnected();

// Broker discovery. While the client can't reach its broker for 20 s with
// Wi-Fi up, the panel searches for it (again every 60 s while still offline),
// in the background:
//   1. Ask: broadcasts { "nodrige": "where" } on UDP 47883; the Core answers
//      from its own address with the broker's port (core-server-poc
//      src/connectivity/discovery.js). Under a second when it works.
//   2. Scan: if nobody answers (macOS can block the Core's answer), a quick
//      TCP connect to the broker's port on every address of the subnet (a
//      /24 at most), 6 at a time. Takes about 10-20 s.
//   3. Try: points the client at each address found until one accepts the
//      panel's login; if none does, back to the saved address.
// The saved address is always tried first: this is only the fallback for
// when it stops answering (a new IP from the router). Runs from netWifiPoll().
//
// True once, with the new address, after the client has logged in there,
// so the caller can save it for the next boot.
bool netMqttTakeMovedBroker(String &host, uint16_t &port);

// For the shell: where the client points and whether it's connected or
// searching.
String netMqttBrokerText();
// Points the client at another broker until the next boot (not saved; a
// search that finds the right one saves that). `scanOnly` makes the next
// search skip the broadcast, to test the scan. False without a client.
bool netMqttTryBroker(const String &host, uint16_t port, bool scanOnly);
// Searches now if the client is offline (instead of waiting 20 s).
void netMqttFindBroker();

// Where the connection stands, for the "Searching for nodrige" screen.
struct NetSearch {
  enum Phase {
    None,       // no client
    Connected,  // logged in at `host`
    Saved,      // retrying the saved address; the search starts in nextSearchMs
    Asking,     // broadcasting for the Core
    Scanning,   // scanning the subnet: scanDone of scanTotal addresses
    Trying,     // logging in at `host`
    Waiting,    // the last search failed (lastOutcome); again in nextSearchMs
  } phase = None;
  String savedHost;    // the saved (or pre-search) address
  uint16_t port = 0;
  String host;         // Trying / Connected: that broker
  String coreHost;     // the Core that answered this search's ask, if any
  String lastOutcome;  // how the previous search ended, if one did
  int scanDone = 0, scanTotal = 0;
  uint32_t offlineMs = 0, nextSearchMs = 0;
};
NetSearch netSearchStatus();

// The Core's presence while connected (its retained core/status): Unknown
// until it arrives, or with a Core too old to publish it.
enum class CoreState { Unknown, Online, Offline };
CoreState netCoreState();

// When the current outage started (millis(), never 0): the broker link lost,
// or, while connected, the Core saying it's offline. 0 while all is well (or
// with no client). The search's own client restarts don't reset it.
uint32_t netOutageSince();

// Stops and destroys the client, if any. Safe to call when none exists.
void netMqttStop();
