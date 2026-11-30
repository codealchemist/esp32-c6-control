#include "net.h"

#include <WiFi.h>
#include <ArduinoJson.h>
#include <lwip/sockets.h>
#include <vector>
#include <mqtt_client.h>

namespace {

// Last STA disconnect reason from the Wi-Fi driver. WiFi.status() collapses
// most failures into WL_DISCONNECTED/WL_IDLE_STATUS by the time the wait
// loop gives up, so the driver's own reason code is the only reliable way to
// tell "network not visible" from "wrong password".
volatile uint8_t gLastStaDisconnectReason = 0;
bool gWifiEventRegistered = false;

String describeWifiFailure(uint8_t reason) {
  switch (reason) {
    case WIFI_REASON_NO_AP_FOUND:
      return "SSID not found (check name; 2.4 GHz only)";
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
      return "auth failed (wrong password?)";
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
      return "security mode not supported";
    case 0:
      return "timeout";
    default:
      return "timeout (reason " + String(reason) + ")";
  }
}

} // namespace

WifiResult netConnectWifi(const String &ssid, const String &password, uint32_t timeoutMs,
                           const std::function<void()> &onPoll) {
  WifiResult result;

  // Fail fast and honestly. WiFi.begin() rejects an empty SSID outright
  // ("SSID too long or missing!"), after which the wait below would burn the
  // full timeout and report "timeout" — pointing at the network rather than
  // at the missing credential that actually caused it.
  if (ssid.length() == 0) {
    result.connected = false;
    result.errorReason = "no SSID stored (re-provision needed)";
    return result;
  }

  // Already on this network — typically right after provisioning, which
  // joined it moments ago. Calling WiFi.begin() again would drop the link
  // and abort any MQTT connection riding on it, for nothing.
  if (WiFi.status() == WL_CONNECTED && WiFi.SSID() == ssid) {
    result.connected = true;
    result.ip = WiFi.localIP().toString();
    return result;
  }

  if (!gWifiEventRegistered) {
    WiFi.onEvent(
        [](arduino_event_id_t, arduino_event_info_t info) {
          const uint8_t reason = info.wifi_sta_disconnected.reason;
          // Each failed attempt ends with a teardown event (36, "STA
          // leaving"; 8, "assoc leave") that would overwrite the actual
          // cause, e.g. 201 NO_AP_FOUND. Keep the cause.
          if (reason == 36 || reason == WIFI_REASON_ASSOC_LEAVE) return;
          gLastStaDisconnectReason = reason;
        },
        ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    gWifiEventRegistered = true;
  }
  gLastStaDisconnectReason = 0;

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid.c_str(), password.c_str());

  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeoutMs) {
    // Short slices with a pump between them, so a caller's UI keeps
    // animating for the whole attempt instead of freezing on entry.
    if (onPoll) onPoll();
    delay(20);
  }

  if (WiFi.status() == WL_CONNECTED) {
    result.connected = true;
    result.ip = WiFi.localIP().toString();
  } else {
    result.connected = false;
    result.errorReason = describeWifiFailure(gLastStaDisconnectReason);
    // Without this the driver keeps auto-reconnecting to the bad network
    // every few seconds, indefinitely, long after this attempt has been
    // reported as failed — burning radio time BLE provisioning needs.
    WiFi.disconnect();
  }
  return result;
}

namespace {

// The one MQTT client this module owns (see net.h). nullptr when none.
esp_mqtt_client_handle_t gClient = nullptr;

volatile bool gMqttConnected = false;  // current link state, tracks reconnects
// When the link last went down (or the client started); 0 while connected.
// Drives broker discovery (netMqttTakeMovedBroker).
volatile uint32_t gOfflineSince = 0;
volatile bool gMqttError = false;
volatile bool gLoginRefused = false;  // since the client (re)started
// netOutageSince(): when the broker link was lost (kept across the search's
// client restarts), and when the Core said it went offline. 0 = fine.
volatile uint32_t gLinkLostAt = 0;
volatile uint32_t gCoreOfflineSince = 0;
// The Core's presence, from its retained core/status ("online", or the
// broker's last will "offline"). Unknown until it arrives on each connect.
volatile CoreState gCoreState = CoreState::Unknown;
const char *kCoreStatusTopic = "core/status";
volatile bool gMqttEchoReceived = false;
String gEchoTopic;

// Device topics. Written only from the app task while no subscription is
// active for them yet, read from the MQTT task — Strings are not touched
// concurrently in practice.
String gCommandsTopic;
String gMessagesTopic;
String gConfigTopic;
String gResultsTopic;
String gStatusTopic;
String gTelemetryTopic;
String gLogTopic;
String gStatusInfo;  // extra fields for the "online" message

// Config documents, reassembled from MQTT fragments in the MQTT task and
// handed to the app task. Only the MQTT task touches the assembly buffer;
// the hand-off pointer is swapped under gCmdMux.
constexpr size_t kMaxConfigLen = 8192;
char *gCfgAssembly = nullptr;
size_t gCfgAssemblyLen = 0;
char *gCfgReady = nullptr;  // complete, NUL-terminated, owned by whoever takes it

// Latest command, handed from the MQTT task to the app task.
// Fixed buffer, not a String: heap allocation is not allowed inside a
// portENTER_CRITICAL section.
// A small FIFO, not a single slot: a task reply and an echo can arrive back
// to back, and a slot would silently keep only the last one.
// Weather replies run ~700 bytes; commands arrive in one MQTT fragment as
// long as they fit the client buffer (set to 2 KB in netMqttBegin()).
constexpr size_t kMaxCommandLen = 1023;
constexpr uint8_t kCmdQueueLen = 4;
portMUX_TYPE gCmdMux = portMUX_INITIALIZER_UNLOCKED;
char gCmdQueue[kCmdQueueLen][kMaxCommandLen + 1];
uint8_t gCmdHead = 0, gCmdCount = 0;

bool topicEquals(const esp_mqtt_event_handle_t event, const String &topic) {
  return topic.length() > 0 && event->topic_len == static_cast<int>(topic.length()) &&
         memcmp(event->topic, topic.c_str(), event->topic_len) == 0;
}

void mqttEventHandler(void *handler_args, esp_event_base_t base, int32_t event_id,
                       void *event_data) {
  auto *event = static_cast<esp_mqtt_event_handle_t>(event_data);
  switch (static_cast<esp_mqtt_event_id_t>(event_id)) {
    case MQTT_EVENT_CONNECTED:
      gMqttConnected = true;
      gOfflineSince = 0;
      gLinkLostAt = 0;
      gCoreOfflineSince = 0;
      // Subscriptions do not survive a reconnect on a clean session, so
      // (re)issue them on every CONNECTED, not just the first.
      if (gEchoTopic.length() > 0) esp_mqtt_client_subscribe(event->client, gEchoTopic.c_str(), 1);
      Serial.println("[MQTT] connected");
      if (gCommandsTopic.length() > 0) {
        esp_mqtt_client_subscribe(event->client, gCommandsTopic.c_str(), 1);
      }
      if (gConfigTopic.length() > 0) {
        esp_mqtt_client_subscribe(event->client, gConfigTopic.c_str(), 1);
      }
      if (gCommandsTopic.length() > 0) esp_mqtt_client_subscribe(event->client, kCoreStatusTopic, 1);
      // Presence: retained, so anyone subscribing later (the web console)
      // sees it at once; the broker replaces it with the last will
      // ("offline") if this connection drops.
      if (gStatusTopic.length() > 0) {
        String online = "{\"state\":\"online\",\"ip\":\"" + WiFi.localIP().toString() + "\"";
        if (gStatusInfo.length() > 0) online += "," + gStatusInfo;
        online += "}";
        esp_mqtt_client_publish(event->client, gStatusTopic.c_str(), online.c_str(), 0, 1, 1);
      }
      break;
    case MQTT_EVENT_DISCONNECTED:
      if (gMqttConnected) Serial.println("[MQTT] disconnected - reconnecting in the background");
      gMqttConnected = false;
      gCoreState = CoreState::Unknown;
      gCoreOfflineSince = 0;
      if (!gOfflineSince) gOfflineSince = millis() | 1;
      if (!gLinkLostAt) gLinkLostAt = millis() | 1;
      break;
    case MQTT_EVENT_ERROR:
      gMqttError = true;
      // The broker answered but refused the login (vs. not answering at all).
      if (event->error_handle && event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
        gLoginRefused = true;
      break;
    case MQTT_EVENT_DATA: {
      // A message larger than the client buffer arrives as several DATA
      // events: only the first carries the topic; the rest carry
      // current_data_offset > 0 and no topic.
      const bool first = event->current_data_offset == 0;
      if (first && topicEquals(event, gConfigTopic)) {
        free(gCfgAssembly);
        gCfgAssembly = nullptr;
        if (event->total_data_len == 0) break;  // retained-message clear
        if (static_cast<size_t>(event->total_data_len) > kMaxConfigLen) {
          Serial.printf("[MQTT] config push of %d bytes exceeds %u — dropped\n",
                        event->total_data_len, kMaxConfigLen);
          break;
        }
        gCfgAssembly = static_cast<char *>(malloc(event->total_data_len + 1));
        gCfgAssemblyLen = event->total_data_len;
      }
      if (gCfgAssembly && (first ? topicEquals(event, gConfigTopic) : true) &&
          static_cast<size_t>(event->current_data_offset + event->data_len) <= gCfgAssemblyLen) {
        memcpy(gCfgAssembly + event->current_data_offset, event->data, event->data_len);
        if (static_cast<size_t>(event->current_data_offset + event->data_len) == gCfgAssemblyLen) {
          gCfgAssembly[gCfgAssemblyLen] = '\0';
          portENTER_CRITICAL(&gCmdMux);
          char *old = gCfgReady;
          gCfgReady = gCfgAssembly;
          portEXIT_CRITICAL(&gCmdMux);
          free(old);  // an unconsumed older push is superseded
          gCfgAssembly = nullptr;
        }
        break;
      }

      // Everything else: only whole, unfragmented messages.
      if (!first || event->topic_len == 0 || event->data_len != event->total_data_len) break;
      if (topicEquals(event, gEchoTopic)) {
        gMqttEchoReceived = true;
      } else if (event->topic_len == (int)strlen(kCoreStatusTopic) &&
                 memcmp(event->topic, kCoreStatusTopic, event->topic_len) == 0) {
        // {"state":"online",...} / {"state":"offline"}; empty: retained clear.
        const CoreState was = gCoreState;
        const bool online = event->data_len > 0 && memmem(event->data, event->data_len, "\"online\"", 8);
        gCoreState = event->data_len == 0 ? CoreState::Unknown : online ? CoreState::Online : CoreState::Offline;
        if (gCoreState != CoreState::Offline) gCoreOfflineSince = 0;
        else if (!gCoreOfflineSince) gCoreOfflineSince = millis() | 1;
        if (gCoreState != was) Serial.printf("[MQTT] Core %s\n", online ? "online" : "offline");
      } else if (topicEquals(event, gCommandsTopic)) {
        const size_t n = min(static_cast<size_t>(event->data_len), kMaxCommandLen);
        portENTER_CRITICAL(&gCmdMux);
        if (gCmdCount == kCmdQueueLen) {  // full: drop the oldest
          gCmdHead = (gCmdHead + 1) % kCmdQueueLen;
          gCmdCount--;
        }
        char *slot = gCmdQueue[(gCmdHead + gCmdCount) % kCmdQueueLen];
        memcpy(slot, event->data, n);
        slot[n] = '\0';
        gCmdCount++;
        portEXIT_CRITICAL(&gCmdMux);
      }
      break;
    }
    default:
      break;
  }
}

} // namespace

// --- Broker discovery, see net.h ------------------------------------------------
namespace {
constexpr uint16_t kDiscoveryPort = 47883;      // the Core answers here (discovery.js)
constexpr uint32_t kDiscoverAfterMs = 20000;    // offline this long, then search
constexpr uint32_t kDiscoverEveryMs = 60000;    // and again this often
constexpr uint32_t kAskWaitMs = 1500;           // per broadcast
constexpr int kAskTries = 2;
constexpr int kScanParallel = 6;                // sockets at once (lwIP has ~16)
constexpr uint32_t kScanConnectMs = 700;        // per address
constexpr uint32_t kTryLoginMs = 10000;         // per candidate broker

String gBrokerHost;  // where the client is pointed now
uint16_t gBrokerPort = 0;
bool gBrokerTls = false;
// What netMqttBegin() was given, to start the client again at a new address.
String gBeginClientId, gBeginUser, gBeginPass;
DeviceTopics gBeginTopics;

enum class Disc { Idle, Asking, Scanning, Trying };
Disc gDisc = Disc::Idle;
uint32_t gLastDiscovery = 0;
bool gSearchNow = false;   // shell "broker find"
bool gScanOnly = false;    // shell "broker try <host> scan": skip the broadcast
bool gKeepSearch = false;  // netMqttBegin() from the search itself: keep its state
bool gMoveReady = false;   // logged in at a found broker: hand it to the app once
String gOrigHost;          // where the client pointed when the search started
uint16_t gOrigPort = 0;
String gCoreAnswer;        // the Core that answered the last ask ("" = none)
String gLastOutcome;       // how the last search ended ("" = none yet)

int gAskSock = -1;
int gAskSent = 0;
uint32_t gAskAt = 0;

struct Probe {
  int fd = -1;
  uint32_t ip = 0;  // host byte order
  uint32_t startedAt = 0;
};
Probe gProbes[kScanParallel];
uint32_t gScanNext = 0, gScanLast = 0, gScanSelf = 0, gScanFirst = 0;
int gScanRefused = 0, gScanTimedOut = 0, gScanNoSocket = 0;
std::vector<String> gCandidates;  // "host" strings, all on gBrokerPort
size_t gCandIdx = 0;
uint16_t gCandPort = 0;
uint32_t gTryAt = 0;

String ipText(uint32_t hostOrder) {
  char b[16];
  snprintf(b, sizeof(b), "%u.%u.%u.%u", (unsigned)(hostOrder >> 24) & 255, (unsigned)(hostOrder >> 16) & 255,
           (unsigned)(hostOrder >> 8) & 255, (unsigned)hostOrder & 255);
  return b;
}

uint32_t hostOrder(const IPAddress &a) {
  return (uint32_t(a[0]) << 24) | (uint32_t(a[1]) << 16) | (uint32_t(a[2]) << 8) | uint32_t(a[3]);
}

void closeAsk() {
  if (gAskSock >= 0) close(gAskSock);
  gAskSock = -1;
}

void closeProbes() {
  for (Probe &p : gProbes) {
    if (p.fd >= 0) close(p.fd);
    p = {};
  }
}

void discoveryCancel() {
  closeAsk();
  closeProbes();
  gCandidates.clear();
  gDisc = Disc::Idle;
}

void restartClientAt(const String &host, uint16_t port) {
  const String id = gBeginClientId, user = gBeginUser, pass = gBeginPass;
  const DeviceTopics topics = gBeginTopics;
  gKeepSearch = true;
  netMqttBegin(host, port, gBrokerTls, id, user, pass, topics);
  gKeepSearch = false;
}

// 1. Ask: broadcast { nodrige: "where" } and take the first answer.
void sendAsk() {
  const String id = gBeginClientId.substring(0, 48);
  const String q = "{\"nodrige\":\"where\",\"v\":1,\"id\":\"" + id + "\"}";
  sockaddr_in to = {};
  to.sin_family = AF_INET;
  to.sin_port = htons(kDiscoveryPort);
  to.sin_addr.s_addr = htonl(0xFFFFFFFF);
  sendto(gAskSock, q.c_str(), q.length(), 0, reinterpret_cast<sockaddr *>(&to), sizeof(to));
  // The subnet's own broadcast too: some routers drop 255.255.255.255.
  const uint32_t ip = hostOrder(WiFi.localIP()), mask = hostOrder(WiFi.subnetMask());
  to.sin_addr.s_addr = htonl(ip | ~mask);
  sendto(gAskSock, q.c_str(), q.length(), 0, reinterpret_cast<sockaddr *>(&to), sizeof(to));
  gAskSent++;
  gAskAt = millis();
}

void startScan();

void startAsk() {
  gAskSock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (gAskSock < 0) {
    Serial.println("[MQTT] can't open a UDP socket - scanning instead");
    startScan();
    return;
  }
  int yes = 1;
  setsockopt(gAskSock, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
  fcntl(gAskSock, F_SETFL, fcntl(gAskSock, F_GETFL, 0) | O_NONBLOCK);
  sockaddr_in any = {};
  any.sin_family = AF_INET;
  any.sin_port = 0;
  any.sin_addr.s_addr = htonl(INADDR_ANY);
  bind(gAskSock, reinterpret_cast<sockaddr *>(&any), sizeof(any));
  gAskSent = 0;
  gDisc = Disc::Asking;
  Serial.printf("[MQTT] asking the network for the broker (udp %u)\n", kDiscoveryPort);
  sendAsk();
}

void beginTrying(uint16_t port);

void pollAsk() {
  char buf[256];
  sockaddr_in from = {};
  socklen_t fromLen = sizeof(from);
  const int n = recvfrom(gAskSock, buf, sizeof(buf) - 1, 0, reinterpret_cast<sockaddr *>(&from), &fromLen);
  if (n > 0) {
    buf[n] = 0;
    JsonDocument a;
    if (!deserializeJson(a, buf) && String(a["nodrige"] | "") == "here") {
      const uint16_t port = a["mqtt"]["port"] | 0;
      const bool tls = a["mqtt"]["tls"] | false;
      const String host = ipText(ntohl(from.sin_addr.s_addr));
      if (port && tls == gBrokerTls) {
        Serial.println("[MQTT] " + host + " answered: broker on port " + String(port));
        gCoreAnswer = host;
        closeAsk();
        gCandidates = {host};
        beginTrying(port);
        return;
      }
    }
  }
  if (millis() - gAskAt < kAskWaitMs) return;
  if (gAskSent < kAskTries) {
    sendAsk();
    return;
  }
  closeAsk();
  Serial.println("[MQTT] nobody answered - scanning the network for the broker's port");
  startScan();
}

// 2. Scan: a quick TCP connect to the broker's port on every address of the
// subnet (a /24 at most), a few at a time. Whatever accepts is a candidate.
void startScan() {
  const uint32_t ip = hostOrder(WiFi.localIP());
  uint32_t mask = hostOrder(WiFi.subnetMask());
  if (mask < 0xFFFFFF00) mask = 0xFFFFFF00;  // wider subnets: just our /24
  const uint32_t net = ip & mask;
  gScanNext = gScanFirst = net + 1;
  gScanLast = (net | ~mask) - 1;
  gScanSelf = ip;
  gCandidates.clear();
  closeProbes();
  gScanRefused = gScanTimedOut = gScanNoSocket = 0;
  gDisc = Disc::Scanning;
  Serial.println("[MQTT] scanning " + ipText(gScanNext) + " - " + ipText(gScanLast) + " for port " +
                 String(gBrokerPort));
}

// Done when the connect finished (open, or refused) or timed out.
bool probeDone(Probe &p, bool &open) {
  fd_set w, e;
  FD_ZERO(&w);
  FD_ZERO(&e);
  FD_SET(p.fd, &w);
  FD_SET(p.fd, &e);
  timeval tv = {0, 0};
  if (select(p.fd + 1, nullptr, &w, &e, &tv) > 0) {
    int err = 0;
    socklen_t len = sizeof(err);
    getsockopt(p.fd, SOL_SOCKET, SO_ERROR, &err, &len);
    open = err == 0;
    if (!open) gScanRefused++;
    return true;
  }
  open = false;
  if (millis() - p.startedAt < kScanConnectMs) return false;
  gScanTimedOut++;
  return true;
}

void pollScan() {
  bool busy = false;
  for (Probe &p : gProbes) {
    if (p.fd >= 0) {
      bool open = false;
      if (probeDone(p, open)) {
        if (open) {
          Serial.println("[MQTT]   port " + String(gBrokerPort) + " open at " + ipText(p.ip));
          gCandidates.push_back(ipText(p.ip));
        }
        close(p.fd);
        p = {};
      } else {
        busy = true;
        continue;
      }
    }
    while (gScanNext <= gScanLast && gScanNext == gScanSelf) gScanNext++;
    if (gScanNext > gScanLast) continue;
    const int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd < 0) {  // out of sockets for now: this address again next poll
      gScanNoSocket++;
      continue;
    }
    const uint32_t target = gScanNext++;
    fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
    sockaddr_in to = {};
    to.sin_family = AF_INET;
    to.sin_port = htons(gBrokerPort);
    to.sin_addr.s_addr = htonl(target);
    const int r = connect(fd, reinterpret_cast<sockaddr *>(&to), sizeof(to));
    if (r == 0 || errno == EINPROGRESS) {
      p.fd = fd;
      p.ip = target;
      p.startedAt = millis();
      busy = true;
    } else {
      gScanRefused++;
      close(fd);
    }
  }
  if (busy || gScanNext <= gScanLast) return;
  Serial.printf("[MQTT] scan done: %u open, %d refused, %d no answer%s\n", (unsigned)gCandidates.size(),
                gScanRefused, gScanTimedOut,
                gScanNoSocket ? (", " + String(gScanNoSocket) + " waits for a socket").c_str() : "");
  if (gCandidates.empty()) {
    Serial.println("[MQTT] no broker found on the network - trying again in 60 s");
    gLastOutcome = "no server found";
    gDisc = Disc::Idle;
    return;
  }
  beginTrying(gBrokerPort);
}

// 3. Try: point the client at each candidate until one accepts the login.
// None did: back to the saved address, and search again later.
void tryNext() {
  while (gCandIdx < gCandidates.size()) {
    const String host = gCandidates[gCandIdx++];
    Serial.println("[MQTT] trying the broker at " + host + ":" + String(gCandPort));
    gLoginRefused = false;
    restartClientAt(host, gCandPort);
    gTryAt = millis();
    return;
  }
  if (gLoginRefused) {
    Serial.println("[MQTT] no broker accepted the login - back to " + gOrigHost + ", trying again in 60 s");
    gLastOutcome = "login refused";
  } else {
    Serial.println("[MQTT] the broker didn't answer - back to " + gOrigHost + ", trying again in 60 s");
    gLastOutcome = "not answering";
  }
  gCandidates.clear();
  gDisc = Disc::Idle;
  restartClientAt(gOrigHost, gOrigPort);
}

void beginTrying(uint16_t port) {
  gCandPort = port;
  gCandIdx = 0;
  gDisc = Disc::Trying;
  tryNext();
}

void pollTrying() {
  if (gMqttConnected) {
    Serial.println("[MQTT] logged in at " + gBrokerHost + ":" + String(gBrokerPort) + " - broker found");
    gCandidates.clear();
    gDisc = Disc::Idle;
    gMoveReady = gBrokerHost != gOrigHost || gBrokerPort != gOrigPort;
    return;
  }
  if (millis() - gTryAt >= kTryLoginMs) tryNext();
}

void discoveryPoll() {
  if (!gClient) return;
  switch (gDisc) {
    case Disc::Asking:
    case Disc::Scanning:
      if (gMqttConnected) {  // the saved broker came back meanwhile
        Serial.println("[MQTT] connected again - search stopped");
        discoveryCancel();
        return;
      }
      if (gDisc == Disc::Asking) pollAsk();
      else pollScan();
      return;
    case Disc::Trying:
      pollTrying();
      return;
    case Disc::Idle:
      break;
  }
  if (gMqttConnected || WiFi.status() != WL_CONNECTED) {
    gSearchNow = false;
    return;
  }
  const uint32_t now = millis();
  const uint32_t since = gOfflineSince;
  const bool due = gSearchNow || (since && now - since >= kDiscoverAfterMs &&
                                  (!gLastDiscovery || now - gLastDiscovery >= kDiscoverEveryMs));
  if (!due) return;
  gSearchNow = false;
  gLastDiscovery = now;
  gOrigHost = gBrokerHost;
  gOrigPort = gBrokerPort;
  gCoreAnswer = "";
  Serial.println("[MQTT] broker not reachable at " + gBrokerHost + ":" + String(gBrokerPort) + " - searching");
  if (gScanOnly) {
    gScanOnly = false;
    startScan();
  } else {
    startAsk();
  }
}

void netDiscoveryReset(const String &host, uint16_t port, bool tls) {
  gBrokerHost = host;
  gBrokerPort = port;
  gBrokerTls = tls;
  if (gKeepSearch) return;  // the search moving the client: keep its state
  discoveryCancel();
  gLastDiscovery = 0;
  gMoveReady = false;
  gCoreAnswer = "";
  gLastOutcome = "";
}
} // namespace

void netMqttStop() {
  if (!gKeepSearch) discoveryCancel();  // its client is going away
  gOfflineSince = 0;
  if (gClient) {
    // Stopping a client that is mid-reconnect (broker unreachable) blocks
    // until its task notices — ~5s, which is the loop watchdog's limit, so
    // that path rebooted the board. Pause the watchdog for the stop only.
    disableLoopWDT();
    esp_mqtt_client_stop(gClient);
    esp_mqtt_client_destroy(gClient);
    enableLoopWDT();
    gClient = nullptr;
  }
  gMqttConnected = false;
  gCommandsTopic = "";
  gMessagesTopic = "";
  gConfigTopic = "";
  gResultsTopic = "";
  gCmdHead = 0;
  gCmdCount = 0;
  // The client (and its task) is gone, so nothing else touches these now.
  free(gCfgAssembly);
  gCfgAssembly = nullptr;
  free(gCfgReady);
  gCfgReady = nullptr;
}

MqttResult netConnectMqttAndTestEcho(const String &host, uint16_t port, bool useTls,
                                      const String &clientId, const String &username,
                                      const String &password, uint32_t timeoutMs,
                                      const std::function<void()> &onPoll) {
  // Never two clients at once — see net.h.
  netMqttStop();

  MqttResult result;
  gMqttConnected = false;
  gMqttError = false;
  gMqttEchoReceived = false;
  gEchoTopic = clientId + "/poc-echo";

  String uri = String(useTls ? "mqtts://" : "mqtt://") + host + ":" + String(port);

  esp_mqtt_client_config_t cfg = {};
  cfg.broker.address.uri = uri.c_str();
  cfg.credentials.client_id = clientId.c_str();
  if (username.length() > 0) {
    cfg.credentials.username = username.c_str();
  }
  if (password.length() > 0) {
    cfg.credentials.authentication.password = password.c_str();
  }
  if (useTls) {
    // POC simplification: skip certificate verification rather than pin a
    // CA cert. docs/ARCHITECTURE.md §8 requires cert pinning for the real
    // app — do not carry this flag forward past the POC.
    cfg.broker.verification.skip_cert_common_name_check = true;
    cfg.broker.verification.certificate = nullptr;
  }

  // esp_mqtt_client_init copies every string out of cfg, so the locals above
  // only need to outlive this call.
  esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
  if (!client) {
    result.errorReason = "client init failed";
    return result;
  }
  esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, mqttEventHandler, nullptr);
  esp_mqtt_client_start(client);
  gClient = client;

  const uint32_t start = millis();
  while (!gMqttConnected && !gMqttError && (millis() - start) < timeoutMs) {
    if (onPoll) onPoll();
    delay(20);
  }

  if (!gMqttConnected) {
    result.connected = false;
    result.errorReason = gMqttError ? "connect error (bad host/port/credentials?)" : "timeout";
    netMqttStop();
    return result;
  }

  result.connected = true;

  // Give the subscribe (fired in the CONNECTED handler) a moment to land
  // before publishing, then wait for the echo.
  delay(300);
  esp_mqtt_client_publish(client, gEchoTopic.c_str(), "hello", 0, 1, false);

  const uint32_t echoStart = millis();
  while (!gMqttEchoReceived && (millis() - echoStart) < 5000) {
    if (onPoll) onPoll();
    delay(20);
  }
  result.echoOk = gMqttEchoReceived;
  if (!result.echoOk) {
    result.errorReason = "connected, but no pub/sub echo (broker ACL or topic issue?)";
  }

  return result;
}

String netMqttBrokerText() {
  static const char *kState[] = {"", ", searching (asking)", ", searching (scanning)", ", searching (trying)"};
  return gBrokerHost + ":" + String(gBrokerPort) + (gMqttConnected ? ", connected" : ", not connected") +
         kState[static_cast<int>(gDisc)];
}

bool netMqttTryBroker(const String &host, uint16_t port, bool scanOnly) {
  if (!gClient || host.isEmpty()) return false;
  const String id = gBeginClientId, user = gBeginUser, pass = gBeginPass;
  const DeviceTopics topics = gBeginTopics;
  if (!netMqttBegin(host, port ? port : gBrokerPort, gBrokerTls, id, user, pass, topics)) return false;
  gScanOnly = scanOnly;
  return true;
}

void netMqttFindBroker() { gSearchNow = true; }

NetSearch netSearchStatus() {
  NetSearch r;
  if (!gClient) return r;
  const uint32_t now = millis();
  const uint32_t since = gOfflineSince;
  r.offlineMs = since ? now - since : 0;
  r.savedHost = gDisc == Disc::Idle ? gBrokerHost : gOrigHost;
  r.port = gDisc == Disc::Trying ? gCandPort : gBrokerPort;
  r.coreHost = gCoreAnswer;
  r.lastOutcome = gLastOutcome;
  switch (gDisc) {
    case Disc::Asking: r.phase = NetSearch::Asking; break;
    case Disc::Scanning:
      r.phase = NetSearch::Scanning;
      r.scanTotal = (int)(gScanLast - gScanFirst) + 1;
      r.scanDone = (int)(gScanNext - gScanFirst);
      if (r.scanDone > r.scanTotal) r.scanDone = r.scanTotal;
      break;
    case Disc::Trying:
      r.phase = NetSearch::Trying;
      r.host = gBrokerHost;
      break;
    case Disc::Idle:
      if (gMqttConnected) r.phase = NetSearch::Connected;
      else if (!gLastDiscovery) {
        r.phase = NetSearch::Saved;
        r.nextSearchMs = r.offlineMs >= kDiscoverAfterMs ? 0 : kDiscoverAfterMs - r.offlineMs;
      } else {
        r.phase = NetSearch::Waiting;
        const uint32_t ago = now - gLastDiscovery;
        r.nextSearchMs = ago >= kDiscoverEveryMs ? 0 : kDiscoverEveryMs - ago;
      }
      break;
  }
  if (gMqttConnected) r.host = gBrokerHost;
  return r;
}

uint32_t netOutageSince() {
  if (!gClient) return 0;
  return gMqttConnected ? gCoreOfflineSince : gLinkLostAt;
}

CoreState netCoreState() { return gMqttConnected ? gCoreState : CoreState::Unknown; }

bool netMqttTakeMovedBroker(String &host, uint16_t &port) {
  if (!gMoveReady) return false;
  gMoveReady = false;
  host = gBrokerHost;
  port = gBrokerPort;
  return true;
}

bool netMqttBegin(const String &host, uint16_t port, bool useTls, const String &clientId,
                  const String &username, const String &password, const DeviceTopics &t) {
  // Never two clients at once — see net.h.
  netMqttStop();
  if (host.length() == 0 || t.commands.length() == 0 || t.messages.length() == 0) return false;

  gMqttConnected = false;
  gMqttError = false;
  gEchoTopic = "";
  // Topics first: the CONNECTED handler subscribes to them, on the first
  // connect and every reconnect after.
  gCommandsTopic = t.commands;
  gMessagesTopic = t.messages;
  gConfigTopic = t.config;
  gResultsTopic = t.commandResults;
  gStatusTopic = t.status;
  gTelemetryTopic = t.telemetry;
  gLogTopic = t.log;

  const String uri = String(useTls ? "mqtts://" : "mqtt://") + host + ":" + String(port);
  esp_mqtt_client_config_t cfg = {};
  cfg.broker.address.uri = uri.c_str();
  cfg.credentials.client_id = clientId.c_str();
  if (username.length() > 0) cfg.credentials.username = username.c_str();
  if (password.length() > 0) cfg.credentials.authentication.password = password.c_str();
  if (useTls) {
    // POC simplification, as in netConnectMqttAndTestEcho().
    cfg.broker.verification.skip_cert_common_name_check = true;
    cfg.broker.verification.certificate = nullptr;
  }
  // Keep trying while the broker (or Wi-Fi) is away; the panel works offline
  // meanwhile and lights its remote features up again on connect.
  cfg.network.reconnect_timeout_ms = 5000;
  // Whole commands in one DATA event (only config pushes are reassembled).
  cfg.buffer.size = 2048;
  // Last will: the broker publishes this (retained) if we vanish.
  static const char *kOffline = "{\"state\":\"offline\"}";
  if (gStatusTopic.length() > 0) {
    cfg.session.last_will.topic = gStatusTopic.c_str();
    cfg.session.last_will.msg = kOffline;
    cfg.session.last_will.qos = 1;
    cfg.session.last_will.retain = 1;
  }

  esp_mqtt_client_handle_t client = esp_mqtt_client_init(&cfg);
  if (!client) return false;
  esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, mqttEventHandler, nullptr);
  gOfflineSince = millis() | 1;
  if (!gKeepSearch || !gLinkLostAt) gLinkLostAt = millis() | 1;
  esp_mqtt_client_start(client);
  gClient = client;
  netDiscoveryReset(host, port, useTls);
  gBeginClientId = clientId;
  gBeginUser = username;
  gBeginPass = password;
  gBeginTopics = t;
  Serial.println("[MQTT] client started for " + uri + " (connects/reconnects in the background)");
  return true;
}

// Background Wi-Fi: once given the credentials, re-issues the connect every
// kWifiRetryMs while not connected (the driver's own auto-reconnect only
// covers drops after a successful connect, not a failed first attempt).
namespace {
constexpr uint32_t kWifiRetryMs = 20000;
String gWifiSsid, gWifiPass;
uint32_t gWifiLastTry = 0;
bool gWifiWasConnected = false;
} // namespace

void netWifiKeepConnected(const String &ssid, const String &password) {
  gWifiSsid = ssid;
  gWifiPass = password;
  gWifiLastTry = millis();
  gWifiWasConnected = WiFi.status() == WL_CONNECTED;
  WiFi.setAutoReconnect(true);
}

void netWifiPoll() {
  discoveryPoll();
  if (gWifiSsid.length() == 0) return;
  const bool connected = WiFi.status() == WL_CONNECTED;
  if (connected != gWifiWasConnected) {
    gWifiWasConnected = connected;
    Serial.println(connected ? "[Wi-Fi] connected (" + WiFi.localIP().toString() + ")"
                             : String("[Wi-Fi] lost - retrying in the background"));
  }
  if (!connected && millis() - gWifiLastTry >= kWifiRetryMs) {
    gWifiLastTry = millis();
    WiFi.mode(WIFI_STA);
    WiFi.begin(gWifiSsid.c_str(), gWifiPass.c_str());  // returns at once
  }
}

bool netWifiConnected() { return WiFi.status() == WL_CONNECTED; }

void netMqttSetStatusInfo(const String &jsonFields) { gStatusInfo = jsonFields; }

bool netMqttStartDeviceTopics(const DeviceTopics &t) {
  if (!gClient || t.commands.length() == 0 || t.messages.length() == 0) return false;
  gCommandsTopic = t.commands;
  gMessagesTopic = t.messages;
  gConfigTopic = t.config;
  gResultsTopic = t.commandResults;
  // If currently disconnected, the CONNECTED handler subscribes on reconnect.
  if (gMqttConnected) {
    esp_mqtt_client_subscribe(gClient, gCommandsTopic.c_str(), 1);
    if (gConfigTopic.length() > 0) esp_mqtt_client_subscribe(gClient, gConfigTopic.c_str(), 1);
  }
  return true;
}

bool netMqttTakeCommand(String &payloadOut) {
  if (gCmdCount == 0) return false;
  char local[kMaxCommandLen + 1];
  portENTER_CRITICAL(&gCmdMux);
  memcpy(local, gCmdQueue[gCmdHead], sizeof(local));
  gCmdHead = (gCmdHead + 1) % kCmdQueueLen;
  gCmdCount--;
  portEXIT_CRITICAL(&gCmdMux);
  payloadOut = local;
  return true;
}

bool netMqttPublishEvent(const String &json, int qos) {
  if (!gClient || !gMqttConnected || gMessagesTopic.length() == 0) return false;
  return esp_mqtt_client_publish(gClient, gMessagesTopic.c_str(), json.c_str(), json.length(),
                                 qos, false) >= 0;
}

bool netMqttTakeConfig(String &payloadOut) {
  if (!gCfgReady) return false;
  portENTER_CRITICAL(&gCmdMux);
  char *doc = gCfgReady;
  gCfgReady = nullptr;
  portEXIT_CRITICAL(&gCmdMux);
  if (!doc) return false;
  payloadOut = doc;
  free(doc);
  return true;
}

bool netMqttPublishResult(const String &json) {
  if (!gClient || !gMqttConnected || gResultsTopic.length() == 0) return false;
  return esp_mqtt_client_publish(gClient, gResultsTopic.c_str(), json.c_str(), json.length(), 1,
                                 false) >= 0;
}

bool netMqttPublishDiag(DiagTopic topic, const char *payload, size_t len) {
  const String &t = topic == DiagTopic::Telemetry ? gTelemetryTopic : gLogTopic;
  if (!gClient || !gMqttConnected || t.length() == 0) return false;
  return esp_mqtt_client_publish(gClient, t.c_str(), payload, len, 0, false) >= 0;
}

bool netMqttIsConnected() { return gClient != nullptr && gMqttConnected; }
