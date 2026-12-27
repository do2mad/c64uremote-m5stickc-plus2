// ============================================================================
//  C64uRemote  -  M5StickC Plus2  +  Unit RFID2 (WS1850S) on the Grove port
// ----------------------------------------------------------------------------
//  Remote control for the Commodore 64 Ultimate (c64u) / Ultimate64 Elite-II
//  via the ReST API of the Ultimate firmware (3.11 and newer).
//
//  Based on the original idea by Karl Prosser (@klumsy)
//      https://github.com/ReadyOS-C64/C64uRemote
//  extended by Martin Oswald (@mad) - https://1MHz.de
//
//  License: MIT - see LICENSE in the project root.
//    Copyright (c) 2026 Karl Prosser  (original project C64uRemote,
//                                      https://github.com/ReadyOS-C64/C64uRemote)
//    Copyright (c) 2026 Martin Oswald (port and extensions)
//
//  New compared to the first StickC version:
//    * Unit RFID2 (WS1850S, I2C 0x28) on the Grove port HY2.0-4P - optional.
//      The reader is detected at startup; if absent, everything stays as before.
//        - READ WiFi cards: SSID and password go straight into the device,
//          without reflashing. Format identical to M5Dial and Core.
//        - Read and run command cards (CMD): Reset, Reboot,
//          Ultimate menu, PowerOff (with prompt) and CPU switching.
//        - WRITE cards: command cards and WiFi cards.
//      Path cards (games) need a microSD and are therefore
//      reserved for Core / M5Dial - the Stick says so politely.
//    * Up to four WiFi credentials in internal memory (NVS). At startup
//      the device picks the network with the best signal.
//    * Setup portal: own access point, entry in the browser - the
//      way out when no WiFi card is at hand.
//    * build_env.h now only supplies the INITIAL VALUES for the first boot.
//
//  The MiniJoyC (HAT port, I2C G0/G26) stays supported unchanged and
//  runs on its own bus - joystick and RFID2 do not disturb each other.
//
//  Memory note: the ESP32-PICO-V3-02 has 2 MB of PSRAM in the package, and
//  that is where the two logo caches (240*135*2 = 64 kB each) live. While
//  the setup portal runs they are released and re-created afterwards - the
//  access point and the web server need the internal heap.
// ============================================================================

#include <M5Unified.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <lwip/sockets.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <Wire.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <esp_wifi.h>
#include <esp_netif.h>
#include <esp_netif_sta_list.h>
#include <MFRC522_I2C.h>
#include <esp_ota_ops.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include <mbedtls/pk.h>
#include <mbedtls/md.h>
#include <mbedtls/base64.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <strings.h>

#if __has_include("build_env.h")
#include "build_env.h"
#else
#define C64U_WIFI_SSID ""
#define C64U_WIFI_PASSWORD ""
#define C64U_TARGET_HOST "192.168.0.64"
#define C64U_TARGET_PASSWORD ""
#endif

//#include "commodore_logo_rgb565.h"   // commodore logo by Karl Prosser
#include "1MHz_logo_rgb565.h"     //1Mhz.de logo by mad

namespace {

// ---------------------------------------------------------------------------
// Firmware version. Keep it up to date with every release - it is shown on
// the status page and in the boot log and belongs to the CHANGELOG entry.
// ---------------------------------------------------------------------------
constexpr const char* kFwVersion = "1.7.0";
constexpr const char* kFwDate    = "2026-12-27";

// ------------------------------------------------------------
// Time and UI constants
// ------------------------------------------------------------
constexpr uint32_t kModalMs = 1400;
constexpr uint32_t kApiRetryDelayMs  = 250;    // pause before the second attempt
constexpr uint32_t kHttpTimeoutMs = 2500;
// Limit for setting up the connection to the c64u, per attempt. If no
// connection comes about, up to two more attempts follow (kApiConnectAttempts).
constexpr uint32_t kHttpConnectTimeoutMs = 1500;
// In the direct network the c64u is one radio hop away - 1 s is enough.
constexpr uint32_t kHttpConnectDirectMs  = 1000;
// How often a failed connection setup is tried (in total).
constexpr uint8_t  kApiConnectAttempts   = 3;
constexpr uint32_t kWiFiRetryMs = 10000;
constexpr uint32_t kConnectionProbeMs = 15000;
constexpr uint32_t kFrameMs = 33;
constexpr uint32_t kDoublePressMs = 300;
constexpr uint32_t kHomeEffectMs = 5000;
constexpr uint32_t kHomeLongEffectMs = 7000;
constexpr uint32_t kHomeStaticMs = 1000;
constexpr size_t kMaxCpuChoices = 16;
constexpr size_t kMaxKernalChoices = 24;
constexpr size_t kMaxJoyChoices = 6;

// MiniJoyC: treat as offline only after several read errors
constexpr uint8_t kJoyOfflineThreshold = 6;

// If the Stick button reacts inverted: set to true
constexpr bool kJoyButtonActiveLow = false;

// PowerOff must be confirmed a second time within this time window
constexpr uint32_t kPowerOffConfirmMs = 2000;

// ------------------------------------------------------------
// I2C pins for the MiniJoyC
// SDA -> G0
// SCL -> G26
// ------------------------------------------------------------
constexpr int kI2cSdaPin = 0;
constexpr int kI2cSclPin = 26;

// ------------------------------------------------------------
// Unit RFID2 (WS1850S) on the Grove port HY2.0-4P
//   SDA -> G32   SCL -> G33   (own bus: Wire1)
// This keeps the MiniJoyC undisturbed on Wire (G0/G26).
// ------------------------------------------------------------
constexpr int     kRfidSdaPin = 32;
constexpr int     kRfidSclPin = 33;
constexpr uint8_t kRfidAddr   = 0x28;

// Background polling interval and lockout time, so that the same card
// left on the reader is not triggered over and over.
constexpr uint32_t kRfidPollMs    = 250;
constexpr uint32_t kRfidRepeatMs  = 2500;

// ------------------------------------------------------------
// WiFi management
// ------------------------------------------------------------
constexpr size_t   kWifiProfileMax = 4;         // saved networks
constexpr uint32_t kPortalIdleMs   = 300000;    // Stop the portal after 5 min
constexpr uint32_t kPortalCloseMs  = 2500;      // Run-on time after saving
constexpr uint32_t kWifiCardConnectMs = 8000;   // Wait time after a WiFi card

constexpr const char* kPortalSsid    = "C64uRemote-Setup";
constexpr const char* kPortalPass    = "c64ultimate";
constexpr uint8_t     kPortalDnsPort = 53;

// ---------------------------------------------------------------------------
// Direct mode
//
// For meetings without a router: the StickC opens its own WiFi and the
// c64u joins it. The c64u can only remember one network - so the SSID and
// password of the direct network are entered there once.
//
//   StickC  <net>.1     access point, hands out addresses via DHCP
//   c64u    <net>.64    first address the DHCP server hands out
//
// If another device (e.g. a phone) connects first, it gets
// .64 and the c64u the next one. The status test then tries all connected
// devices in turn until the c64u answers.
//
// A second device (M5Dial, M5Core ...) can join the direct network as a
// normal WiFi client. When it recognises the direct network's SSID, it also
// addresses the c64u at <net>.64 - the home address is kept.
// ---------------------------------------------------------------------------
constexpr const char* kDirectSsidDef    = "C64uRemote-Direct";
constexpr const char* kDirectPassDef    = "c64ultimate";
constexpr const char* kDirectNetDef     = "192.168.4";
constexpr const char* kDirectNetAlt     = "192.168.2";   // second choice in the menu
constexpr uint8_t     kDirectApHost     = 1;
constexpr uint8_t     kDirectC64Host    = 64;
constexpr uint8_t     kDirectChannel    = 6;
constexpr uint8_t     kDirectMaxClients = 8;
constexpr size_t      kDirectCandMax    = 11;    // .64 + up to ten devices

// ------------------------------------------------------------
// MiniJoyC I2C address and registers
// ------------------------------------------------------------
constexpr uint8_t kMiniJoyAddr = 0x54;
constexpr uint8_t kRegJoyX = 0x20;
constexpr uint8_t kRegJoyY = 0x21;
constexpr uint8_t kRegJoyButton = 0x30;
constexpr uint8_t kRegJoyRgbLed = 0x40;

// ------------------------------------------------------------
// Switching thresholds for all MiniJoyC directions 
// ------------------------------------------------------------
constexpr int kJoyThreshold = 100;

// ------------------------------------------------------------
// Menu entries
// ------------------------------------------------------------

// Order of the main menu. The names keep the handling in
// handleMenuSelect() from shifting when an entry is inserted.
enum MenuId : uint8_t {
  kMenuPowerOff = 0,
  kMenuCpuSpeed,
  kMenuKernal,
  kMenuConfig,
  kMenuNfc,
  kMenuWifi,
  kMenuJoySwap,
  kMenuStatus,
  kMenuSettings,
  kMenuIdCount
};

constexpr const char* kMenuItems[] = {
    "PowerOff",
    "CPU Speed",
    "Kernal",
    "Config",
    "NFC / RFID",
    "WiFi",
    "Joystick Swap",
    "Status",
    "Settings",
};

// Setup list. Here too there are names instead of raw indices.
enum SettingsId : uint8_t {
  kSetAutoNfc = 0,
  kSetCardConfirm,     // Prompt time of the PowerOff command card (NFC cmd)
  kSetAnimations,
  kSetEffect,
  kSetJoyOverlay,
  kSetJoyLed,
  kSetJoyLedBright,
  kSetJoyThreshold,
  kSetAnimSpeed,
  kSetEffectTime,
  kSetStaticTime,
  kSetBrightness,
  kSetJoystick,        // port mapping in the c64u (config "Joystick Swapper")
  kSetFwUpdate,        // firmware update from the internet
  kSetAutoUpdate,      // look for new firmware in the background once a day
  kSetFactoryReset,
  kSetItemCount
};

constexpr const char* kDisplayMenuItems[] = {
    "Auto-NFC",
    "NFC-Cmd PowOff",
    "Animations",
    "Effect",
    "Joy Overlay",
    "Joy LED",
    "Joy LED Bright",
    "Joy Threshold",
    "Anim Speed",
    "Effect Time",
    "Static Time",
    "Brightness",
    "c64u Joystick",
    "Firmware update",
    "Update check",
    "Factory Reset",
};
constexpr size_t kDisplayMenuCount = sizeof(kDisplayMenuItems) / sizeof(kDisplayMenuItems[0]);
static_assert(kDisplayMenuCount == static_cast<size_t>(kSetItemCount),
              "kDisplayMenuItems and SettingsId are out of sync");
constexpr size_t kMenuCount = sizeof(kMenuItems) / sizeof(kMenuItems[0]);
String otaSettingValue();
void   otaOpenPage(uint32_t now);
// "new firmware" notice until the update page has been opened once.
bool   gOtaNotice = false;
String kernalLabel(const String& file);
String     gCfgCardFiles[24];      // .cfg files from /Flash/config for the card list
size_t     gCfgCardCount  = 0;
String gOtaNoticeVersion;
static_assert(kMenuCount == static_cast<size_t>(kMenuIdCount),
              "kMenuItems and MenuId are out of sync");

// NFC / RFID submenu
enum NfcMenuId : uint8_t {
  kNfcRead = 0,        // Tap card and execute
  kNfcWriteCmd,        // Write command card
  kNfcWriteWifi,       // Write WiFi credentials to a card
  kNfcMenuCount
};

constexpr const char* kNfcMenuItems[kNfcMenuCount] = {
    "Read card",
    "CMD card",
    "WiFi to card",
};

// WiFi submenu
enum WifiMenuId : uint8_t {
  kWifiDirect = 0,     // direct mode on/off (own access point)
  kWifiDirectNet,      // address range of the direct network
  kWifiDirectNum,      // number of the direct network (several devices at one table)
  kWifiFromCard,       // read credentials from an NFC card
  kWifiPortal,         // Start the setup portal
  kWifiSavedList,      // saved networks: connect
  kWifiToCard,         // write the current credentials to a card
  kWifiDeleteOne,      // discard a single network
  kWifiDeleteAll,      // discard all networks
  kWifiMenuCount
};

constexpr const char* kWifiMenuItems[kWifiMenuCount] = {
    "Direct mode",
    "Direct net",
    "Direct no.",
    "From NFC card",
    "Setup portal",
    "Saved",
    "To NFC card",
    "Delete network",
    "Delete all",
};

enum class ScreenMode : uint8_t {
  Home,
  Menu,
  CpuMenu,
  Status,
  DisplaySettings,
  NfcMenu,        // NFC / RFID submenu
  NfcRead,        // Tap card -> run its content
  CmdPick,        // Select the command to put on the card
  NfcWrite,       // Tap card -> write text
  WifiMenu,       // WiFi submenu
  WifiCard,       // Tap card -> read credentials
  WifiSaved,      // saved networks
  WifiPortal,     // Setup access point is running
  WifiDirect,     // direct mode: show credentials for the c64u
  KernalMenu,
  ConfigMenu,
  CfgAsk,
  CfgBrowse,
  FwUpdate,
  Busy,
};

// What a card can hold when it is not a file path.
// The card then holds e.g. "CMD:RESET" or "CMD:CPU=10".
enum class CardCmd : uint8_t {
  None,
  Reset,
  Reboot,
  UltiMenu,
  PowerOff,        // Argument = confirmation time in seconds, 0 = immediately
  DeviceOff,       // switch the Stick itself off ("CMD:M5OFF")
  CpuSpeed,        // Argument = desired value, e.g. "10"
  JoySwap,         // Argument = target value; without one it toggles
  Kernal,          // argument = ROM file on the c64u, e.g. "JiffyDOS_C64.bin"
  Config,          // argument = .cfg file on the c64u (no path: /Flash/config/)
  Direct,          // argument = network (e.g. "192.168.4") or OFF; none = toggle
};

struct CardCommand {
  CardCmd cmd = CardCmd::None;
  String  arg;                 // PowerOff: seconds, CpuSpeed: MHz, JoySwap: target
  bool    hasArg = false;
};

// Card family - it decides how reading and writing are done.
enum class CardKind : uint8_t { None, Classic, Ultralight };

// Reader background polling on the home screen
enum class AutoNfcMode : uint8_t { Off, Slow, Normal, Fast };

// One stored WiFi profile
struct WifiProfile {
  String ssid;
  String pass;
};

enum class HomeMode : uint8_t {
  Static,
  Water,
  RotoZoom,
  SineWave,
  RippleBump,
  RasterBars,
};

enum class JoyDir : uint8_t {
  Center,
  Up,
  Down,
  Left,
  Right,
};

enum class DisplayEffectMode : uint8_t {
  Auto,
  Static,
  Water,
  RotoZoom,
  SineWave,
  RippleBump,
  RasterBars,
};

enum class AnimationSpeedMode : uint8_t {
  Slow,
  Normal,
  Fast,
};

enum class EffectDurationMode : uint8_t {
  Short,
  Normal,
  Long,
};

enum class StaticDurationMode : uint8_t {
  Short,
  Normal,
  Long,
};

enum class JoyThresholdMode : uint8_t {
  Threshold40,
  Threshold60,
  Threshold80,
  Threshold100,
};

// ------------------------------------------------------------
// Status / data structures
// ------------------------------------------------------------

struct ApiResponse {
  bool transportOk = false;
  bool jsonOk = false;
  bool apiOk = false;
  int httpCode = -1;
  String body;
  String errors;
};

struct ConnectionState {
  bool wifiConnected = false;
  bool targetReachable = false;
  bool authOk = false;
  String detail = "Not tested";
};

struct HomeDemoState {
  HomeMode mode = HomeMode::Static;
  uint8_t nextEffectIndex = 0;
  uint32_t startedAtMs = 0;
  uint32_t pausedAtMs = 0;
  bool frameDirty = true;
};

struct SettingsState {
  // Display/control options that are stored permanently in flash.
  bool animationsEnabled = true;
  DisplayEffectMode effectMode = DisplayEffectMode::Auto;
  bool joyOverlayEnabled = true;
  bool joyLedEnabled = true;
  bool autoUpdate = true;
  uint8_t joyLedBrightness = 96;
  JoyThresholdMode joyThreshold = JoyThresholdMode::Threshold100;
  AnimationSpeedMode animationSpeed = AnimationSpeedMode::Normal;
  EffectDurationMode effectDuration = EffectDurationMode::Normal;
  StaticDurationMode staticDuration = StaticDurationMode::Normal;
  uint8_t brightness = 160;

  // Interval of the RFID reader background polling
  AutoNfcMode autoNfc = AutoNfcMode::Normal;
  // How long to wait for the confirmation after a PowerOff card
  // command (seconds). Within that time the card must be tapped again
  // or a button pressed.
  uint8_t cardConfirmS = 8;
};

struct JoyState {
  bool present = false;
  int8_t x = 0;
  int8_t y = 0;
  bool button = false;
  uint8_t failCount = 0;

  JoyDir dir = JoyDir::Center;
  JoyDir lastDir = JoyDir::Center;

  bool buttonLast = false;
};

struct AppState {
  ScreenMode screen = ScreenMode::Home;
  int menuIndex = 0;
  int cpuIndex = 0;
  int displaySettingsIndex = 0;
  int nfcMenuIndex = 0;
  int wifiMenuIndex = 0;
  int wifiSavedIndex = 0;
  int cmdIndex = 0;

  String cpuCategory;
  String cpuItem;
  String currentCpuValue = "Unknown";
  bool cpuPathKnown = false;
  String cpuWireOptions[kMaxCpuChoices];
  String cpuDisplayOptions[kMaxCpuChoices];
  size_t cpuChoiceCount = 0;
  String kernalOptions[kMaxKernalChoices];
  size_t kernalChoiceCount = 0;
  String currentKernal;
  int    kernalIndex = 0;
  ScreenMode returnScreen = ScreenMode::Home;
  String   busyTitle;
  String   busyDetail;
  size_t   busySent  = 0;
  size_t   busyTotal = 0;
  uint32_t lastInteractionMs = 0;

  String joyCategory;
  String joyItem;
  String joyValue;
  bool joyPathKnown = false;
  String joyOptions[kMaxJoyChoices];
  size_t joyChoiceCount = 0;

  bool configReady = false;
  ConnectionState connection = {};

  String modalText;
  uint16_t modalColor = TFT_WHITE;
  uint32_t modalUntilMs = 0;
  bool lastModalVisible = false;

  uint32_t lastWiFiAttemptMs = 0;
  uint32_t lastConnectionProbeMs = 0;

  bool pendingSoftReset = false;
  uint32_t pendingSoftResetAtMs = 0;

  bool pendingPowerOff = false;
  uint32_t pendingPowerOffAtMs = 0;

  // ---- RFID / NFC -------------------------------------------------------
  bool     rfidReady   = false;          // Reader found at startup
  String   rfidHint    = "";             // Text on the card screen
  String   pendingCardText;              // what should go on the card when writing
  String   lastCardUid;                  // last seen card
  uint32_t lastCardMs  = 0;
  uint32_t lastRfidPollMs = 0;

  // Pending prompt of a PowerOff card command
  bool     cardPowerOffPending = false;
  uint32_t cardPowerOffUntilMs = 0;
  String   cardPowerOffUid;

  // ---- WiFi -------------------------------------------------------------
  bool     wifiSavedDelete = false;      // List in delete mode
  bool     portalActive    = false;
  uint32_t portalStartedMs = 0;
  uint32_t portalSavedMs   = 0;
  String   wifiPendingSsid;              // Network whose connection we are waiting for
  uint32_t wifiPendingMs   = 0;

  HomeDemoState home = {};
  JoyState joy = {};
  SettingsState settings = {};
} app;

// ------------------------------------------------------------
// Graphics / logo
// ------------------------------------------------------------
M5Canvas canvas(&M5.Display);
Preferences prefs;

// RFID2 sits on the second I2C bus (Grove port). The driver gets its
// instance assigned in initRfid().
MFRC522_I2C rfid(kRfidAddr, -1, &Wire1);

// Setup portal
WebServer gPortal(80);
DNSServer gPortalDns;

// Saved networks and target data (NVS)
WifiProfile gWifiProfiles[kWifiProfileMax];
size_t      gWifiCount = 0;
size_t      gWifiTry   = 0;      // which network is tried next
String      gTargetHost;
// Wake on LAN: WiFi MAC of the c64u ("AA:BB:CC:DD:EE:FF", empty = unknown).
// Learned from /v1/info when connecting, or taken from wifi.txt.
String      gC64Mac;
bool        gWolMissing      = false;   // c64u last seen missing
uint32_t    gWolMissingSince = 0;       // since when it is missing
bool        gWolOffered      = false;   // request already shown for this outage
bool        gWolAskOpen      = false;   // request "Wake c64u?" is open
bool        gWolAskYes       = true;    // choice in the request
bool        gWolAskArmed     = false;   // button pressed after opening
uint32_t    gWolAskOpenedMs  = 0;
uint32_t    gWolAskUntilMs   = 0;       // closes by itself
uint32_t    gWolWakeAtMs     = 0;       // time of the last wake-up
uint8_t     gWolRecheckIdx   = 0;
String normalizeMac(const String& text);
String      gTargetPass;
bool miniJoyReady = false;
uint16_t* plainLogoPixels = nullptr;
uint16_t* boxedLogoPixels = nullptr;
uint16_t logoRow[240] = {};

int homeInnerX() { return 22; }
int homeInnerY() { return 20; }
int homeInnerW() { return 196; }
int homeInnerH() { return 95; }

// ------------------------------------------------------------
// String / config helpers
// ------------------------------------------------------------
String trimCopy(const String& value) {
  String result = value;
  result.trim();
  return result;
}

String configString(const char* value) {
  return trimCopy(value == nullptr ? "" : value);
}

// Since WiFi setup moved into the device, the build_env.h values are
// only INITIAL VALUES: they apply until something is stored in NVS
// for the first time (WiFi card, setup portal).
const String& buildWifiSsid() { static const String v = configString(C64U_WIFI_SSID);     return v; }
const String& buildWifiPass() { static const String v = configString(C64U_WIFI_PASSWORD); return v; }
const String& buildHost()     { static const String v = configString(C64U_TARGET_HOST);   return v; }
const String& buildHostPass() { static const String v = configString(C64U_TARGET_PASSWORD); return v; }

// Direct mode (see kDirectSsidDef). Stored in the same NVS namespace
// as the WiFi profiles.
bool   gDirectMode = false;
String gDirectSsid = kDirectSsidDef;
String gDirectPass = kDirectPassDef;
String gDirectNet  = kDirectNetDef;      // the first three parts, e.g. "192.168.4"
String gDirectHost;                      // address currently used in the direct network
bool   gDirectApUp = false;              // direct mode access point is running

String directIp(uint8_t host) { return gDirectNet + "." + String(static_cast<unsigned>(host)); }

// Three numbers 0..255 separated by dots - nothing more is checked.
bool directNetValid(const String& net) {
  int parts = 0;
  int value = -1;
  for (size_t i = 0; i <= net.length(); ++i) {
    const char c = (i < net.length()) ? net[i] : '.';
    if (c == '.') {
      if (value < 0 || value > 255) return false;
      ++parts;
      value = -1;
    } else if (c >= '0' && c <= '9') {
      value = (value < 0 ? 0 : value * 10) + (c - '0');
      if (value > 255) return false;
    } else {
      return false;
    }
  }
  return parts == 3;
}

// Network name and signal strength of the WiFi connection, queried from the
// driver at most once per second. WiFi.SSID() and WiFi.RSSI() ask the WiFi
// driver on EVERY call (esp_wifi_sta_get_ap_info). targetHost() needs the
// network name and is called all the time - thousands of driver requests per
// second that put needless load on the radio.
constexpr uint32_t kStaInfoMs = 1000;
String   gStaSsidCache;
int32_t  gStaRssiCache = 0;
uint32_t gStaInfoMs    = 0;
bool     gStaInfoValid = false;

void refreshStaInfo() {
  const uint32_t now = millis();
  if (gStaInfoValid && now - gStaInfoMs < kStaInfoMs) return;
  wifi_ap_record_t ap;
  if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
    gStaSsidCache = String(reinterpret_cast<const char*>(ap.ssid));
    gStaRssiCache = ap.rssi;
  } else {
    gStaSsidCache = "";
    gStaRssiCache = 0;
  }
  gStaInfoMs    = now;
  gStaInfoValid = true;
}

const String& staSsid() {
  static const String kNone;
  if (WiFi.status() != WL_CONNECTED) { gStaInfoValid = false; return kNone; }
  refreshStaInfo();
  return gStaSsidCache;
}

// Connected as a normal WiFi client to another device's direct network?
bool onDirectNetAsClient() {
  return !gDirectMode && !gDirectSsid.isEmpty() &&
         WiFi.status() == WL_CONNECTED && staSsid() == gDirectSsid;
}

// Network usable: in direct mode our own access point, otherwise the
// connection to the stored WiFi.
bool netReady() { return gDirectMode ? gDirectApUp : (WiFi.status() == WL_CONNECTED); }

const String& targetHost() {
  if (gDirectMode || onDirectNetAsClient()) return gDirectHost;
  return gTargetHost;
}
const String& targetPassword() { return gTargetPass; }

bool hasWiFiConfig()   { return gWifiCount > 0; }
bool hasTargetConfig() { return gDirectMode || !gTargetHost.isEmpty(); }
bool configReady()     { return (gDirectMode || hasWiFiConfig()) && hasTargetConfig(); }

// ------------------------------------------------------------
// Colors / graphics
// ------------------------------------------------------------
uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}

uint16_t blend565(uint16_t from, uint16_t to, float t) {
  t = std::max(0.0f, std::min(1.0f, t));
  const uint8_t fromR = ((from >> 11) & 0x1Fu) << 3;
  const uint8_t fromG = ((from >> 5) & 0x3Fu) << 2;
  const uint8_t fromB = (from & 0x1Fu) << 3;
  const uint8_t toR = ((to >> 11) & 0x1Fu) << 3;
  const uint8_t toG = ((to >> 5) & 0x3Fu) << 2;
  const uint8_t toB = (to & 0x1Fu) << 3;
  return rgb565(static_cast<uint8_t>(fromR + (toR - fromR) * t),
                static_cast<uint8_t>(fromG + (toG - fromG) * t),
                static_cast<uint8_t>(fromB + (toB - fromB) * t));
}

void fitHeightRect(int srcW, int srcH, int dstX, int dstY, int dstW, int dstH,
                   int* outX, int* outY, int* outW, int* outH) {
  *outH = dstH;
  *outW = std::max(1, static_cast<int>((static_cast<float>(srcW) * static_cast<float>(dstH)) /
                                       static_cast<float>(srcH)));
  *outX = dstX + (dstW - *outW) / 2;
  *outY = dstY;
}

uint16_t logoSourcePixel(int x, int y) {
  x = std::max(0, std::min(kLogoSrcW - 1, x));
  y = std::max(0, std::min(kLogoSrcH - 1, y));
  return pgm_read_word(&commodore_logo_rgb565[y * kLogoSrcW + x]);
}

void fillPixels(uint16_t* pixels, int width, int height, uint16_t color) {
  for (int i = 0; i < width * height; ++i) {
    pixels[i] = color;
  }
}

void fillRectPixels(uint16_t* pixels, int width, int height, int x, int y, int w, int h, uint16_t color) {
  const int x0 = std::max(0, x);
  const int y0 = std::max(0, y);
  const int x1 = std::min(width, x + w);
  const int y1 = std::min(height, y + h);

  for (int yy = y0; yy < y1; ++yy) {
    uint16_t* row = pixels + yy * width;
    for (int xx = x0; xx < x1; ++xx) {
      row[xx] = color;
    }
  }
}

void drawLogoFitHeightToPixels(uint16_t* pixels, int width, int height, int dstX, int dstY, int dstW, int dstH) {
  int fitX = 0, fitY = 0, fitW = 0, fitH = 0;
  fitHeightRect(kLogoSrcW, kLogoSrcH, dstX, dstY, dstW, dstH, &fitX, &fitY, &fitW, &fitH);

  for (int y = 0; y < fitH; ++y) {
    const int dstRow = fitY + y;
    const int srcY = std::min(kLogoSrcH - 1, (y * kLogoSrcH) / fitH);
    uint16_t* row = pixels + dstRow * width;

    for (int x = 0; x < fitW; ++x) {
      const int srcX = std::min(kLogoSrcW - 1, (x * kLogoSrcW) / fitW);
      row[fitX + x] = logoSourcePixel(srcX, srcY);
    }
  }
}

// ------------------------------------------------------------
// Logo cache
//
// Two full frames of 240*135*2 = 64 kB each, in PSRAM where possible.
// They are released while the setup portal runs (access point and web
// server need the internal heap) and created again afterwards.
// ------------------------------------------------------------
void releaseLogoCache() {
  if (plainLogoPixels != nullptr) { free(plainLogoPixels); plainLogoPixels = nullptr; }
  if (boxedLogoPixels != nullptr) { free(boxedLogoPixels); boxedLogoPixels = nullptr; }
}

// Request a full frame: the ESP32-PICO-V3-02 in the StickC Plus2 has 2 MB
// PSRAM, the best place for the cache. If PSRAM is not active
// (BOARD_HAS_PSRAM missing in the build), internal memory is used.
uint16_t* allocFrameBuffer(size_t bytes) {
  uint16_t* buffer = nullptr;
  if (psramFound()) buffer = static_cast<uint16_t*>(ps_malloc(bytes));
  if (buffer == nullptr) buffer = static_cast<uint16_t*>(malloc(bytes));
  return buffer;
}

bool ensureLogoCache() {
  if (plainLogoPixels != nullptr && boxedLogoPixels != nullptr) return true;

  const int width  = M5.Display.width();
  const int height = M5.Display.height();
  const size_t frameBytes = static_cast<size_t>(width) * static_cast<size_t>(height) *
                            sizeof(uint16_t);

  if (plainLogoPixels == nullptr) plainLogoPixels = allocFrameBuffer(frameBytes);
  if (boxedLogoPixels == nullptr) boxedLogoPixels = allocFrameBuffer(frameBytes);

  if (plainLogoPixels == nullptr || boxedLogoPixels == nullptr) {
    releaseLogoCache();
    Serial.printf("logo cache alloc failed (%u bytes each, free: %u)\n",
                  static_cast<unsigned>(frameBytes),
                  static_cast<unsigned>(ESP.getFreeHeap()));
    return false;
  }

  fillPixels(plainLogoPixels, width, height, TFT_WHITE);
  drawLogoFitHeightToPixels(plainLogoPixels, width, height, 0, 0, width, height);

  fillPixels(boxedLogoPixels, width, height, TFT_WHITE);
  fillRectPixels(boxedLogoPixels, width, height,
                 homeInnerX(), homeInnerY(), homeInnerW(), homeInnerH(), TFT_WHITE);
  drawLogoFitHeightToPixels(boxedLogoPixels, width, height,
                            homeInnerX(), homeInnerY(), homeInnerW(), homeInnerH());
  return true;
}

// ------------------------------------------------------------
// Small state helpers
// ------------------------------------------------------------
void clearPendingPowerOff() {
  app.pendingPowerOff = false;
}

void setModal(const String& text, uint16_t color, uint32_t now, uint32_t durationMs = kModalMs) {
  app.modalText = text;
  app.modalColor = color;
  app.modalUntilMs = now + durationMs;
  app.home.frameDirty = true;
}

// Forward declarations
void setScreenMode(ScreenMode nextScreen, uint32_t now);
void handleMenuSelect(uint32_t now);
void requestPowerOff(uint32_t now);
void enterHomeMode(HomeMode mode, uint32_t now);
void updateMiniJoyStatusLed();
void moveSelection(int delta);
void goBack(uint32_t now);
void activateCurrent(uint32_t now);
void openNfcMenu(uint32_t now);
void openWifiMenu(uint32_t now);
void cycleJoystickValue(uint32_t now);

const char* displayEffectModeLabel(DisplayEffectMode mode) {
  switch (mode) {
    case DisplayEffectMode::Auto: return "Auto";
    case DisplayEffectMode::Static: return "Static";
    case DisplayEffectMode::Water: return "Water";
    case DisplayEffectMode::RotoZoom: return "RotoZoom";
    case DisplayEffectMode::SineWave: return "SineWave";
    case DisplayEffectMode::RippleBump: return "Ripple";
    case DisplayEffectMode::RasterBars: return "RasterBars";
  }
  return "Auto";
}

const char* animationSpeedLabel(AnimationSpeedMode mode) {
  switch (mode) {
    case AnimationSpeedMode::Slow: return "Slow";
    case AnimationSpeedMode::Normal: return "Normal";
    case AnimationSpeedMode::Fast: return "Fast";
  }
  return "Normal";
}

const char* effectDurationLabel(EffectDurationMode mode) {
  switch (mode) {
    case EffectDurationMode::Short: return "Short";
    case EffectDurationMode::Normal: return "Normal";
    case EffectDurationMode::Long: return "Long";
  }
  return "Normal";
}

const char* staticDurationLabel(StaticDurationMode mode) {
  switch (mode) {
    case StaticDurationMode::Short: return "Short";
    case StaticDurationMode::Normal: return "Normal";
    case StaticDurationMode::Long: return "Long";
  }
  return "Normal";
}

const char* joyThresholdLabel(JoyThresholdMode mode) {
  switch (mode) {
    case JoyThresholdMode::Threshold40: return "40";
    case JoyThresholdMode::Threshold60: return "60";
    case JoyThresholdMode::Threshold80: return "80";
    case JoyThresholdMode::Threshold100: return "100";
  }
  return "100";
}

const char* autoNfcLabel(AutoNfcMode mode) {
  switch (mode) {
    case AutoNfcMode::Off:    return "Off";
    case AutoNfcMode::Slow:   return "1.5s";
    case AutoNfcMode::Normal: return "0.7s";
    case AutoNfcMode::Fast:   return "0.3s";
  }
  return "Off";
}

uint32_t autoNfcIntervalMs(AutoNfcMode mode) {
  switch (mode) {
    case AutoNfcMode::Slow:   return 1500;
    case AutoNfcMode::Normal: return 700;
    case AutoNfcMode::Fast:   return 300;
    case AutoNfcMode::Off:
    default:                  return 0;
  }
}

// Prompt time of a PowerOff command card
constexpr uint8_t kCardConfirmSteps[] = {3, 5, 8, 15};
constexpr size_t  kCardConfirmCount = sizeof(kCardConfirmSteps) / sizeof(kCardConfirmSteps[0]);

uint8_t nextCardConfirm(uint8_t current) {
  for (size_t i = 0; i < kCardConfirmCount; ++i) {
    if (current == kCardConfirmSteps[i]) return kCardConfirmSteps[(i + 1) % kCardConfirmCount];
  }
  return kCardConfirmSteps[0];
}

String cardConfirmLabel(uint8_t seconds) { return String(seconds) + "s"; }

int joyThresholdValue(JoyThresholdMode mode) {
  switch (mode) {
    case JoyThresholdMode::Threshold40: return 40;
    case JoyThresholdMode::Threshold60: return 60;
    case JoyThresholdMode::Threshold80: return 80;
    case JoyThresholdMode::Threshold100: return 100;
  }
  return 100;
}

float animationSpeedFactor(AnimationSpeedMode mode) {
  switch (mode) {
    case AnimationSpeedMode::Slow: return 0.65f;
    case AnimationSpeedMode::Fast: return 1.45f;
    case AnimationSpeedMode::Normal:
    default: return 1.0f;
  }
}

float effectDurationFactor(EffectDurationMode mode) {
  switch (mode) {
    case EffectDurationMode::Short: return 0.60f;
    case EffectDurationMode::Long: return 1.60f;
    case EffectDurationMode::Normal:
    default: return 1.0f;
  }
}
// Time settings for the static logo
float staticDurationFactor(StaticDurationMode mode) {
  switch (mode) {
    case StaticDurationMode::Short: return 0.60f;
    case StaticDurationMode::Long: return 3.60f;
    case StaticDurationMode::Normal:
    default: return 1.0f;
  }
}

HomeMode homeModeFromEffect(DisplayEffectMode mode) {
  switch (mode) {
    case DisplayEffectMode::Water: return HomeMode::Water;
    case DisplayEffectMode::RotoZoom: return HomeMode::RotoZoom;
    case DisplayEffectMode::SineWave: return HomeMode::SineWave;
    case DisplayEffectMode::RippleBump: return HomeMode::RippleBump;
    case DisplayEffectMode::RasterBars: return HomeMode::RasterBars;
    case DisplayEffectMode::Static:
    case DisplayEffectMode::Auto:
    default: return HomeMode::Static;
  }
}

bool displayUsesAutoCycle() {
  return app.settings.animationsEnabled && app.settings.effectMode == DisplayEffectMode::Auto;
}

bool displayUsesAlternatingCycle() {
  return app.settings.animationsEnabled && app.settings.effectMode != DisplayEffectMode::Static;
}

HomeMode selectedCycleEffect() {
  if (app.settings.effectMode == DisplayEffectMode::Auto) {
    switch (app.home.nextEffectIndex % 5u) {
      case 0: return HomeMode::Water;
      case 1: return HomeMode::RotoZoom;
      case 2: return HomeMode::SineWave;
      case 3: return HomeMode::RippleBump;
      default: return HomeMode::RasterBars;
    }
  }
  return homeModeFromEffect(app.settings.effectMode);
}

HomeMode currentConfiguredHomeMode() {
  if (!app.settings.animationsEnabled) return HomeMode::Static;
  if (app.settings.effectMode == DisplayEffectMode::Static) return HomeMode::Static;
  return app.home.mode;
}

uint8_t nextBrightnessValue(uint8_t current) {
  static const uint8_t kBrightnessLevels[] = {32, 64, 96, 128, 160, 192, 224, 255};
  const size_t count = sizeof(kBrightnessLevels) / sizeof(kBrightnessLevels[0]);
  for (size_t i = 0; i < count; ++i) {
    if (current < kBrightnessLevels[i]) return kBrightnessLevels[i];
    if (current == kBrightnessLevels[i]) {
      return kBrightnessLevels[(i + 1) % count];
    }
  }
  return kBrightnessLevels[0];
}

String brightnessLabel(uint8_t brightness) {
  return String(brightness);
}

uint8_t nextJoyLedBrightnessValue(uint8_t current) {
  static const uint8_t kLedBrightnessLevels[] = {16, 32, 48, 64, 96, 128, 160, 192, 255};
  const size_t count = sizeof(kLedBrightnessLevels) / sizeof(kLedBrightnessLevels[0]);
  for (size_t i = 0; i < count; ++i) {
    if (current < kLedBrightnessLevels[i]) return kLedBrightnessLevels[i];
    if (current == kLedBrightnessLevels[i]) {
      return kLedBrightnessLevels[(i + 1) % count];
    }
  }
  return kLedBrightnessLevels[0];
}

String joyLedBrightnessLabel(uint8_t brightness) {
  return String(brightness);
}

void applyBrightness() {
  M5.Display.setBrightness(app.settings.brightness);
}

void loadDefaultDisplaySettings() {
  app.settings.animationsEnabled = true;
  app.settings.effectMode = DisplayEffectMode::Auto;
  app.settings.joyOverlayEnabled = true;
  app.settings.joyLedEnabled = true;
  app.settings.joyLedBrightness = 96;
  app.settings.joyThreshold = JoyThresholdMode::Threshold100;
  app.settings.animationSpeed = AnimationSpeedMode::Normal;
  app.settings.effectDuration = EffectDurationMode::Normal;
  app.settings.staticDuration = StaticDurationMode::Normal;
  app.settings.brightness = 160;
  app.settings.autoNfc = AutoNfcMode::Normal;
  app.settings.cardConfirmS = 8;
}

void saveDisplaySettings() {
  prefs.begin("c64uremote", false);
  prefs.putBool("anim_on", app.settings.animationsEnabled);
  prefs.putUChar("fx_mode", static_cast<uint8_t>(app.settings.effectMode));
  prefs.putBool("joy_ovl", app.settings.joyOverlayEnabled);
  prefs.putBool("joy_led", app.settings.joyLedEnabled);
  prefs.putBool("ota_auto", app.settings.autoUpdate);
  prefs.putUChar("joy_led_br", app.settings.joyLedBrightness);
  prefs.putUChar("joy_thr", static_cast<uint8_t>(app.settings.joyThreshold));
  prefs.putUChar("anim_spd", static_cast<uint8_t>(app.settings.animationSpeed));
  prefs.putUChar("fx_time", static_cast<uint8_t>(app.settings.effectDuration));
  prefs.putUChar("st_time", static_cast<uint8_t>(app.settings.staticDuration));
  prefs.putUChar("bright", app.settings.brightness);
  prefs.putUChar("auto_nfc", static_cast<uint8_t>(app.settings.autoNfc));
  prefs.putUChar("card_cnf", app.settings.cardConfirmS);
  prefs.end();
}

void loadDisplaySettings() {
  loadDefaultDisplaySettings();

  prefs.begin("c64uremote", true);
  app.settings.animationsEnabled = prefs.getBool("anim_on", app.settings.animationsEnabled);
  const uint8_t rawEffect = prefs.getUChar("fx_mode", static_cast<uint8_t>(app.settings.effectMode));
  app.settings.joyOverlayEnabled = prefs.getBool("joy_ovl", app.settings.joyOverlayEnabled);
  app.settings.joyLedEnabled = prefs.getBool("joy_led", app.settings.joyLedEnabled);
  app.settings.autoUpdate = prefs.getBool("ota_auto", app.settings.autoUpdate);
  app.settings.joyLedBrightness = prefs.getUChar("joy_led_br", app.settings.joyLedBrightness);
  const uint8_t rawJoyThreshold = prefs.getUChar("joy_thr", static_cast<uint8_t>(app.settings.joyThreshold));
  const uint8_t rawAnimSpeed = prefs.getUChar("anim_spd", static_cast<uint8_t>(app.settings.animationSpeed));
  const uint8_t rawEffectTime = prefs.getUChar("fx_time", static_cast<uint8_t>(app.settings.effectDuration));
  const uint8_t rawStaticTime = prefs.getUChar("st_time", static_cast<uint8_t>(app.settings.staticDuration));
  const uint8_t rawBrightness = prefs.getUChar("bright", app.settings.brightness);
  const uint8_t rawAutoNfc = prefs.getUChar("auto_nfc", static_cast<uint8_t>(app.settings.autoNfc));
  app.settings.cardConfirmS = prefs.getUChar("card_cnf", app.settings.cardConfirmS);
  prefs.end();

  if (rawAutoNfc <= static_cast<uint8_t>(AutoNfcMode::Fast)) {
    app.settings.autoNfc = static_cast<AutoNfcMode>(rawAutoNfc);
  }
  if (app.settings.cardConfirmS < kCardConfirmSteps[0] ||
      app.settings.cardConfirmS > kCardConfirmSteps[kCardConfirmCount - 1]) {
    app.settings.cardConfirmS = 8;
  }

  if (rawEffect <= static_cast<uint8_t>(DisplayEffectMode::RasterBars)) {
    app.settings.effectMode = static_cast<DisplayEffectMode>(rawEffect);
  }
  if (rawJoyThreshold <= static_cast<uint8_t>(JoyThresholdMode::Threshold100)) {
    app.settings.joyThreshold = static_cast<JoyThresholdMode>(rawJoyThreshold);
  }
  if (rawAnimSpeed <= static_cast<uint8_t>(AnimationSpeedMode::Fast)) {
    app.settings.animationSpeed = static_cast<AnimationSpeedMode>(rawAnimSpeed);
  }
  if (rawEffectTime <= static_cast<uint8_t>(EffectDurationMode::Long)) {
    app.settings.effectDuration = static_cast<EffectDurationMode>(rawEffectTime);
  }
  if (rawStaticTime <= static_cast<uint8_t>(StaticDurationMode::Long)) {
    app.settings.staticDuration = static_cast<StaticDurationMode>(rawStaticTime);
  }

  app.settings.joyLedBrightness = std::max<uint8_t>(16, app.settings.joyLedBrightness);
  app.settings.brightness = std::max<uint8_t>(32, rawBrightness);
}

void resetHomeAnimation(uint32_t now) {
  app.home.nextEffectIndex = 0;
  enterHomeMode(HomeMode::Static, now);
}

void applyDisplaySettingChange(uint32_t now, const String& modalText) {
  saveDisplaySettings();
  resetHomeAnimation(now);
  setModal(modalText, rgb565(110, 230, 170), now, 1100);
  app.home.frameDirty = true;
}

void activateDisplaySetting(uint32_t now) {
  switch (app.displaySettingsIndex) {
    case kSetAutoNfc: {
      uint8_t next = static_cast<uint8_t>(app.settings.autoNfc) + 1;
      if (next > static_cast<uint8_t>(AutoNfcMode::Fast)) next = 0;
      app.settings.autoNfc = static_cast<AutoNfcMode>(next);
      applyDisplaySettingChange(now, String("AUTO-NFC ") + autoNfcLabel(app.settings.autoNfc));
      break;
    }

    case kSetCardConfirm:
      app.settings.cardConfirmS = nextCardConfirm(app.settings.cardConfirmS);
      applyDisplaySettingChange(now, "POWEROFF " + cardConfirmLabel(app.settings.cardConfirmS));
      break;

    case kSetAnimations:
      app.settings.animationsEnabled = !app.settings.animationsEnabled;
      applyDisplaySettingChange(now, app.settings.animationsEnabled ? "ANIMATION ON" : "ANIMATION OFF");
      break;

    case kSetEffect: {
      uint8_t next = static_cast<uint8_t>(app.settings.effectMode) + 1;
      if (next > static_cast<uint8_t>(DisplayEffectMode::RasterBars)) next = 0;
      app.settings.effectMode = static_cast<DisplayEffectMode>(next);
      applyDisplaySettingChange(now, String("EFFECT ") + displayEffectModeLabel(app.settings.effectMode));
      break;
    }

    case kSetJoyOverlay:
      app.settings.joyOverlayEnabled = !app.settings.joyOverlayEnabled;
      applyDisplaySettingChange(now, app.settings.joyOverlayEnabled ? "OVERLAY ON" : "OVERLAY OFF");
      break;

    case kSetJoyLed:
      app.settings.joyLedEnabled = !app.settings.joyLedEnabled;
      updateMiniJoyStatusLed();
      applyDisplaySettingChange(now, app.settings.joyLedEnabled ? "JOY LED ON" : "JOY LED OFF");
      break;

    case kSetJoyLedBright:
      app.settings.joyLedBrightness = nextJoyLedBrightnessValue(app.settings.joyLedBrightness);
      updateMiniJoyStatusLed();
      applyDisplaySettingChange(now, String("LED ") + joyLedBrightnessLabel(app.settings.joyLedBrightness));
      break;

    case kSetJoyThreshold: {
      uint8_t next = static_cast<uint8_t>(app.settings.joyThreshold) + 1;
      if (next > static_cast<uint8_t>(JoyThresholdMode::Threshold100)) next = 0;
      app.settings.joyThreshold = static_cast<JoyThresholdMode>(next);
      applyDisplaySettingChange(now, String("JOY ") + joyThresholdLabel(app.settings.joyThreshold));
      break;
    }

    case kSetAnimSpeed: {
      uint8_t next = static_cast<uint8_t>(app.settings.animationSpeed) + 1;
      if (next > static_cast<uint8_t>(AnimationSpeedMode::Fast)) next = 0;
      app.settings.animationSpeed = static_cast<AnimationSpeedMode>(next);
      applyDisplaySettingChange(now, String("SPEED ") + animationSpeedLabel(app.settings.animationSpeed));
      break;
    }

    case kSetEffectTime: {
      uint8_t next = static_cast<uint8_t>(app.settings.effectDuration) + 1;
      if (next > static_cast<uint8_t>(EffectDurationMode::Long)) next = 0;
      app.settings.effectDuration = static_cast<EffectDurationMode>(next);
      applyDisplaySettingChange(now, String("TIME ") + effectDurationLabel(app.settings.effectDuration));
      break;
    }

    case kSetStaticTime: {
      uint8_t next = static_cast<uint8_t>(app.settings.staticDuration) + 1;
      if (next > static_cast<uint8_t>(StaticDurationMode::Long)) next = 0;
      app.settings.staticDuration = static_cast<StaticDurationMode>(next);
      applyDisplaySettingChange(now, String("STATIC ") + staticDurationLabel(app.settings.staticDuration));
      break;
    }

    case kSetBrightness:
      app.settings.brightness = nextBrightnessValue(app.settings.brightness);
      applyBrightness();
      applyDisplaySettingChange(now, String("BRIGHT ") + brightnessLabel(app.settings.brightness));
      break;

    case kSetJoystick:
      cycleJoystickValue(now);
      break;

    case kSetFwUpdate:
      otaOpenPage(now);
      break;

    case kSetAutoUpdate:
      app.settings.autoUpdate = !app.settings.autoUpdate;
      applyDisplaySettingChange(now, String("UPDATE CHECK ") + (app.settings.autoUpdate ? "ON" : "OFF"));
      break;

    case kSetFactoryReset:
      loadDefaultDisplaySettings();
      applyBrightness();
      applyDisplaySettingChange(now, "FACTORY RESET");
      break;

    default:
      break;
  }
}

// ------------------------------------------------------------
// URL encoding / JSON helpers
// ------------------------------------------------------------
String urlEncode(const String& value) {
  static const char* hex = "0123456789ABCDEF";
  String encoded;
  encoded.reserve(value.length() * 3);

  for (size_t i = 0; i < value.length(); ++i) {
    const uint8_t c = static_cast<uint8_t>(value[i]);
    const bool safe = std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~';
    if (safe) {
      encoded += static_cast<char>(c);
    } else {
      encoded += '%';
      encoded += hex[(c >> 4) & 0x0F];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

String extractErrors(DynamicJsonDocument& doc) {
  if (!doc.containsKey("errors")) {
    return "";
  }

  String text;
  JsonArray errors = doc["errors"].as<JsonArray>();
  for (JsonVariant value : errors) {
    if (!text.isEmpty()) {
      text += ", ";
    }
    text += value.as<const char*>();
  }
  return text;
}

String jsonValueToString(JsonVariantConst value) {
  if (value.is<const char*>()) return String(value.as<const char*>());
  if (value.is<String>()) return value.as<String>();
  if (value.is<long>()) return String(value.as<long>());
  if (value.is<int>()) return String(value.as<int>());
  if (value.is<bool>()) return value.as<bool>() ? "Yes" : "No";

  String text;
  serializeJson(value, text);
  return text;
}

String extractDigits(const String& value) {
  String digits;
  for (size_t i = 0; i < value.length(); ++i) {
    const char c = value[i];
    if (std::isdigit(static_cast<unsigned char>(c))) {
      digits += c;
    }
  }
  return digits;
}

String cpuLabelFromValue(const String& rawValue) {
  const String trimmed = trimCopy(rawValue);
  const String digits = extractDigits(trimmed);

  for (size_t i = 0; i < app.cpuChoiceCount; ++i) {
    if (trimCopy(app.cpuWireOptions[i]) == trimmed ||
        extractDigits(app.cpuWireOptions[i]) == digits ||
        trimCopy(app.cpuDisplayOptions[i]).equalsIgnoreCase(trimmed)) {
      return app.cpuDisplayOptions[i];
    }
  }

  if (!digits.isEmpty()) return digits + " MHz";
  return trimmed.isEmpty() ? "Unknown" : trimmed;
}

int cpuIndexFromValue(const String& rawValue) {
  const String trimmed = trimCopy(rawValue);
  const String digits = extractDigits(trimmed);

  for (size_t i = 0; i < app.cpuChoiceCount; ++i) {
    if (trimCopy(app.cpuWireOptions[i]) == trimmed ||
        extractDigits(app.cpuWireOptions[i]) == digits ||
        trimCopy(app.cpuDisplayOptions[i]).equalsIgnoreCase(trimmed)) {
      return static_cast<int>(i);
    }
  }
  return 0;
}

void setFallbackCpuChoices() {
  static const char* fallback[] = {" 1", " 2", " 3", " 4", " 6", " 8", "10", "12",
                                   "14", "16", "20", "24", "32", "40", "48", "64"};
  app.cpuChoiceCount = std::min(kMaxCpuChoices, sizeof(fallback) / sizeof(fallback[0]));
  for (size_t i = 0; i < app.cpuChoiceCount; ++i) {
    app.cpuWireOptions[i] = fallback[i];
    app.cpuDisplayOptions[i] = trimCopy(fallback[i]) + " MHz";
  }
}

// ------------------------------------------------------------
// REST request
// ------------------------------------------------------------
// ---------------------------------------------------------------------------
// Joystick ports of the c64u
//
// This is not about the MiniJoyC on the HAT port but about the port mapping
// inside the c64u. The ReST API has no dedicated "machine:" command for it:
// the c64u keeps it as the configuration item "Joystick Swapper" in the
// category "U64 Specific Settings". So it is set through /v1/configs, just
// like the CPU speed. The list of values comes from the device and reads
// "Normal", "Swapped", "WASD Port 1", "WASD Port 2", depending on firmware.
// ---------------------------------------------------------------------------

// Short form for the card: "Swapped" -> "SWAPPED", "WASD Port 1" -> "WASD1".
String joyTokenFromValue(const String& value) {
  String upper = trimCopy(value);
  upper.toUpperCase();
  if (upper.indexOf("WASD") >= 0) {
    const String digits = extractDigits(upper);
    return digits.isEmpty() ? String("WASD") : ("WASD" + digits);
  }
  if (upper.indexOf("SWAP")   >= 0) return "SWAPPED";
  if (upper.indexOf("NORMAL") >= 0) return "NORMAL";
  upper.replace(" ", "");
  return upper;
}

// Looks up the value the c64u expects for a short form. While the list is
// still unknown the short form is passed through unchanged.
String joyValueFromToken(const String& token) {
  const String want = joyTokenFromValue(token);
  for (size_t i = 0; i < app.joyChoiceCount; ++i) {
    if (joyTokenFromValue(app.joyOptions[i]) == want) return app.joyOptions[i];
  }
  return trimCopy(token);
}

// Short text for the list and the message.
String joyLabelFromToken(const String& token) {
  const String t = joyTokenFromValue(token);
  if (t == "NORMAL")  return "Normal";
  if (t == "SWAPPED") return "Swapped";
  if (t == "WASD")    return "WASD";
  if (t.startsWith("WASD")) return "WASD P" + t.substring(4);
  return trimCopy(token);
}

// ---------------------------------------------------------------------------
// Own, lean HTTP path to the c64u
// ---------------------------------------------------------------------------
// HTTPClient and WiFiClient wait blocking while connecting and reading. On the
// home network most requests never arrived that way ("connection refused" or
// "read Timeout"), although the c64u answers every computer at once - while
// the pre-check, which keeps looking at the connection without waiting, got
// its reply EVERY time in about 50 ms. So all requests now work that way:
// connect and read the reply without waiting inside the network stack, and
// close the connection only once the c64u has ended it itself.
constexpr size_t kRawMaxBody = 16384;

// Sets up the connection. 0 = up, otherwise HTTPC_ERROR_CONNECTION_REFUSED.
void rfidFieldOff();

int rawOpen(uint32_t connectMs, int* fdOut) {
  rfidFieldOff();   // WiFi needs the antenna (see rfidHoldCard)
  IPAddress ip;
  if (!ip.fromString(targetHost()) && !WiFi.hostByName(targetHost().c_str(), ip)) {
    return HTTPC_ERROR_CONNECTION_REFUSED;
  }
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return HTTPC_ERROR_CONNECTION_REFUSED;
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons(80);
  addr.sin_addr.s_addr = static_cast<uint32_t>(ip);
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 &&
      errno != EINPROGRESS) {
    ::close(fd);
    return HTTPC_ERROR_CONNECTION_REFUSED;
  }
  const uint32_t startMs = millis();
  for (;;) {
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(fd, &writable);
    struct timeval noWait = {0, 0};
    const int ready = ::select(fd + 1, nullptr, &writable, nullptr, &noWait);
    if (ready > 0) {
      int       sockErr = -1;
      socklen_t len     = sizeof(sockErr);
      ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockErr, &len);
      if (sockErr != 0) { ::close(fd); return HTTPC_ERROR_CONNECTION_REFUSED; }
      break;
    }
    if (ready < 0 || millis() - startMs >= connectMs) {
      ::close(fd);
      return HTTPC_ERROR_CONNECTION_REFUSED;
    }
    delay(2);
  }
  *fdOut = fd;
  return 0;
}

// Sends everything. timeoutMs counts from the last progress.
bool rawSendAll(int fd, const uint8_t* data, size_t len, uint32_t timeoutMs) {
  size_t   done   = 0;
  uint32_t lastMs = millis();
  while (done < len) {
    const int n = ::send(fd, data + done, len - done, MSG_DONTWAIT);
    if (n > 0) {
      done  += static_cast<size_t>(n);
      lastMs = millis();
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && millis() - lastMs < timeoutMs) {
      delay(2);
      continue;
    }
    return false;
  }
  return true;
}

// Reads the reply until the c64u closes the connection (or shortly after the
// last announced byte). Returns the HTTP status or an HTTPC_ERROR_...; body
// receives the payload (at most maxBody bytes).
int rawReadResponse(int fd, uint32_t timeoutMs, String* body, size_t maxBody) {
  String   raw;
  char     buf[512];
  uint32_t lastMs        = millis();
  int      headerEnd     = -1;
  long     contentLength = -1;
  bool     complete      = false;
  bool     closed        = false;
  raw.reserve(512);
  for (;;) {
    const int n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n > 0) {
      if (raw.length() < maxBody + 1024) raw.concat(buf, static_cast<unsigned>(n));
      lastMs = millis();
      if (headerEnd < 0) {
        headerEnd = raw.indexOf("\r\n\r\n");
        if (headerEnd >= 0) {
          String head = raw.substring(0, headerEnd);
          head.toLowerCase();
          const int at = head.indexOf("content-length:");
          if (at >= 0) contentLength = head.substring(at + 15).toInt();
        }
      }
      if (headerEnd >= 0 && contentLength >= 0 &&
          static_cast<long>(raw.length()) >= headerEnd + 4 + contentLength) {
        complete = true;
      }
      continue;
    }
    if (n == 0) { closed = true; break; }   // c64u hat geschlossen / c64u closed
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      const uint32_t limit = complete ? 200 : timeoutMs;
      if (millis() - lastMs >= limit) break;
      delay(2);
      continue;
    }
    closed = true;   // Fehler, meist Reset / error, usually a reset
    break;
  }
  if (raw.isEmpty()) return closed ? HTTPC_ERROR_CONNECTION_LOST : HTTPC_ERROR_READ_TIMEOUT;
  if (headerEnd < 0) return HTTPC_ERROR_NO_HTTP_SERVER;
  if (!raw.startsWith("HTTP/")) return HTTPC_ERROR_NO_HTTP_SERVER;
  const int space = raw.indexOf(' ');
  const int code  = space > 0 ? raw.substring(space + 1, space + 4).toInt() : 0;
  if (code <= 0) return HTTPC_ERROR_NO_HTTP_SERVER;

  if (body != nullptr) {
    String head = raw.substring(0, headerEnd);
    head.toLowerCase();
    String payload = raw.substring(headerEnd + 4);
    if (head.indexOf("transfer-encoding: chunked") >= 0) {
      String plain;
      int    pos = 0;
      for (;;) {
        const int eol = payload.indexOf("\r\n", pos);
        if (eol < 0) break;
        const long size = strtol(payload.substring(pos, eol).c_str(), nullptr, 16);
        if (size <= 0) break;
        plain += payload.substring(eol + 2, eol + 2 + size);
        pos = eol + 2 + size + 2;
      }
      payload = plain;
    }
    if (payload.length() > maxBody) payload.remove(maxBody);
    *body = payload;
  }
  return code;
}

// One complete request: connect, send, read the reply, close.
int rawHttpRequest(const char* method, const String& path, bool authenticated, String* body,
                   size_t maxBody, const String* payload = nullptr) {
  int fd = -1;
  const int opened = rawOpen(gDirectMode ? kHttpConnectDirectMs : kHttpConnectTimeoutMs, &fd);
  if (opened != 0) return opened;

  String req;
  req.reserve(160);
  req += method;
  req += " " + path + " HTTP/1.1\r\nHost: " + targetHost() + "\r\n";
  if (authenticated && !targetPassword().isEmpty()) req += "X-Password: " + targetPassword() + "\r\n";
  if (payload) {
    req += "Content-Type: application/json\r\nContent-Length: " + String(payload->length()) + "\r\n";
  } else if (strcmp(method, "GET") != 0) {
    req += "Content-Length: 0\r\n";
  }
  req += "Connection: close\r\n\r\n";
  if (!rawSendAll(fd, reinterpret_cast<const uint8_t*>(req.c_str()), req.length(), kHttpTimeoutMs)) {
    ::close(fd);
    return HTTPC_ERROR_SEND_HEADER_FAILED;
  }
  if (payload && !rawSendAll(fd, reinterpret_cast<const uint8_t*>(payload->c_str()), payload->length(),
                             kHttpTimeoutMs)) {
    ::close(fd);
    return HTTPC_ERROR_SEND_PAYLOAD_FAILED;
  }
  const int code = rawReadResponse(fd, kHttpTimeoutMs, body, maxBody);
  ::close(fd);
  return code;
}

ApiResponse sendApiRequestOnce(const char* method, const String& path, bool authenticated) {
  ApiResponse result;
  if (!hasTargetConfig()) { result.errors = "Target host missing"; return result; }
  if (strcmp(method, "GET") != 0 && strcmp(method, "PUT") != 0) {
    result.errors = "Unsupported method";
    return result;
  }

  String body;
  result.httpCode    = rawHttpRequest(method, path, authenticated, &body, kRawMaxBody);
  result.transportOk = result.httpCode > 0;
  if (result.transportOk) {
    result.body = body;
    DynamicJsonDocument doc(4096);
    if (deserializeJson(doc, result.body) == DeserializationError::Ok) {
      result.jsonOk = true;
      result.errors = extractErrors(doc);
      result.apiOk  = result.httpCode >= 200 && result.httpCode < 300 && result.errors.isEmpty();
    } else {
      result.apiOk = result.httpCode >= 200 && result.httpCode < 300;
    }
  } else {
    result.errors = HTTPClient::errorToString(result.httpCode);
  }
  return result;
}

// If no connection came about, the c64u received nothing - a fresh attempt is
// harmless, even for a PUT. Other errors (e.g. no reply any more) are not
// retried, since the command may already have been executed.
ApiResponse sendApiRequest(const char* method, const String& path, bool authenticated) {
  ApiResponse result = sendApiRequestOnce(method, path, authenticated);
  for (uint8_t attempt = 1; attempt < kApiConnectAttempts && hasTargetConfig() &&
                            result.httpCode == HTTPC_ERROR_CONNECTION_REFUSED;
       ++attempt) {
    delay(kApiRetryDelayMs);
    result = sendApiRequestOnce(method, path, authenticated);
  }
  return result;
}

// ------------------------------------------------------------
// CPU speed query
// ------------------------------------------------------------
bool inspectCpuCategory(const String& category, String* itemOut, String* valueOut) {
  const ApiResponse response = sendApiRequest("GET", "/v1/configs/" + urlEncode(category), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;

  JsonVariant categoryObject = doc[category];
  if (categoryObject.isNull()) {
    for (JsonPair kv : doc.as<JsonObject>()) {
      if (String(kv.key().c_str()) != "errors" && kv.value().is<JsonObject>()) {
        categoryObject = kv.value();
        break;
      }
    }
  }

  if (categoryObject.isNull() || !categoryObject.is<JsonObject>()) return false;

  for (JsonPair kv : categoryObject.as<JsonObject>()) {
    const String key = kv.key().c_str();
    const String upper = key;
    if (upper.indexOf("CPU") >= 0 && upper.indexOf("Speed") >= 0) {
      *itemOut = key;
      *valueOut = jsonValueToString(kv.value());
      return true;
    }
  }

  return false;
}

bool refreshCpuChoices() {
  if (app.cpuCategory.isEmpty() || app.cpuItem.isEmpty()) {
    setFallbackCpuChoices();
    return false;
  }

  const ApiResponse response =
      sendApiRequest("GET", "/v1/configs/" + urlEncode(app.cpuCategory) + "/" + urlEncode(app.cpuItem), true);
  if (!response.apiOk) {
    setFallbackCpuChoices();
    return false;
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) {
    setFallbackCpuChoices();
    return false;
  }

  JsonVariant itemObject = doc[app.cpuCategory][app.cpuItem];
  if (itemObject.isNull()) {
    setFallbackCpuChoices();
    return false;
  }

  app.cpuChoiceCount = 0;
  JsonArray values = itemObject["values"].as<JsonArray>();

  for (JsonVariant value : values) {
    if (app.cpuChoiceCount >= kMaxCpuChoices) break;

    const String wire = jsonValueToString(value);
    const String digits = extractDigits(wire);
    app.cpuWireOptions[app.cpuChoiceCount] = wire;
    app.cpuDisplayOptions[app.cpuChoiceCount] = digits.isEmpty() ? trimCopy(wire) : digits + " MHz";
    app.cpuChoiceCount += 1;
  }

  if (app.cpuChoiceCount == 0) {
    setFallbackCpuChoices();
    return false;
  }

  app.currentCpuValue = cpuLabelFromValue(jsonValueToString(itemObject["current"]));
  return true;
}

bool resolveCpuPath(String* detailOut = nullptr) {
  if (app.cpuPathKnown) {
    if (app.cpuChoiceCount == 0) refreshCpuChoices();
    return true;
  }

  String item;
  String value;

  if (inspectCpuCategory("U64 Specific Settings", &item, &value)) {
    app.cpuCategory = "U64 Specific Settings";
    app.cpuItem = item;
    app.currentCpuValue = cpuLabelFromValue(value);
    app.cpuPathKnown = true;
    refreshCpuChoices();
    return true;
  }

  const ApiResponse listResponse = sendApiRequest("GET", "/v1/configs", true);
  if (!listResponse.apiOk) {
    if (detailOut != nullptr) {
      *detailOut = listResponse.errors.isEmpty() ? "Config list failed" : listResponse.errors;
    }
    return false;
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, listResponse.body) != DeserializationError::Ok) {
    if (detailOut != nullptr) *detailOut = "Config list parse failed";
    return false;
  }

  JsonArray categories = doc["categories"].as<JsonArray>();
  for (JsonVariant valueVariant : categories) {
    const String category = valueVariant.as<const char*>();
    if (inspectCpuCategory(category, &item, &value)) {
      app.cpuCategory = category;
      app.cpuItem = item;
      app.currentCpuValue = cpuLabelFromValue(value);
      app.cpuPathKnown = true;
      refreshCpuChoices();
      return true;
    }
  }

  if (detailOut != nullptr) *detailOut = "CPU speed item not found";
  return false;
}

void refreshCpuValue() {
  String detail;
  if (!resolveCpuPath(&detail)) {
    app.currentCpuValue = detail;
    return;
  }
  refreshCpuChoices();
}


// ============================================================================
//  Network configuration in internal memory (NVS)
// ----------------------------------------------------------------------------
//  Up to four WiFi credentials plus address and password of the c64u. On the first
//  boot (nothing stored yet) the values come from build_env.h.
// ============================================================================
void beginWiFi(uint32_t now);
void refreshConnectionStatus(uint32_t now, bool force);

void saveNetConfig() {
  prefs.begin("c64unet", false);
  prefs.putString("host", gTargetHost);
  prefs.putString("hostpw", gTargetPass);
  prefs.putUChar("wcount", static_cast<uint8_t>(gWifiCount));
  for (size_t i = 0; i < kWifiProfileMax; ++i) {
    char keyS[8];
    char keyP[8];
    snprintf(keyS, sizeof(keyS), "s%u", static_cast<unsigned>(i));
    snprintf(keyP, sizeof(keyP), "p%u", static_cast<unsigned>(i));
    if (i < gWifiCount) {
      prefs.putString(keyS, gWifiProfiles[i].ssid);
      prefs.putString(keyP, gWifiProfiles[i].pass);
    } else {
      prefs.remove(keyS);
      prefs.remove(keyP);
    }
  }
  // Direct mode
  prefs.putBool("dmode",   gDirectMode);
  prefs.putString("dssid", gDirectSsid);
  prefs.putString("dpass", gDirectPass);
  prefs.putString("dnet",  gDirectNet);
  prefs.putString("cmac",  gC64Mac);
  prefs.end();
}

void loadNetConfig() {
  prefs.begin("c64unet", true);
  const bool known = prefs.isKey("wcount");
  gTargetHost = trimCopy(prefs.getString("host", buildHost()));
  gTargetPass = prefs.getString("hostpw", buildHostPass());

  gWifiCount = 0;
  if (known) {
    const uint8_t count = std::min<uint8_t>(prefs.getUChar("wcount", 0),
                                            static_cast<uint8_t>(kWifiProfileMax));
    for (uint8_t i = 0; i < count; ++i) {
      char keyS[8];
      char keyP[8];
      snprintf(keyS, sizeof(keyS), "s%u", static_cast<unsigned>(i));
      snprintf(keyP, sizeof(keyP), "p%u", static_cast<unsigned>(i));
      const String ssid = trimCopy(prefs.getString(keyS, ""));
      if (ssid.isEmpty()) continue;
      gWifiProfiles[gWifiCount].ssid = ssid;
      gWifiProfiles[gWifiCount].pass = prefs.getString(keyP, "");
      ++gWifiCount;
    }
  }
  gDirectMode = prefs.getBool("dmode", false);
  gDirectSsid = prefs.getString("dssid", kDirectSsidDef);
  gDirectPass = prefs.getString("dpass", kDirectPassDef);
  gDirectNet  = prefs.getString("dnet",  kDirectNetDef);
  gC64Mac     = normalizeMac(prefs.getString("cmac", ""));
  prefs.end();

  // Replace unusable direct network values with the defaults. WPA2
  // requires a password of eight to 63 characters.
  if (gDirectSsid.isEmpty() || gDirectSsid.length() > 32) gDirectSsid = kDirectSsidDef;
  if (gDirectPass.length() < 8 || gDirectPass.length() > 63) gDirectPass = kDirectPassDef;
  if (!directNetValid(gDirectNet)) gDirectNet = kDirectNetDef;
  gDirectHost = directIp(kDirectC64Host);

  // Nothing stored yet -> take the initial values from build_env.h.
  if (!known && !buildWifiSsid().isEmpty()) {
    gWifiProfiles[0].ssid = buildWifiSsid();
    gWifiProfiles[0].pass = buildWifiPass();
    gWifiCount = 1;
  }
}

// Index of an already saved network, otherwise -1
int wifiProfileIndex(const String& ssid) {
  const String needle = trimCopy(ssid);
  for (size_t i = 0; i < gWifiCount; ++i) {
    if (gWifiProfiles[i].ssid.equalsIgnoreCase(needle)) return static_cast<int>(i);
  }
  return -1;
}

// Add or update a network. If the list is full, the oldest
// entry drops out - so the recently used networks stay in front.
bool wifiAddProfile(const String& ssidRaw, const String& pass, bool store = true) {
  const String ssid = trimCopy(ssidRaw);
  if (ssid.isEmpty()) return false;

  const int existing = wifiProfileIndex(ssid);
  if (existing >= 0) {
    gWifiProfiles[existing].pass = pass;
    // move to the front
    for (int i = existing; i > 0; --i) std::swap(gWifiProfiles[i], gWifiProfiles[i - 1]);
  } else {
    if (gWifiCount < kWifiProfileMax) ++gWifiCount;
    for (size_t i = gWifiCount - 1; i > 0; --i) gWifiProfiles[i] = gWifiProfiles[i - 1];
    gWifiProfiles[0].ssid = ssid;
    gWifiProfiles[0].pass = pass;
  }

  if (store) saveNetConfig();
  return true;
}

bool wifiRemoveProfile(size_t index) {
  if (index >= gWifiCount) return false;
  for (size_t i = index; i + 1 < gWifiCount; ++i) gWifiProfiles[i] = gWifiProfiles[i + 1];
  gWifiProfiles[gWifiCount - 1] = WifiProfile();
  --gWifiCount;
  saveNetConfig();
  return true;
}

void wifiClearProfiles() {
  for (size_t i = 0; i < kWifiProfileMax; ++i) gWifiProfiles[i] = WifiProfile();
  gWifiCount = 0;
  saveNetConfig();
}

// ----------------------------------------------------------------------------
//  WiFi cards
//
//  The card uses the same scheme as a WiFi QR code:
//      WIFI:S:MeinNetz;T:WPA;P:geheim;;
//  Special characters are escaped with a backslash. This exact format
//  write the same format - a card written there also
//  runs here unchanged.
// ----------------------------------------------------------------------------
bool parseWifiText(const String& raw, String* ssidOut, String* passOut) {
  String text = trimCopy(raw);
  if (text.length() < 6) return false;

  String head = text.substring(0, 5);
  head.toUpperCase();
  if (head != "WIFI:") return false;

  text = text.substring(5);

  String ssid;
  String pass;
  String field;
  char   key = 0;
  bool   escaped = false;

  auto storeField = [&]() {
    if (key == 'S') ssid = field;
    else if (key == 'P') pass = field;
    key = 0;
    field = "";
  };

  for (unsigned i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (escaped) {
      field += c;
      escaped = false;
      continue;
    }
    if (c == '\\') { escaped = true; continue; }

    if (c == ':' && key == 0 && field.length() == 1) {
      key = static_cast<char>(toupper(field[0]));
      field = "";
      continue;
    }
    if (c == ';') { storeField(); continue; }
    field += c;
  }
  storeField();

  ssid = trimCopy(ssid);
  if (ssid.isEmpty()) return false;
  if (ssidOut) *ssidOut = ssid;
  if (passOut) *passOut = pass;
  return true;
}

// Counterpart to parseWifiText.
String wifiCardText(const String& ssid, const String& pass) {
  auto escape = [](const String& in) {
    String out;
    for (unsigned i = 0; i < in.length(); ++i) {
      const char c = in[i];
      if (c == '\\' || c == ';' || c == ':' || c == ',' || c == '"') out += '\\';
      out += c;
    }
    return out;
  };
  String text = "WIFI:S:" + escape(ssid) + ";T:";
  text += pass.isEmpty() ? "nopass" : "WPA";
  text += ";P:" + escape(pass) + ";;";
  return text;
}

bool textLooksLikeWifi(const String& text) {
  String head = trimCopy(text).substring(0, 5);
  head.toUpperCase();
  return head == "WIFI:";
}

// Move the network with the best signal to the front so beginWiFi() tries
// it first. Without a hit the order stays as it is.
void wifiPickBestProfile() {
  if (gDirectMode || gWifiCount < 2) return;

  const int found = WiFi.scanNetworks(false, true);
  if (found <= 0) {
    WiFi.scanDelete();
    return;
  }

  int bestProfile = -1;
  int bestRssi    = -999;
  for (int i = 0; i < found; ++i) {
    const int index = wifiProfileIndex(WiFi.SSID(i));
    if (index < 0) continue;
    const int rssi = WiFi.RSSI(i);
    if (rssi > bestRssi) { bestRssi = rssi; bestProfile = index; }
  }
  WiFi.scanDelete();

  if (bestProfile > 0) {
    for (int i = bestProfile; i > 0; --i) std::swap(gWifiProfiles[i], gWifiProfiles[i - 1]);
  }
}

// ============================================================================
//  Setup portal: own access point with a small web UI
// ----------------------------------------------------------------------------
//  While the portal runs, both logo caches are released: the access point
//  and the web server need the internal heap. On exit ensureLogoCache()
//  creates them again.
// ============================================================================
void releaseLogoCache();
bool ensureLogoCache();

String htmlEscape(const String& raw) {
  String out;
  out.reserve(raw.length() + 8);
  for (unsigned i = 0; i < raw.length(); ++i) {
    const char c = raw[i];
    switch (c) {
      case '&':  out += "&amp;";  break;
      case '<':  out += "&lt;";   break;
      case '>':  out += "&gt;";   break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;";  break;
      default:   out += c;        break;
    }
  }
  return out;
}

void portalSendRoot() {
  String page = F("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
                  "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<title>C64uRemote Setup</title><style>"
                  "body{background:#0b1020;color:#dce6f8;font-family:system-ui,sans-serif;margin:0;padding:18px}"
                  "h1{font-size:20px;margin:0 0 14px}"
                  "form{max-width:420px}label{display:block;margin:12px 0 4px;font-size:14px;color:#9cbee4}"
                  "input{width:100%;box-sizing:border-box;padding:9px;border-radius:7px;border:1px solid #42607f;"
                  "background:#121c2d;color:#eaf1ff;font-size:15px}"
                  "button{margin-top:16px;padding:10px 18px;border:0;border-radius:7px;background:#2f6bb0;"
                  "color:#fff;font-size:15px}"
                  "p.note{font-size:13px;color:#8fa6c4;max-width:420px}"
                  "</style></head><body><h1>C64uRemote &ndash; Setup</h1><form method=\"POST\" action=\"/save\">");

  page += F("<label>Wi-Fi name (SSID)</label><input name=\"ssid\" maxlength=\"32\" value=\"");
  page += htmlEscape(gWifiCount > 0 ? gWifiProfiles[0].ssid : String());
  page += F("\">");
  page += F("<label>Wi-Fi password</label><input name=\"pass\" type=\"password\" maxlength=\"63\" value=\"\">");
  page += F("<label>Address of the c64u</label><input name=\"host\" maxlength=\"40\" value=\"");
  page += htmlEscape(gTargetHost);
  page += F("\">");
  page += F("<label>Password of the c64u (if set)</label><input name=\"hostpw\" type=\"password\" maxlength=\"40\" value=\"\">");
  page += F("<button type=\"submit\">Save</button></form>");
  page += F("<p class=\"note\">Password fields left empty keep the previous "
            "value. After saving the stick shuts the access point "
            "down and connects to the new network.</p>"
            "</body></html>");

  gPortal.send(200, "text/html; charset=utf-8", page);
}

void portalSendSaved(const String& ssid) {
  String page = F("<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\">"
                  "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<title>Saved</title><style>"
                  "body{background:#0b1020;color:#dce6f8;font-family:system-ui,sans-serif;margin:0;padding:18px}"
                  "h1{font-size:20px}p{max-width:420px;color:#9cbee4}"
                  "</style></head><body><h1>Saved</h1><p>");
  page += htmlEscape(ssid.isEmpty() ? String("Settings applied.")
                                    : ("The stick now connects to \"" + ssid + "\"."));
  page += F("</p><p>This page can be closed - the access point "
            "shuts down in a moment.</p></body></html>");
  gPortal.send(200, "text/html; charset=utf-8", page);
}

void portalHandleSave() {
  const String ssid   = trimCopy(gPortal.arg("ssid"));
  const String pass   = gPortal.arg("pass");
  const String host   = trimCopy(gPortal.arg("host"));
  const String hostpw = gPortal.arg("hostpw");

  if (!host.isEmpty()) gTargetHost = host;
  if (!hostpw.isEmpty()) gTargetPass = hostpw;

  if (!ssid.isEmpty()) {
    // Empty password field: a known network keeps its password.
    String usePass = pass;
    if (usePass.isEmpty()) {
      const int known = wifiProfileIndex(ssid);
      if (known >= 0) usePass = gWifiProfiles[known].pass;
    }
    wifiAddProfile(ssid, usePass, false);
  }
  saveNetConfig();

  portalSendSaved(ssid);
  app.portalSavedMs = millis();
}

void portalRedirect() {
  gPortal.sendHeader("Location", "http://192.168.4.1/", true);
  gPortal.send(302, "text/plain", "");
}

void startPortal(uint32_t now) {
  if (app.portalActive) return;

  releaseLogoCache();          // Free heap for AP + web server

  WiFi.disconnect(true, false);
  gDirectApUp = false;         // a running direct AP is replaced
  WiFi.mode(WIFI_AP);
  WiFi.softAP(kPortalSsid, kPortalPass);
  delay(120);

  gPortalDns.setErrorReplyCode(DNSReplyCode::NoError);
  gPortalDns.start(kPortalDnsPort, "*", WiFi.softAPIP());

  gPortal.on("/", HTTP_GET, portalSendRoot);
  gPortal.on("/save", HTTP_POST, portalHandleSave);
  gPortal.onNotFound(portalRedirect);
  gPortal.begin();

  app.portalActive    = true;
  app.portalStartedMs = now;
  app.portalSavedMs   = 0;
}

void stopPortal(uint32_t now) {
  if (!app.portalActive) return;

  gPortal.stop();
  gPortalDns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);

  app.portalActive  = false;
  app.portalSavedMs = 0;

  ensureLogoCache();
  gWifiTry = 0;                 // most recently saved network first
  app.lastWiFiAttemptMs = 0;
  beginWiFi(now);
}

void servicePortal(uint32_t now) {
  if (!app.portalActive) return;

  gPortalDns.processNextRequest();
  gPortal.handleClient();

  // Keep running briefly after saving so the response page
  // still reaches the browser.
  if (app.portalSavedMs != 0 && now - app.portalSavedMs >= kPortalCloseMs) {
    stopPortal(now);
    setModal("WIFI SAVED", rgb565(110, 230, 170), now, 1600);
    setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }

  if (now - app.portalStartedMs >= kPortalIdleMs) {
    stopPortal(now);
    setModal("PORTAL CLOSED", rgb565(255, 170, 84), now, 1600);
    setScreenMode(ScreenMode::WifiMenu, now);
  }
}

// ============================================================================
//  NFC cards  (Unit RFID2 / WS1850S on the Grove port)
// ----------------------------------------------------------------------------
//  The card format is identical to M5Dial and M5Stack Core: a plain
//  ordinary NDEF text record. Supported are
//
//    A) NTAG213/215/216 and MIFARE Ultralight (SAK 0x00, 4 bytes per page,
//       no key): NDEF TLV from page 4 on. Pages 0..3 (UID, lock,
//       Capability Container) stay untouched.
//
//    B) MIFARE Classic 1K/4K/Mini (16 bytes per block): NDEF TLV in the
//       data blocks from block 4 on, sector trailers are skipped.
//       Authentication first tries the NDEF key D3F7D3F7D3F7,
//       then falls back to the factory key FFFFFFFFFFFF. Trailer and MAD
//       are never written - that way a card cannot be made
//       unusable.
//
//  Reading also recognizes the old raw format "C64UPATH", so that
//  already written cards keep working.
// ============================================================================
constexpr size_t  kMaxTextLen  = 246;   // like TeensyROM
constexpr size_t  kNdefBufSize = 288;   // TLV + record + text + reserve
constexpr uint8_t kUlDataPage  = 4;     // NDEF starts on page 4
constexpr uint8_t kMagic[8]    = {'C', '6', '4', 'U', 'P', 'A', 'T', 'H'};

MFRC522_I2C::MIFARE_Key kKeyNdef    = {{0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7}};
MFRC522_I2C::MIFARE_Key kKeyFactory = {{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
bool gClassicNdefFormatted = false;     // Result of the last authentication
bool gClassicTryNdefFirst  = true;      // reset per card

uint8_t trailerForBlock(uint8_t block) { return static_cast<uint8_t>((block / 4) * 4 + 3); }

// Linear index -> data block, sector trailers are left out.
// 0->4, 1->5, 2->6, 3->8, 4->9, 5->10, 6->12 ...
uint8_t classicDataBlock(size_t index) {
  const size_t sector = 1 + index / 3;
  return static_cast<uint8_t>(sector * 4 + (index % 3));
}

// After a failed auth the card is in HALT state and
// only answers WUPA. So wake it explicitly and select it again.
bool reselectCard() {
  uint8_t atqa[2];
  uint8_t size = sizeof(atqa);
  if (rfid.PICC_WakeupA(atqa, &size) != MFRC522_I2C::STATUS_OK) return false;
  return rfid.PICC_Select(&(rfid.uid), 0) == MFRC522_I2C::STATUS_OK;
}

bool classicAuth(uint8_t block) {
  const uint8_t trailer = trailerForBlock(block);

  // Try the last successful key first, otherwise every
  // block an unnecessary failed attempt plus a re-select.
  MFRC522_I2C::MIFARE_Key* keys[2] = {
      gClassicTryNdefFirst ? &kKeyNdef : &kKeyFactory,
      gClassicTryNdefFirst ? &kKeyFactory : &kKeyNdef};

  for (int i = 0; i < 2; ++i) {
    if (rfid.PCD_Authenticate(MFRC522_I2C::PICC_CMD_MF_AUTH_KEY_A, trailer, keys[i],
                              &(rfid.uid)) == MFRC522_I2C::STATUS_OK) {
      gClassicNdefFormatted = (keys[i] == &kKeyNdef);
      gClassicTryNdefFirst  = gClassicNdefFormatted;
      return true;
    }
    rfid.PCD_StopCrypto1();
    if (!reselectCard()) return false;
  }
  return false;
}

bool rfidReadBlock(uint8_t block, uint8_t* out16) {
  if (!classicAuth(block)) return false;
  uint8_t buffer[18];
  uint8_t size = sizeof(buffer);
  if (rfid.MIFARE_Read(block, buffer, &size) != MFRC522_I2C::STATUS_OK) return false;
  memcpy(out16, buffer, 16);
  return true;
}

bool rfidWriteBlock(uint8_t block, const uint8_t* data16) {
  if (!classicAuth(block)) return false;
  return rfid.MIFARE_Write(block, const_cast<uint8_t*>(data16), 16) == MFRC522_I2C::STATUS_OK;
}

void rfidRelease() {
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
}

// ---------------------------------------------------------------------------
// NFC reader RF field only when needed
//
// The driver leaves the 13.56 MHz field on permanently after start. On the
// M5Dial, whose reader sits right next to the WiFi antenna, that noticeably
// disturbed WiFi reception. Here the reader sits further away, but the field is
// still only on for the actual probe and only while a card is being processed
// - which also saves power.
// ---------------------------------------------------------------------------
bool gRfidFieldOn = true;   // nach PCD_Init an / on after PCD_Init

void rfidFieldOn() {
  if (gRfidFieldOn) return;
  rfid.PCD_AntennaOn();
  gRfidFieldOn = true;
  delay(5);   // Karte braucht nach dem Einschalten ~5 ms / card needs ~5 ms after power-up
}

void rfidFieldOff() {
  if (!gRfidFieldOn) return;
  rfid.PCD_AntennaOff();
  gRfidFieldOn = false;
}

bool gRfidHold = false;   // processed card still present, field stays on
bool rfidHeldCardGone();

bool cardPresent() {
  if (!rfidHeldCardGone()) return false;
  rfidFieldOn();
  const bool found = rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial();
  if (found) gClassicTryNdefFirst = true;   // re-detected for every new card
  else       rfidFieldOff();
  return found;
}

// ---------------------------------------------------------------------------
// Fast presence probe for the background polling
//
// With no card present the MFRC522 waits after the REQA command until its
// internal timer expires - PCD_Init() sets 0x03E8 = 1000 steps
// of 25 us each, i.e. 25 ms. That is how long the main loop would stall.
// A card answers far faster, 2 ms is enough for the bare probe.
// ---------------------------------------------------------------------------
uint16_t gRfidTimerReload = 0x03E8;         // read from the chip in initRfid()
constexpr uint16_t kRfidProbeReload = 80;   // 80 * 25 us = 2 ms

void setRfidTimerReload(uint16_t ticks) {
  rfid.PCD_WriteRegister(MFRC522_I2C::TReloadRegH, static_cast<byte>(ticks >> 8));
  rfid.PCD_WriteRegister(MFRC522_I2C::TReloadRegL, static_cast<byte>(ticks & 0xFF));
}

bool cardPresentQuick() {
  if (!rfidHeldCardGone()) return false;
  rfidFieldOn();
  setRfidTimerReload(kRfidProbeReload);
  const bool present = rfid.PICC_IsNewCardPresent();
  setRfidTimerReload(gRfidTimerReload);     // restore before selecting
  if (!present || !rfid.PICC_ReadCardSerial()) {
    rfidFieldOff();
    return false;
  }
  gClassicTryNdefFirst = true;
  return true;
}

// ---------------------------------------------------------------------------
// Holding on to a processed card
//
// A card should only be executed or written once while it stays on the
// reader. Yet the RF field should be off: according to M5Stack the M5Dial's
// RFID and WiFi share the antenna, and WiFi is blocked while the RFID field is
// on. After switching off, a card left lying wakes up fresh the next time the
// field comes on - so the firmware remembers its UID. On every check the field
// comes on briefly; if the same card answers, nothing happens and the field
// goes off again right away. Only when it is missing twice in a row or a
// different card is present is the way clear for the next one.
// ---------------------------------------------------------------------------
uint8_t gRfidHoldMisses = 0;
String  gRfidHoldUid;
String  cardUidString();

void rfidHoldCard() {
  gRfidHoldUid    = cardUidString();
  rfidRelease();   // HLTA + Crypto aus / HLTA + crypto off
  rfidFieldOff();
  gRfidHold       = true;
  gRfidHoldMisses = 0;
}

bool rfidHeldCardGone() {
  if (!gRfidHold) return true;
  rfidFieldOn();
  setRfidTimerReload(kRfidProbeReload);
  const bool present = rfid.PICC_IsNewCardPresent();
  setRfidTimerReload(gRfidTimerReload);
  const bool same = present && rfid.PICC_ReadCardSerial() && cardUidString() == gRfidHoldUid;
  rfidFieldOff();
  if (same) {
    gRfidHoldMisses = 0;
    return false;
  }
  // Only two misses in a row count as the card being gone.
  if (!present && ++gRfidHoldMisses < 2) return false;
  gRfidHoldMisses = 0;
  gRfidHold       = false;
  return true;
}

CardKind cardKind() {
  const uint8_t type = rfid.PICC_GetType(rfid.uid.sak);
  if (type == MFRC522_I2C::PICC_TYPE_MIFARE_MINI ||
      type == MFRC522_I2C::PICC_TYPE_MIFARE_1K ||
      type == MFRC522_I2C::PICC_TYPE_MIFARE_4K) {
    return CardKind::Classic;
  }
  // NTAG213/215/216 and Ultralight all report SAK 0x00
  if (type == MFRC522_I2C::PICC_TYPE_MIFARE_UL) return CardKind::Ultralight;
  return CardKind::None;
}

const char* cardKindLabel(CardKind kind) {
  switch (kind) {
    case CardKind::Classic:    return "MIFARE Classic";
    case CardKind::Ultralight: return "NTAG / Ultralight";
    default:                   return "unknown";
  }
}

// ---- Ultralight / NTAG: 4 bytes per page ----------------------------------
// MIFARE_Read always returns 16 bytes, i.e. four pages at once.
bool ulRead16(uint8_t page, uint8_t* out16) {
  uint8_t buffer[18];
  uint8_t size = sizeof(buffer);
  if (rfid.MIFARE_Read(page, buffer, &size) != MFRC522_I2C::STATUS_OK) return false;
  memcpy(out16, buffer, 16);
  return true;
}

bool ulWritePage(uint8_t page, const uint8_t* data4) {
  return rfid.MIFARE_Ultralight_Write(page, const_cast<uint8_t*>(data4), 4) ==
         MFRC522_I2C::STATUS_OK;
}

bool ulWrite16(uint8_t firstPage, const uint8_t* data16) {
  for (uint8_t i = 0; i < 4; ++i) {
    if (!ulWritePage(static_cast<uint8_t>(firstPage + i), data16 + i * 4)) return false;
  }
  return true;
}

String cardUidString() {
  String uid;
  char buf[4];
  for (uint8_t i = 0; i < rfid.uid.size; ++i) {
    snprintf(buf, sizeof(buf), "%02X", rfid.uid.uidByte[i]);
    uid += buf;
  }
  return uid;
}

// ---- Access to the NDEF data area, 16 bytes at a time ----------------------
bool cardReadChunk(CardKind kind, size_t chunk, uint8_t* out16) {
  if (kind == CardKind::Classic) return rfidReadBlock(classicDataBlock(chunk), out16);
  return ulRead16(static_cast<uint8_t>(kUlDataPage + chunk * 4), out16);
}

bool cardWriteChunk(CardKind kind, size_t chunk, const uint8_t* data16) {
  if (kind == CardKind::Classic) return rfidWriteBlock(classicDataBlock(chunk), data16);
  return ulWrite16(static_cast<uint8_t>(kUlDataPage + chunk * 4), data16);
}

// ---------------------------------------------------------------------------
// NDEF: a single text record (Well Known, UTF-8, language "en")
//
//   TLV      : 03 <len> ... FE
//   Record   : D1 01 <plen> 54 | 02 'e' 'n' | <text>
//              D1 = MB|ME|SR|TNF=1 (Well Known), 54 = 'T'
// ---------------------------------------------------------------------------
size_t buildNdefText(const String& text, uint8_t* out, size_t cap) {
  const size_t textLen    = text.length();
  const size_t payloadLen = 3 + textLen;          // Status + "en" + text
  const size_t recordLen  = 4 + payloadLen;       // Header + type length + length + type
  const size_t total      = 2 + recordLen + 1;    // TLV header + record + terminator
  if (payloadLen > 255 || total > cap) return 0;

  size_t i = 0;
  out[i++] = 0x03;                                       // TLV: NDEF message
  out[i++] = static_cast<uint8_t>(recordLen);
  out[i++] = 0xD1;                                       // MB|ME|SR|TNF=Well Known
  out[i++] = 0x01;                                       // Type length
  out[i++] = static_cast<uint8_t>(payloadLen);
  out[i++] = 'T';                                        // Type "Text"
  out[i++] = 0x02;                                       // UTF-8, language code 2 chars
  out[i++] = 'e';
  out[i++] = 'n';
  for (size_t k = 0; k < textLen; ++k) out[i++] = static_cast<uint8_t>(text[k]);
  out[i++] = 0xFE;                                       // TLV: end

  // Pad to a multiple of 16 so that whole blocks are written
  while (i % 16 != 0 && i < cap) out[i++] = 0x00;
  return i;
}

// Finds the first text record in the data stream and returns its content.
bool parseNdefText(const uint8_t* data, size_t len, String* out) {
  size_t i = 0;

  // Walk the TLV chain until the NDEF message shows up
  size_t msgStart = 0;
  size_t msgLen   = 0;
  while (i < len) {
    const uint8_t tag = data[i++];
    if (tag == 0x00) continue;                     // NULL TLV
    if (tag == 0xFE) return false;                 // End without message
    if (i >= len) return false;

    size_t tlvLen = data[i++];
    if (tlvLen == 0xFF) {                          // 3-byte length
      if (i + 1 >= len) return false;
      tlvLen = (static_cast<size_t>(data[i]) << 8) | data[i + 1];
      i += 2;
    }
    if (tag == 0x03) { msgStart = i; msgLen = tlvLen; break; }
    i += tlvLen;                                   // skip other TLVs
  }
  if (msgLen == 0 || msgStart + msgLen > len) return false;

  // Walk through the records of the message
  size_t p = msgStart;
  const size_t end = msgStart + msgLen;
  while (p < end) {
    const uint8_t header = data[p++];
    const bool shortRec = (header & 0x10) != 0;
    const bool hasId    = (header & 0x08) != 0;
    const uint8_t tnf   = header & 0x07;
    if (p >= end) return false;

    const uint8_t typeLen = data[p++];
    size_t payloadLen = 0;
    if (shortRec) {
      if (p >= end) return false;
      payloadLen = data[p++];
    } else {
      if (p + 3 >= end) return false;
      payloadLen = (static_cast<size_t>(data[p]) << 24) | (static_cast<size_t>(data[p + 1]) << 16) |
                   (static_cast<size_t>(data[p + 2]) << 8) | data[p + 3];
      p += 4;
    }
    uint8_t idLen = 0;
    if (hasId) {
      if (p >= end) return false;
      idLen = data[p++];
    }

    const size_t typePos    = p;
    const size_t payloadPos = p + typeLen + idLen;

    // Some writers store a wrong payload length. On the last
    // record (ME flag) the TLV length therefore takes priority.
    if ((header & 0x40) != 0 && payloadPos < end) {
      const size_t fromTlv = end - payloadPos;
      if (fromTlv != payloadLen) payloadLen = fromTlv;
    }
    if (payloadPos + payloadLen > len) {
      if (payloadPos >= len) return false;
      payloadLen = len - payloadPos;          // better to truncate than to give up
    }

    // Well Known "T" = text record
    if (tnf == 0x01 && typeLen == 1 && data[typePos] == 'T' && payloadLen >= 1) {
      const uint8_t status  = data[payloadPos];
      const uint8_t langLen = status & 0x3F;
      if (payloadLen > static_cast<size_t>(1 + langLen)) {
        const size_t textPos = payloadPos + 1 + langLen;
        const size_t textLen = payloadLen - 1 - langLen;
        String text;
        text.reserve(textLen + 1);
        for (size_t k = 0; k < textLen; ++k) {
          const uint8_t b = data[textPos + k];
          if (b == 0x00 || b == 0xFE) break;   // Padding bytes / TLV end
          text += static_cast<char>(b);
        }
        *out = text;
        return true;
      }
    }

    p = payloadPos + payloadLen;
    if ((header & 0x40) != 0) break;               // ME: last record
  }
  return false;
}

// ---------------------------------------------------------------------------
// Read the card content: NDEF first, else the old raw format "C64UPATH"
// ---------------------------------------------------------------------------
struct CardContent {
  bool   ok       = false;
  bool   isNdef   = false;
  bool   isLegacy = false;
  String text;                 // Raw text from the card
  String error;
};

CardContent readCardContent(CardKind kind) {
  CardContent result;
  if (kind == CardKind::None) {
    result.error = "card type not supported";
    return result;
  }

  static uint8_t buffer[kNdefBufSize];
  memset(buffer, 0, sizeof(buffer));

  if (!cardReadChunk(kind, 0, buffer)) {
    result.error = (kind == CardKind::Classic) ? "block 4 unreadable (key?)"
                                               : "page 4 unreadable";
    return result;
  }
  cardReadChunk(kind, 1, buffer + 16);

  // Old raw format?
  if (memcmp(buffer, kMagic, sizeof(kMagic)) == 0) {
    const uint8_t len = buffer[9];
    if (len == 0 || len > 128) {
      result.error = "length invalid";
      return result;
    }
    String path;
    path.reserve(len + 1);
    static const uint8_t legacyBlocks[] = {5, 6, 8, 9, 10, 12, 13, 14};
    size_t remaining = len;
    for (size_t i = 0; i < 8 && remaining > 0; ++i) {
      uint8_t data[16] = {0};
      const bool ok = (kind == CardKind::Classic)
                          ? rfidReadBlock(legacyBlocks[i], data)
                          : ulRead16(static_cast<uint8_t>(8 + i * 4), data);
      if (!ok) {
        result.error = "read error (legacy format)";
        return result;
      }
      const size_t take = std::min<size_t>(16, remaining);
      for (size_t k = 0; k < take; ++k) path += static_cast<char>(data[k]);
      remaining -= take;
    }
    result.ok       = true;
    result.isLegacy = true;
    result.text     = path;
    return result;
  }

  // NDEF: take the length from the TLV and read only as much as needed
  size_t needed = sizeof(buffer);
  if (buffer[0] == 0x03) {
    needed = (buffer[1] == 0xFF)
                 ? 4 + ((static_cast<size_t>(buffer[2]) << 8) | buffer[3])
                 : 2 + static_cast<size_t>(buffer[1]) + 1;
    needed = std::min(needed, sizeof(buffer));
  }

  size_t have = 16;
  for (size_t chunk = 1; have < needed; ++chunk) {
    if (!cardReadChunk(kind, chunk, buffer + have)) break;
    have += 16;
    if (have + 16 > sizeof(buffer)) break;
  }

  String text;
  if (parseNdefText(buffer, have, &text)) {
    result.ok     = true;
    result.isNdef = true;
    result.text   = text;
    return result;
  }

  result.error = (buffer[0] == 0x03) ? "NDEF without text record" : "no NDEF text";
  return result;
}

// ---------------------------------------------------------------------------
// Write a card: always as an NDEF text record
// ---------------------------------------------------------------------------
bool writeCardText(CardKind kind, const String& text, String* errorOut) {
  if (kind == CardKind::None) {
    if (errorOut) *errorOut = "card type not supported";
    return false;
  }
  if (text.isEmpty() || text.length() > kMaxTextLen) {
    if (errorOut) *errorOut = "text too long (max " + String(kMaxTextLen) + ")";
    return false;
  }

  static uint8_t buffer[kNdefBufSize];
  const size_t total = buildNdefText(text, buffer, sizeof(buffer));
  if (total == 0) {
    if (errorOut) *errorOut = "NDEF does not fit";
    return false;
  }

  const size_t chunks = total / 16;
  for (size_t chunk = 0; chunk < chunks; ++chunk) {
    if (!cardWriteChunk(kind, chunk, buffer + chunk * 16)) {
      if (errorOut) {
        *errorOut = (chunk == 0) ? "card not writable"
                                 : "card too small from block " + String(chunk);
      }
      return false;
    }
  }

  // Check: read back and compare
  const CardContent check = readCardContent(kind);
  if (!check.ok || check.text != text) {
    if (errorOut) *errorOut = check.ok ? "verification mismatch" : check.error;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Switching the device itself off (command card CMD:M5OFF)
//
// M5.Power.powerOff() switches off completely on battery. With USB attached
// the ESP32 keeps running - M5Unified then puts it into deep sleep, a press on
// the power or reset button starts it again.
// ---------------------------------------------------------------------------
constexpr uint32_t kDeviceOffBootGuardMs = 8000;

void shutdownDevice() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(rgb565(255, 170, 84), TFT_BLACK);
  M5.Display.setTextSize(3);
  M5.Display.drawString("OFF", M5.Display.width() / 2, M5.Display.height() / 2);
  delay(600);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);
  M5.Power.powerOff();
}

// ---------------------------------------------------------------------------
// Command cards
//
//     CMD:RESET
//     CMD:REBOOT
//     CMD:MENU
//     CMD:POWEROFF=0      power off immediately
//     CMD:POWEROFF=8      prompt, 8 s to confirm
//     CMD:POWEROFF        prompt with the time configured on the device
//     CMD:M5OFF           switch the Stick itself off
//     CMD:KERNAL=JiffyDOS_C64.bin  switch the Kernal (permanent, reboot)
//     CMD:CFG=JiffyDos601.cfg      load a configuration from the c64u (permanent, reboot)
//     CMD:CPU=10          set the CPU to 10 MHz
//     CMD:JOY             toggle the joystick ports (Normal <-> Swapped)
//     CMD:JOY=SWAPPED     set the ports fixed; also NORMAL, WASD1, WASD2
//     CMD:DIRECT=192.168.4  switch direct mode on with this network
//     CMD:DIRECT=OFF      direct mode off, back to the stored WiFi
//     CMD:DIRECT          toggle direct mode
//
// Upper/lower case and spaces do not matter. M5Dial and Core use and
// M5Dial and Core - one card works on all devices.
// ---------------------------------------------------------------------------
constexpr const char* kCardCmdPrefix = "CMD:";

String sanitizeCardText(const String& text) {
  String out;
  out.reserve(text.length() + 1);
  for (size_t i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (static_cast<uint8_t>(c) >= 0x20) out += c;
  }
  out.trim();
  return out;
}

bool parseCardCommand(const String& text, CardCommand* out) {
  String t = text;
  t.trim();
  String head = t.substring(0, 4);
  head.toUpperCase();
  if (head != kCardCmdPrefix) return false;

  String body = t.substring(4);
  body.trim();

  String arg;
  const int eq = body.indexOf('=');
  if (eq >= 0) {
    arg  = body.substring(eq + 1);
    body = body.substring(0, eq);
    arg.trim();
    body.trim();
  }
  body.toUpperCase();

  CardCommand cmd;
  cmd.arg    = arg;
  cmd.hasArg = (eq >= 0);

  if      (body == "RESET")    cmd.cmd = CardCmd::Reset;
  else if (body == "REBOOT")   cmd.cmd = CardCmd::Reboot;
  else if (body == "MENU")     cmd.cmd = CardCmd::UltiMenu;
  else if (body == "POWEROFF") cmd.cmd = CardCmd::PowerOff;
  else if (body == "M5OFF" || body == "DIALOFF") cmd.cmd = CardCmd::DeviceOff;
  else if (body == "CPU")      cmd.cmd = CardCmd::CpuSpeed;
  else if (body == "JOY" || body == "JOYSTICK") cmd.cmd = CardCmd::JoySwap;
  else if (body == "DIRECT" || body == "DIREKT") cmd.cmd = CardCmd::Direct;
  else if (body == "KERNAL" || body == "KERNEL") cmd.cmd = CardCmd::Kernal;
  else if (body == "CFG" || body == "CONFIG") cmd.cmd = CardCmd::Config;
  else return false;

  if (cmd.cmd == CardCmd::CpuSpeed && arg.isEmpty()) return false;
  if (cmd.cmd == CardCmd::Kernal && arg.isEmpty()) return false;
  if (cmd.cmd == CardCmd::Config && arg.isEmpty()) return false;

  *out = cmd;
  return true;
}

// Confirmation time of a PowerOff command in seconds.
// Without an argument the device setting applies, 0 means "no prompt".
uint8_t cardPowerOffSeconds(const CardCommand& c) {
  if (!c.hasArg) return app.settings.cardConfirmS;
  const long v = c.arg.toInt();
  if (v <= 0) return 0;
  return static_cast<uint8_t>(std::min<long>(v, 60));
}

String cardCommandText(const CardCommand& c) {
  switch (c.cmd) {
    case CardCmd::Reset:    return "CMD:RESET";
    case CardCmd::Reboot:   return "CMD:REBOOT";
    case CardCmd::UltiMenu: return "CMD:MENU";
    case CardCmd::PowerOff: return "CMD:POWEROFF=" + String(cardPowerOffSeconds(c));
    case CardCmd::DeviceOff: return "CMD:M5OFF";
    case CardCmd::CpuSpeed: return "CMD:CPU=" + c.arg;
    case CardCmd::JoySwap:  return (c.hasArg && !c.arg.isEmpty())
                                   ? ("CMD:JOY=" + joyTokenFromValue(c.arg))
                                   : String("CMD:JOY");
    case CardCmd::Direct:   return c.hasArg ? ("CMD:DIRECT=" + c.arg) : String("CMD:DIRECT");
    case CardCmd::Kernal:   return "CMD:KERNAL=" + c.arg;
    case CardCmd::Config:   return "CMD:CFG=" + c.arg;
    default:                return "";
  }
}

String cardCommandLabel(const CardCommand& c) {
  switch (c.cmd) {
    case CardCmd::Reset:    return "Reset";
    case CardCmd::Reboot:   return "Reboot";
    case CardCmd::UltiMenu: return "Ultimate Menu";
    case CardCmd::PowerOff: {
      const uint8_t sec = cardPowerOffSeconds(c);
      return sec == 0 ? String("PowerOff direct")
                      : ("PowerOff, " + String(sec) + "s prompt");
    }
    case CardCmd::DeviceOff: return "Stick Power Off";
    case CardCmd::CpuSpeed: return "CPU " + c.arg + " MHz";
    case CardCmd::JoySwap:  return (c.hasArg && !c.arg.isEmpty())
                                   ? ("Joystick " + joyLabelFromToken(c.arg))
                                   : String("Swap Joystick");
    case CardCmd::Kernal:   return "Kernal " + kernalLabel(c.arg);
    case CardCmd::Config:   return "Config " + c.arg;
    case CardCmd::Direct: {
      String a = c.arg;
      a.toUpperCase();
      if (!c.hasArg)   return "Direct mode on/off";
      if (a == "OFF")  return "Direct mode off";
      return "Direct mode " + c.arg + ".x";
    }
    default:                return "?";
  }
}

// ---- Pick list for writing a card -----------------------------------------
// Fixed commands first, then the joystick values and the CPU steps the
// c64u offers.
constexpr size_t kCmdFixedCount = 10;

size_t cmdListCount() {
  return kCmdFixedCount + app.joyChoiceCount + app.cpuChoiceCount + app.kernalChoiceCount + gCfgCardCount;
}

CardCommand cmdListAt(size_t index) {
  CardCommand c;
  switch (index) {
    case 0: c.cmd = CardCmd::Reset;    return c;
    case 1: c.cmd = CardCmd::Reboot;   return c;
    case 2: c.cmd = CardCmd::UltiMenu; return c;
    case 3: c.cmd = CardCmd::PowerOff; c.arg = "0"; c.hasArg = true; return c;
    case 4:
      c.cmd    = CardCmd::PowerOff;
      c.arg    = String(app.settings.cardConfirmS);
      c.hasArg = true;
      return c;
    case 5: c.cmd = CardCmd::DeviceOff; return c;
    case 6: c.cmd = CardCmd::JoySwap; return c;   // toggle, without argument
    // Direct mode: first the network currently set, then the other of the
    // two usual ones, last "off".
    case 7:
      c.cmd = CardCmd::Direct; c.arg = gDirectNet; c.hasArg = true;
      return c;
    case 8:
      c.cmd    = CardCmd::Direct;
      c.arg    = (gDirectNet == kDirectNetDef) ? String(kDirectNetAlt) : String(kDirectNetDef);
      c.hasArg = true;
      return c;
    case 9: c.cmd = CardCmd::Direct; c.arg = "OFF"; c.hasArg = true; return c;
    default: break;
  }
  size_t rest = index - kCmdFixedCount;
  if (rest < app.joyChoiceCount) {
    c.cmd    = CardCmd::JoySwap;
    c.arg    = joyTokenFromValue(app.joyOptions[rest]);
    c.hasArg = true;
    return c;
  }
  rest -= app.joyChoiceCount;
  if (rest < app.cpuChoiceCount) {
    c.cmd    = CardCmd::CpuSpeed;
    c.arg    = extractDigits(app.cpuDisplayOptions[rest]);
    c.hasArg = true;
    return c;
  }
  rest -= app.cpuChoiceCount;
  if (rest < app.kernalChoiceCount) {
    c.cmd    = CardCmd::Kernal;
    c.arg    = app.kernalOptions[rest];
    c.hasArg = true;
    return c;
  }
  rest -= app.kernalChoiceCount;
  if (rest < gCfgCardCount) {
    c.cmd    = CardCmd::Config;
    c.arg    = gCfgCardFiles[rest];
    c.hasArg = true;
  }
  return c;
}

// Tag shown next to the list entry.
const char* cmdListTag(size_t index) {
  if (index < kCmdFixedCount) return "";
  size_t rest = index - kCmdFixedCount;
  if (rest < app.joyChoiceCount) return "JOY";
  rest -= app.joyChoiceCount;
  if (rest < app.cpuChoiceCount) return "CPU";
  rest -= app.cpuChoiceCount;
  if (rest < app.kernalChoiceCount) return "KRN";
  return "CFG";
}

// ------------------------------------------------------------
// WiFi
// ------------------------------------------------------------
// Connects to the next saved network. With several entries it
// advances on every attempt until one answers.
void startDirectAp(uint32_t now);

void beginWiFi(uint32_t now) {
  if (gDirectMode) { startDirectAp(now); return; }
  if (!hasWiFiConfig()) return;
  if (gWifiTry >= gWifiCount) gWifiTry = 0;

  const WifiProfile& profile = gWifiProfiles[gWifiTry];

  // While the setup portal runs, the access point stays up.
  if (!app.portalActive) WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);                  // no modem sleep, otherwise sluggish
  WiFi.begin(profile.ssid.c_str(), profile.pass.c_str());
  app.lastWiFiAttemptMs = now;

  if (gWifiCount > 1) gWifiTry = (gWifiTry + 1) % gWifiCount;
}

// Remembers which network the connection came up on. After a dropout that one
// is tried first instead of blindly taking the next. With two stored networks
// of which only one is reachable, this otherwise costs a full retry cycle
// every other time.
bool gWifiNoted = false;

// ---------------------------------------------------------------------------
// Direct mode: own access point
// ---------------------------------------------------------------------------
// Like the setup portal, without a station part: an active STA would search
// for the home network in the background, change channel and keep
// throwing the c64u off the network.
// Number of the direct network. Several devices in direct mode at one table
// need different network names, otherwise a c64u may join the wrong one:
// "C64uRemote-Direct-1" to "-9". Without a number the old name stays. The
// number lives only in the network name (gDirectSsid); a name set freely via
// /wifi.txt counts as "custom" (-1).
int directNumFromSsid(const String& ssid) {
  if (ssid == kDirectSsidDef) return 0;
  const String prefix = String(kDirectSsidDef) + "-";
  if (ssid.length() == prefix.length() + 1 && ssid.startsWith(prefix)) {
    const char c = ssid[ssid.length() - 1];
    if (c >= '1' && c <= '9') return c - '0';
  }
  return -1;
}

// Radio channel: without a number 6 as before, with a number 1, 6, 11 in turn -
// the three channels in the 2.4 GHz band that do not overlap.
uint8_t directChannel() {
  const int num = directNumFromSsid(gDirectSsid);
  if (num <= 0) return kDirectChannel;
  static const uint8_t kChannels[3] = {1, 6, 11};
  return kChannels[(num - 1) % 3];
}

void startDirectAp(uint32_t now) {
  app.lastWiFiAttemptMs = now;
  if (app.portalActive) return;          // portal has priority, continues here afterwards

  IPAddress apIp;
  IPAddress leaseStart;
  if (!directNetValid(gDirectNet)) gDirectNet = kDirectNetDef;
  apIp.fromString(directIp(kDirectApHost));
  leaseStart.fromString(directIp(kDirectC64Host));

  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);
  delay(60);
  WiFi.mode(WIFI_AP);
  WiFi.setSleep(false);
  // Start the AP first, then set the addresses. The other way round, depending
  // on the core version, the default 192.168.4.1 stays - the setup portal never
  // notices because it uses exactly this address.
  gDirectApUp = WiFi.softAP(gDirectSsid.c_str(), gDirectPass.c_str(), directChannel(),
                            0 /*sichtbar*/, kDirectMaxClients);
  delay(100);
  // The DHCP server hands out from <net>.64 - first come gets .64.
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0), leaseStart);
  delay(60);

  gDirectHost = directIp(kDirectC64Host);
  Serial.printf("Direct mode %s: SSID %s, IP %s, c64u %s\n",
                gDirectApUp ? "active" : "FAILED", gDirectSsid.c_str(),
                WiFi.softAPIP().toString().c_str(), gDirectHost.c_str());
}

void stopDirectAp() {
  if (!gDirectApUp) return;
  WiFi.softAPdisconnect(true);
  gDirectApUp = false;
}

// Addresses of all devices currently connected to the access point.
size_t directStationIps(uint32_t* out, size_t maxCount) {
  wifi_sta_list_t      wifiList;
  esp_netif_sta_list_t ipList;
  memset(&wifiList, 0, sizeof(wifiList));
  memset(&ipList, 0, sizeof(ipList));
  if (esp_wifi_ap_get_sta_list(&wifiList) != ESP_OK) return 0;
  if (esp_netif_get_sta_list(&wifiList, &ipList) != ESP_OK) return 0;
  size_t count = 0;
  for (int i = 0; i < ipList.num && count < maxCount; ++i) {
    if (ipList.sta[i].ip.addr != 0) out[count++] = ipList.sta[i].ip.addr;
  }
  return count;
}

// The c64u does not answer at the address just tried: take the next
// candidate. Order: first <net>.64, then all
// connected devices. After the last one it starts over.
//
// If the c64u has already answered at the current address, the switch only
// happens after the second failure in a row - it occasionally refuses on its
// own (see sendApiRequest), which should not change the address right away.
String  gDirectConfirmed;
uint8_t gDirectMisses = 0;

void directConfirmHost() {
  gDirectConfirmed = gDirectHost;
  gDirectMisses    = 0;
}

void directNextCandidate() {
  if (!gDirectMode) return;
  if (gDirectHost == gDirectConfirmed && ++gDirectMisses < 2) return;
  gDirectMisses = 0;

  String   cand[kDirectCandMax];
  size_t   count = 0;
  cand[count++] = directIp(kDirectC64Host);

  uint32_t ips[kDirectCandMax - 1];
  const size_t found = directStationIps(ips, kDirectCandMax - 1);
  for (size_t i = 0; i < found && count < kDirectCandMax; ++i) {
    const String ip = IPAddress(ips[i]).toString();
    if (ip != cand[0]) cand[count++] = ip;
  }

  size_t current = 0;
  for (size_t i = 0; i < count; ++i) {
    if (cand[i] == gDirectHost) { current = i; break; }
  }
  gDirectHost = cand[(current + 1) % count];
}

// Like staSsid(): ask the driver for the number of stations at most every
// 500 ms - serviceWiFi() needs it on every loop pass.
size_t directStationCount() {
  static size_t   cached = 0;
  static uint32_t atMs   = 0;
  static bool     valid  = false;
  if (!gDirectApUp) { valid = false; return 0; }
  const uint32_t now = millis();
  if (!valid || now - atMs >= 500) {
    cached = WiFi.softAPgetStationNum();
    atMs   = now;
    valid  = true;
  }
  return cached;
}

// After a device joins, the c64u needs a few seconds for DHCP and its HTTP
// server - the first test then often comes too early. Instead of asking again
// only after kConnectionProbeMs, check a few times in quick succession, on
// any page, until it answers.
constexpr uint32_t kDirectRecheckMs    = 3000;
constexpr uint8_t  kDirectRecheckCount = 6;
uint8_t  gDirectRechecks  = 0;
uint32_t gDirectRecheckAt = 0;

void directScheduleRechecks(uint32_t now) {
  gDirectRechecks  = kDirectRecheckCount;
  gDirectRecheckAt = now + kDirectRecheckMs;
}

bool directRecheckDue(uint32_t now) {
  if (!gDirectMode || app.connection.authOk) { gDirectRechecks = 0; return false; }
  if (gDirectRechecks == 0 || static_cast<int32_t>(now - gDirectRecheckAt) < 0) return false;
  --gDirectRechecks;
  gDirectRecheckAt = now + kDirectRecheckMs;
  return true;
}

// When the last device has left, restart the DHCP server. It hands out
// addresses via a pointer that only moves forward: if the c64u releases its
// address when leaving or asks for the old one when coming back, the server
// drops the entry and takes the next one (.65, .66 ...). A restart empties the
// table and puts the pointer back to <net>.64.
// Only with no devices connected - otherwise an address could be handed out
// twice, because the server forgets the existing assignments.
void directRestartDhcp() {
  IPAddress apIp;
  IPAddress leaseStart;
  apIp.fromString(directIp(kDirectApHost));
  leaseStart.fromString(directIp(kDirectC64Host));
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0), leaseStart);
  gDirectHost = directIp(kDirectC64Host);
  Serial.println("Direct mode: all devices gone, DHCP starts at .64 again");
}

void probeAbort();
// ---------------------------------------------------------------------------
// Switching direct mode
// ---------------------------------------------------------------------------
// Everything belonging to the old connection (status test, found address,
// CPU value) is discarded - then everything is checked afresh.
void resetDirectState() {
  probeAbort();
  app.connection            = ConnectionState();
  app.lastConnectionProbeMs = 0;
  app.currentCpuValue       = "Unknown";
  gDirectConfirmed          = "";
  gDirectMisses             = 0;
  gDirectHost               = directIp(kDirectC64Host);
}

// reconnect = false: the caller connects by itself afterwards (e.g. to
// a network just chosen).
void setDirectMode(bool on, uint32_t now, bool reconnect = true) {
  if (gDirectMode == on) return;
  gDirectMode = on;
  saveNetConfig();
  resetDirectState();
  if (!on) {
    stopDirectAp();
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
  }
  app.lastWiFiAttemptMs = 0;
  if (reconnect && !app.portalActive) beginWiFi(now);   // starts the AP or connects to WiFi
}

// New address range. If direct mode is running, the AP restarts right away -
// the c64u then reconnects by itself.
void setDirectNet(const String& net, uint32_t now) {
  if (!directNetValid(net) || net == gDirectNet) return;
  gDirectNet = net;
  saveNetConfig();
  resetDirectState();
  if (gDirectMode && !app.portalActive) {
    stopDirectAp();
    startDirectAp(now);
  }
}

// New network number (0 = without number). If direct mode is running, the AP
// restarts with the new name and channel right away.
void setDirectNum(int num, uint32_t now) {
  gDirectSsid = num <= 0 ? String(kDirectSsidDef) : String(kDirectSsidDef) + "-" + String(num);
  saveNetConfig();
  resetDirectState();
  if (gDirectMode && !app.portalActive) {
    stopDirectAp();
    startDirectAp(now);
  }
}

void serviceWiFi(uint32_t now) {
  if (app.portalActive) return;          // Portal takes priority
  if (gDirectMode) {
    // If the access point is gone (start failed or ended from outside),
    // restart it at the normal retry interval.
    if ((!gDirectApUp || WiFi.getMode() != WIFI_AP) &&
        (app.lastWiFiAttemptMs == 0 || now - app.lastWiFiAttemptMs >= kWiFiRetryMs)) {
      startDirectAp(now);
    }
    // Last device gone: reset DHCP so the c64u gets .64 again.
    static size_t lastStations = 0;
    const size_t stations = directStationCount();
    if (gDirectApUp && lastStations > 0 && stations == 0) directRestartDhcp();
    lastStations = stations;
    return;
  }
  if (!hasWiFiConfig()) return;
  if (WiFi.status() == WL_CONNECTED) {
    if (!gWifiNoted) {
      const int index = wifiProfileIndex(staSsid());
      if (index >= 0) gWifiTry = static_cast<size_t>(index);
      gWifiNoted = true;
    }
    return;
  }
  gWifiNoted = false;

  if (app.lastWiFiAttemptMs == 0 || now - app.lastWiFiAttemptMs >= kWiFiRetryMs) {
    beginWiFi(now);
  }
}

// Refreshes the known connection status in the background at coarse intervals.
// This lets the RGB LED show the real overall status without having to run a
// manual look at the status page every time.
// ---------------------------------------------------------------------------
// Non-blocking pre-check (as on the M5Dial)
//
// If the c64u is off or not on the network, every HTTP call waits until the
// connect deadline runs out (up to three attempts) - the loop stands still for
// that long and neither buttons nor screen respond. While the c64u counts as
// unreachable, the periodic status check therefore first knocks with a
// non-blocking TCP connect on port 80. The loop keeps running; only when the
// c64u answers does the real HTTP query follow.
// ---------------------------------------------------------------------------
enum class ProbeState { Pending, Answered, Silent, NotPossible };

int      gProbeFd      = -1;
uint32_t gProbeStartMs = 0;
bool     gProbeSent    = false;
uint32_t gProbeSentMs  = 0;
constexpr uint32_t kProbeConnectMs = 4500;
constexpr uint32_t kProbeReplyMs   = 3000;

void probeAbort() {
  if (gProbeFd >= 0) {
    ::close(gProbeFd);
    gProbeFd = -1;
  }
  gProbeSent = false;
}

ProbeState probeStart(uint32_t now) {
  probeAbort();
  rfidFieldOff();
  // Only with a plain IP address - a host name would need a blocking lookup,
  // in that case ask directly via HTTP as before.
  IPAddress ip;
  if (!ip.fromString(targetHost())) return ProbeState::NotPossible;

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return ProbeState::NotPossible;
  ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_port        = htons(80);
  addr.sin_addr.s_addr = static_cast<uint32_t>(ip);
  if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0 &&
      errno != EINPROGRESS) {
    ::close(fd);
    return ProbeState::Silent;
  }
  gProbeFd      = fd;
  gProbeStartMs = now;
  return ProbeState::Pending;
}

// Checks without waiting how far the pre-check has got. It sends a complete
// request and reads the reply to the end: the HTTP server in the c64u serves
// one connection at a time, a half-open connection must not hold it up.
ProbeState probePoll(uint32_t now) {
  if (gProbeFd < 0) return ProbeState::Silent;

  if (!gProbeSent) {
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(gProbeFd, &writable);
    struct timeval noWait = {0, 0};
    const int ready = ::select(gProbeFd + 1, nullptr, &writable, nullptr, &noWait);
    if (ready == 0) {
      if (now - gProbeStartMs < kProbeConnectMs) return ProbeState::Pending;
      probeAbort();
      return ProbeState::Silent;
    }
    int       sockErr = -1;
    socklen_t len     = sizeof(sockErr);
    if (ready > 0) ::getsockopt(gProbeFd, SOL_SOCKET, SO_ERROR, &sockErr, &len);
    if (sockErr != 0) {
      probeAbort();
      // ECONNREFUSED: the c64u is there and just turned us down.
      return sockErr == ECONNREFUSED ? ProbeState::Answered : ProbeState::Silent;
    }
    String req = "GET /v1/version HTTP/1.1\r\nHost: " + targetHost() + "\r\n";
    if (!targetPassword().isEmpty()) req += "X-Password: " + targetPassword() + "\r\n";
    req += "Connection: close\r\n\r\n";
    ::send(gProbeFd, req.c_str(), req.length(), 0);
    gProbeSent   = true;
    gProbeSentMs = now;
    return ProbeState::Pending;
  }

  char buf[128];
  for (;;) {
    const int n = ::recv(gProbeFd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n > 0) continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
        now - gProbeSentMs < kProbeReplyMs) {
      return ProbeState::Pending;
    }
    break;   // 0 = c64u closed, otherwise error or deadline passed
  }
  probeAbort();
  // The connection stood - the c64u is there. The normal path does the rest.
  return ProbeState::Answered;
}

// ===========================================================================
//  Wake on LAN
// ===========================================================================
// From c64u firmware 1.2 on the c64u can be woken over WiFi (setting
// "Wake on LAN" in the Power Settings group). It is woken by a magic packet to
// its WiFi MAC - not to its IP address. The c64u reports the MAC under /v1/info
// as "wifi_mac"; it is learned when connecting and stored.
// If the c64u is missing for a while, the request "Wake c64u?" opens with
// NO/YES (B or joystick chooses, power button or joystick button confirms,
// A = NO) - once per outage. The PowerOff menu item is then called Wake;
// it and joystick down on the home screen open the same request.
// In direct mode the wake-up goes to the device's own WiFi; the request only
// appears there when a device is logged in (the sleeping c64u).
const uint16_t kWolColOk   = rgb565(110, 230, 170);
const uint16_t kWolColWarn = rgb565(255, 170, 84);
const uint16_t kWolColErr  = rgb565(255, 120, 96);
constexpr uint32_t kWolAskDelayMs  = 5000;    // c64u must be missing this long
constexpr uint32_t kWolAskDirectMs = 15000;   // direct mode: time after login
constexpr uint32_t kWolAskMs       = 20000;   // request closes itself (= NO)
// After the wake-up, look for the c64u at these times (ms after sending)
constexpr uint32_t kWolRecheckMs[] = {4000, 8000, 13000, 20000, 30000, 45000};
constexpr uint8_t  kWolRecheckCount = sizeof(kWolRecheckMs) / sizeof(kWolRecheckMs[0]);
// The wake-up call is repeated every 0.7 s for 30 s (ms after the first
// send). A sleeping c64u only listens to the WiFi at intervals; a single
// burst of packets is easily lost then. Repeating stops as soon as it
// answers.
constexpr uint32_t kWolRepeatEveryMs = 700;
constexpr uint32_t kWolRepeatForMs   = 30000;
uint32_t gWolLastRepeatMs = 0;
// YES confirmed, but the WiFi is not up yet (e.g. right after power-on):
// the wake-up call goes out as soon as the connection is there.
bool     gWolWakePending   = false;
uint32_t gWolPendingSince  = 0;
constexpr uint32_t kWolPendingMaxMs = 60000;   // give up after this

int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Reads 12 hex digits, separators (: - . space) are ignored.
bool parseMac(const String& text, uint8_t out[6]) {
  int digits = 0;
  for (size_t i = 0; i < text.length(); ++i) {
    const char c = text[i];
    if (c == ':' || c == '-' || c == '.' || c == ' ') continue;
    const int v = hexNibble(c);
    if (v < 0 || digits >= 12) return false;
    if (digits % 2 == 0) out[digits / 2] = static_cast<uint8_t>(v << 4);
    else                 out[digits / 2] |= static_cast<uint8_t>(v);
    ++digits;
  }
  if (digits != 12) return false;
  bool allZero = true, allFf = true;
  for (int i = 0; i < 6; ++i) { allZero &= (out[i] == 0); allFf &= (out[i] == 0xFF); }
  return !allZero && !allFf;
}

String normalizeMac(const String& text) {
  uint8_t mac[6];
  if (!parseMac(text, mac)) return String();
  char buf[18];
  snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  return String(buf);
}

// Redraw when the request changes or the c64u comes or goes.
void wolAskRedraw()      { app.home.frameDirty = true; }
void wolMissingChanged() { app.home.frameDirty = true; }

bool wolAvailable() {
  return netReady() && configReady() && !gC64Mac.isEmpty();
}

// The prompt and WAKE are offered before the WiFi is up - the call is then
// sent as soon as it is there (gWolWakePending).
bool wolCanAsk() { return configReady() && !gC64Mac.isEmpty(); }

// While the c64u is missing or not (yet) reachable - also right after
// power-on - POWER wakes instead of switching off.
bool wolTileWakes() { return wolCanAsk() && (gWolMissing || !app.connection.targetReachable); }

// The request only appears on the home screen and in the menu.
bool wolAskScreen() {
  return app.screen == ScreenMode::Home || app.screen == ScreenMode::Menu;
}

// In direct mode only ask once a device is logged in to the own access
// point and still no c64u answers for a while - a freshly starting c64u
// first needs DHCP and its HTTP server.
bool wolDirectReady(uint32_t now) {
  static uint32_t stationSince = 0;
  if (!gDirectMode) { stationSince = 0; return true; }
  if (directStationCount() == 0) { stationSince = 0; return false; }
  if (stationSince == 0) stationSince = now | 1u;
  return now - stationSince >= kWolAskDirectMs;
}

// Magic packet: 6x FF, then the MAC 16 times. Sent as broadcast into the own
// network (ports 9 and 7), three times - UDP does not always arrive. In direct
// mode the own network is the StickC's WiFi.
bool wolSendMagic(uint8_t rounds = 3) {
  uint8_t mac[6];
  if (!parseMac(gC64Mac, mac)) return false;
  uint8_t packet[102];
  memset(packet, 0xFF, 6);
  for (int i = 0; i < 16; ++i) memcpy(packet + 6 + i * 6, mac, 6);

  const IPAddress bcast = gDirectMode ? WiFi.softAPBroadcastIP() : WiFi.broadcastIP();
  const IPAddress targets[2] = {bcast, IPAddress(255, 255, 255, 255)};
  const uint16_t  ports[2]   = {9, 7};
  WiFiUDP udp;
  bool sent = false;
  for (uint8_t round = 0; round < rounds; ++round) {
    for (const IPAddress& ip : targets) {
      for (const uint16_t port : ports) {
        if (!udp.beginPacket(ip, port)) continue;
        udp.write(packet, sizeof(packet));
        if (udp.endPacket()) sent = true;
      }
    }
    if (round + 1 < rounds) delay(20);
  }
  udp.stop();
  return sent;
}

void wolWake(uint32_t now) {
  gWolOffered = true;
  if (!netReady()) {
    gWolWakePending  = true;
    gWolPendingSince = now;
    setModal("WAKE-UP FOLLOWS WHEN WIFI IS UP", kWolColWarn, now, 3000);
    return;
  }
  if (!wolSendMagic()) {
    setModal("WAKE-UP FAILED", kWolColErr, now, 2000);
    return;
  }
  setModal("WAKE-UP SENT", kWolColOk, now, 2500);
  gWolWakeAtMs   = now;
  gWolLastRepeatMs = now;
  gWolRecheckIdx = 0;
}

// Open the request "Wake c64u?". YES preselected, press confirms.
void wolAskOpenNow(uint32_t now) {
  gWolOffered     = true;          // opens by itself once per outage
  gWolAskOpen     = true;
  gWolAskYes      = true;
  gWolAskArmed    = false;         // only a new button press counts
  gWolAskOpenedMs = now;
  gWolAskUntilMs  = now + kWolAskMs;
  app.modalText   = "";
  wolAskRedraw();
}

void wolAskAnswer(uint32_t now, bool yes) {
  gWolAskOpen = false;
  wolAskRedraw();
  if (yes) wolWake(now);
}

// Change the choice in the request (YES = true).
void wolAskSelect(bool yes, uint32_t now) {
  gWolAskUntilMs = now + kWolAskMs;
  if (gWolAskYes == yes) return;
  gWolAskYes = yes;
  wolAskRedraw();
}

// Called on every failed connection attempt.
void wolOnTargetMissing(uint32_t now) {
  if (gWolMissing) return;
  gWolMissing      = true;
  gWolMissingSince = now;
  wolMissingChanged();
}

// Fetches the WiFi MAC from /v1/info (c64u firmware 1.2 and later) and stores it.
void wolLearnMac() {
  const ApiResponse info = sendApiRequest("GET", "/v1/info", true);
  if (!info.jsonOk) return;
  DynamicJsonDocument doc(1024);
  if (deserializeJson(doc, info.body) != DeserializationError::Ok) return;
  const String mac = normalizeMac(String(doc["wifi_mac"] | ""));
  if (mac.isEmpty() || mac == gC64Mac) return;
  gC64Mac = mac;
  prefs.begin("c64unet", false);
  prefs.putString("cmac", gC64Mac);
  prefs.end();
}

// Runs on every loop() pass.
void wolService(uint32_t now) {
  // When the connection is new, fetch the c64u's MAC.
  static bool wasOk = false;
  const bool ok = app.connection.wifiConnected && app.connection.authOk;
  if (ok && !wasOk) wolLearnMac();
  wasOk = ok;

  const bool directReady = wolDirectReady(now);
  if (app.connection.targetReachable) {
    if (gWolMissing) { gWolMissing = false; wolMissingChanged(); }
    gWolOffered  = false;     // ask again on the next outage
    gWolWakeAtMs = 0;
    gWolWakePending = false;
    if (gWolAskOpen) { gWolAskOpen = false; wolAskRedraw(); }     // it came back by itself
  }

  // Send a queued wake-up call as soon as the WiFi is up.
  if (gWolWakePending) {
    if (netReady()) {
      gWolWakePending = false;
      wolWake(now);
    } else if (now - gWolPendingSince >= kWolPendingMaxMs) {
      gWolWakePending = false;
    }
  }

  if (gWolAskOpen) {
    if (!wolCanAsk() || !wolAskScreen() ||
        static_cast<int32_t>(now - gWolAskUntilMs) >= 0) {
      gWolAskOpen = false;
      wolAskRedraw();
    }
  } else if (gWolMissing && !gWolOffered && gWolWakeAtMs == 0 && directReady &&
             wolAvailable() && wolAskScreen() && (app.modalText.isEmpty() || now > app.modalUntilMs) &&
             now - gWolMissingSince >= kWolAskDelayMs) {
    wolAskOpenNow(now);
  }

  // Repeat the wake-up call until the c64u answers (see kWolRepeatEveryMs).
  if (gWolWakeAtMs != 0 && !app.connection.targetReachable &&
      now - gWolWakeAtMs < kWolRepeatForMs && now - gWolLastRepeatMs >= kWolRepeatEveryMs) {
    gWolLastRepeatMs = now;
    wolSendMagic(1);
  }

  // After the wake-up knock at short intervals instead of every 15 s.
  if (gWolWakeAtMs != 0) {
    if (gWolRecheckIdx >= kWolRecheckCount) {
      gWolWakeAtMs = 0;
    } else if (now - gWolWakeAtMs >= kWolRecheckMs[gWolRecheckIdx]) {
      ++gWolRecheckIdx;
      if (gProbeFd < 0) app.lastConnectionProbeMs = 0;
    }
  }
}

void markTargetMissing() {
  app.connection.targetReachable = false;
  app.connection.authOk          = false;
  app.connection.detail          = "Target unreachable";
  directNextCandidate();
  wolOnTargetMissing(millis());
}

// Decides whether the (blocking) HTTP status query should run now. If the
// c64u counts as unreachable, knock without blocking first.
bool probeDue(uint32_t now) {
  if (gProbeFd >= 0) {
    const ProbeState state = probePoll(now);
    if (state == ProbeState::Pending) return false;
    if (state == ProbeState::Silent) { markTargetMissing(); return false; }
    return true;
  }
  if (app.lastConnectionProbeMs != 0 && now - app.lastConnectionProbeMs < kConnectionProbeMs) {
    return false;
  }
  if (app.connection.targetReachable) return true;
  app.lastConnectionProbeMs = now;
  const ProbeState state = probeStart(now);
  if (state == ProbeState::NotPossible) return true;
  if (state == ProbeState::Silent) markTargetMissing();
  return false;
}

void refreshConnectionStatus(uint32_t now, bool force = false) {
  app.connection.wifiConnected = netReady();

  // Direct mode: when a new device connects to the access point, it is
  // usually the c64u - check right away, starting again at <net>.64.
  static size_t lastStations = 0;
  const size_t stations = directStationCount();
  if (gDirectMode && stations > lastStations && !app.connection.authOk) {
    gDirectHost = directIp(kDirectC64Host);
    force       = true;
    directScheduleRechecks(now);
  }
  lastStations = stations;
  // follow-up check after joining (see directRecheckDue)
  if (directRecheckDue(now)) force = true;

  if (gDirectMode && app.connection.wifiConnected && stations == 0) {
    // Nobody connected - then no attempt is needed.
    gDirectHost                    = directIp(kDirectC64Host);
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = "Direct: c64u not connected";
    // A c64u that was switched off leaves the network - it is missing then,
    // and POWER wakes instead of switching off.
    wolOnTargetMissing(now);
    return;
  }

  if (!configReady()) {
    app.connection.targetReachable = false;
    app.connection.authOk = false;
    app.connection.detail = hasWiFiConfig() ? "Host not set" : "WiFi not configured";
    return;
  }

  if (!app.connection.wifiConnected) {
    app.connection.targetReachable = false;
    app.connection.authOk = false;
    app.connection.detail = "WiFi disconnected";
    return;
  }

  if (!force && !probeDue(now)) return;

  probeAbort();
  app.lastConnectionProbeMs = now;

  const ApiResponse reach = sendApiRequest("GET", "/v1/version", false);
  app.connection.targetReachable = reach.transportOk;
  // A c64u answers /v1/version with JSON - or, if it requires a password
  // and none was sent, with 401/403.
  const bool looksLikeC64u = reach.jsonOk || reach.httpCode == 401 || reach.httpCode == 403;
  if (gDirectMode && looksLikeC64u) directConfirmHost();

  if (!reach.transportOk) {
    app.connection.authOk = false;
    app.connection.detail = reach.errors.isEmpty() ? "Target unreachable" : reach.errors;
    wolOnTargetMissing(now);
    directNextCandidate();                 // in direct mode try the next address
    return;
  }

  if (gDirectMode && !looksLikeC64u) {
    // Someone answered in the direct network, but not a c64u - keep looking.
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = "Direct: no c64u at " + gDirectHost;
    directNextCandidate();
    return;
  }

  // Without a stored password the second request would be byte-identical to the
  // first - the X-Password header is only set when there is one. Every saved
  // request leaves room on the c64u for a second device.
  if (targetPassword().isEmpty()) {
    app.connection.authOk = reach.apiOk;
    app.connection.detail = reach.apiOk ? "Reachable + auth ok"
                                        : (reach.errors.isEmpty() ? "Auth failed" : reach.errors);
    return;
  }

  const ApiResponse auth = sendApiRequest("GET", "/v1/version", true);
  app.connection.authOk = auth.apiOk;
  app.connection.detail = auth.apiOk ? "Reachable + auth ok"
                                     : (auth.errors.isEmpty() ? "Auth failed" : auth.errors);
}

// ------------------------------------------------------------
// Connection test
// ------------------------------------------------------------
void runConnectionTest(uint32_t now) {
  clearPendingPowerOff();
  refreshConnectionStatus(now, true);

  if (!configReady()) {
    setModal("CONFIG MISSING", rgb565(255, 170, 84), now, 1700);
    setScreenMode(ScreenMode::Status, now);
    return;
  }

  if (!app.connection.wifiConnected) {
    beginWiFi(now);
    setModal("WIFI NOT READY", rgb565(255, 170, 84), now, 1700);
    setScreenMode(ScreenMode::Status, now);
    return;
  }

  if (app.connection.authOk) {
    refreshCpuValue();
    setModal("AUTH OK", rgb565(110, 230, 170), now, 1300);
  } else if (app.connection.targetReachable) {
    setModal("AUTH FAILED", rgb565(255, 200, 72), now, 1700);
  } else {
    setModal("TARGET OFFLINE", rgb565(255, 120, 96), now, 1700);
  }

  updateMiniJoyStatusLed();
  setScreenMode(ScreenMode::Status, now);
}

// ------------------------------------------------------------
// REST actions
// ------------------------------------------------------------
void performReset(uint32_t now) {
  clearPendingPowerOff();

  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  const ApiResponse response = sendApiRequest("PUT", "/v1/machine:reset", true);
  if (response.apiOk) {
    setModal("Resetting...", rgb565(110, 230, 170), now, 1500);
  } else {
    const String text = response.errors.isEmpty() ? "RESET FAILED" : response.errors;
    setModal(text, rgb565(255, 120, 96), now, 1900);
  }
}

void performPowerOff(uint32_t now) {
  //clearPendingPowerOff();

  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  const ApiResponse response = sendApiRequest("PUT", "/v1/machine:poweroff", true);
  if (response.apiOk) {
    setModal("PowerOff...", rgb565(110, 230, 170), now, 1500);
  } else {
    const String text = response.errors.isEmpty() ? "POWEROFF FAILED" : response.errors;
    setModal(text, rgb565(255, 170, 84), now, 1900);
  }
}

void requestPowerOff(uint32_t now) {
  // Without a reachable c64u there is nothing to switch off.
  if (!app.connection.targetReachable) {
    app.pendingPowerOff = false;
    setModal("c64u NOT REACHABLE", rgb565(255, 120, 96), now, 2000);
    return;
  }
  if (app.pendingPowerOff && (now - app.pendingPowerOffAtMs <= kPowerOffConfirmMs)) {
    performPowerOff(now);
    return;
  }

  app.pendingPowerOff = true;
  app.pendingPowerOffAtMs = now;
  setModal("POWER OFF? AGAIN!", rgb565(255, 170, 84), now, 1600);
}

void performHardReset(uint32_t now) {
  clearPendingPowerOff();

  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  const ApiResponse response = sendApiRequest("PUT", "/v1/machine:reboot", true);
  if (response.apiOk) {
    setModal("HARD RESET", rgb565(255, 120, 96), now, 1600);
  } else {
    const String text = response.errors.isEmpty() ? "REBOOT FAILED" : response.errors;
    setModal(text, rgb565(255, 120, 96), now, 1900);
  }
}

void performMenuButton(uint32_t now) {
  clearPendingPowerOff();

  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  const ApiResponse response = sendApiRequest("PUT", "/v1/machine:menu_button", true);
  if (response.apiOk) {
    setModal("ULTIMATE MENU", rgb565(120, 220, 255), now, 1200);
  } else {
    const String text = response.errors.isEmpty() ? "MENU FAILED" : response.errors;
    setModal(text, rgb565(255, 120, 96), now, 1900);
  }
}

void setCpuSpeed(int cpuIndex, uint32_t now) {
  clearPendingPowerOff();

  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  String detail;
  if (!resolveCpuPath(&detail)) {
    setModal(detail, rgb565(255, 120, 96), now, 1900);
    return;
  }

  if (app.cpuChoiceCount == 0) {
    refreshCpuChoices();
  }

  const int clampedIndex = std::max(0, std::min(cpuIndex, static_cast<int>(app.cpuChoiceCount) - 1));
  const String displayValue = app.cpuDisplayOptions[clampedIndex];
  const String wireValue = app.cpuWireOptions[clampedIndex];
  const String path = "/v1/configs/" + urlEncode(app.cpuCategory) + "/" + urlEncode(app.cpuItem)
                    + "?value=" + urlEncode(wireValue);

  const ApiResponse response = sendApiRequest("PUT", path, true);
  if (response.apiOk) {
    refreshCpuValue();
    setModal(displayValue, rgb565(110, 230, 170), now, 1400);
  } else {
    const String text = response.errors.isEmpty() ? "CPU SET FAILED" : response.errors;
    setModal(text, rgb565(255, 120, 96), now, 1900);
  }
}

// ---------------------------------------------------------------------------
// Helpers for Kernal, configuration and firmware update (as on Core/Dial)
// ---------------------------------------------------------------------------
const uint16_t kColOk    = rgb565(110, 230, 170);
const uint16_t kColErr   = rgb565(255, 120, 96);
const uint16_t kColWarn  = rgb565(255, 170, 84);
const uint16_t kColInfo  = rgb565(120, 220, 255);
const uint16_t kColLabel = rgb565(156, 190, 228);
const uint16_t kColText  = rgb565(212, 226, 248);

inline void beep(uint16_t = 2000, uint32_t = 40) {}   // the Stick has no speaker

void setScreen(ScreenMode next, uint32_t now) { setScreenMode(next, now); }

bool requireNetwork(uint32_t now) {
  if (netReady()) return true;
  beginWiFi(now);
  setModal("NO WIFI", kColWarn, now, 1600);
  return false;
}

void drawBusyContent() {
  canvas.fillScreen(rgb565(8, 14, 30));
  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(196, 224, 255));
  canvas.drawString(app.busyTitle, canvas.width() / 2, 8);
  canvas.setTextColor(kColText);
  canvas.drawString(app.busyDetail, canvas.width() / 2, 36);
  const int barX = 20, barY = 66, barW = canvas.width() - 40;
  canvas.drawRoundRect(barX, barY, barW, 16, 5, rgb565(74, 108, 148));
  if (app.busyTotal > 0) {
    const int filled = static_cast<int>((static_cast<uint64_t>(barW - 4) * app.busySent) / app.busyTotal);
    canvas.fillRect(barX + 2, barY + 2, std::max(0, filled), 12, kColOk);
    char buf[40];
    snprintf(buf, sizeof(buf), "%u / %u kB", static_cast<unsigned>(app.busySent / 1024),
             static_cast<unsigned>(app.busyTotal / 1024));
    canvas.setTextColor(kColLabel);
    canvas.drawString(buf, canvas.width() / 2, 92);
  } else {
    canvas.setTextColor(kColLabel);
    canvas.drawString("please wait...", canvas.width() / 2, 92);
  }
}

void drawBusyScreen() {
  drawBusyContent();
  canvas.pushSprite(0, 0);
}

void publishProgress(size_t sent, size_t total) {
  app.busySent  = sent;
  app.busyTotal = total;
  drawBusyScreen();
}

// ---------------------------------------------------------------------------
// Switching the Kernal ROM
//
// The c64u keeps the Kernal as the configuration item "Kernal ROM" in the
// category "C64 and Cartridge Settings". The choices ("presets") are the ROM
// files stored on the c64u. Switching takes three steps: set the value, save
// the category to flash (so it also survives switching off) and reboot the
// c64u (machine:reboot) so that the C64 comes up with the new Kernal.
//
// ---------------------------------------------------------------------------
constexpr const char* kKernalCategory = "C64 and Cartridge Settings";
constexpr const char* kKernalItem     = "Kernal ROM";

// Display name: without the .bin or .rom extension
String kernalLabel(const String& file) {
  String s = trimCopy(file);
  const int dot = s.lastIndexOf('.');
  if (dot > 0) {
    String ext = s.substring(dot + 1);
    ext.toLowerCase();
    if (ext == "bin" || ext == "rom") s = s.substring(0, dot);
  }
  s.trim();
  return s.isEmpty() ? trimCopy(file) : s;
}

bool refreshKernalChoices() {
  const ApiResponse response = sendApiRequest(
      "GET", "/v1/configs/" + urlEncode(kKernalCategory) + "/" + urlEncode(kKernalItem), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;
  JsonVariant item = doc[kKernalCategory][kKernalItem];
  if (item.isNull()) return false;

  app.kernalChoiceCount = 0;
  for (JsonVariant v : item["presets"].as<JsonArray>()) {
    if (app.kernalChoiceCount >= kMaxKernalChoices) break;
    const String name = jsonValueToString(v);
    if (trimCopy(name).isEmpty()) continue;   // empty entry = no replacement ROM
    app.kernalOptions[app.kernalChoiceCount++] = name;
  }
  app.currentKernal = jsonValueToString(item["current"]);
  return app.kernalChoiceCount > 0;
}

// Index for a name (e.g. from a card): exact first, then ignoring case,
// finally also without the extension. -1 = not present.
int kernalIndexFromName(const String& raw) {
  const String name = trimCopy(raw);
  const int count = static_cast<int>(app.kernalChoiceCount);
  for (int i = 0; i < count; ++i) if (app.kernalOptions[i] == name) return i;
  for (int i = 0; i < count; ++i) if (app.kernalOptions[i].equalsIgnoreCase(name)) return i;
  for (int i = 0; i < count; ++i) {
    if (kernalLabel(app.kernalOptions[i]).equalsIgnoreCase(kernalLabel(name))) return i;
  }
  return -1;
}

void setKernal(int index, uint32_t now) {
  clearPendingPowerOff();
  if (!requireNetwork(now)) return;
  if (index < 0 || index >= static_cast<int>(app.kernalChoiceCount)) {
    beep(500, 120);
    setModal("KERNAL UNKNOWN", kColErr, now, 2000);
    return;
  }
  const String name = app.kernalOptions[index];
  if (name == app.currentKernal) {
    setModal("KERNAL IS ACTIVE", kColInfo, now, 1600);
    return;
  }

  const String base = "/v1/configs/" + urlEncode(kKernalCategory);
  ApiResponse response = sendApiRequest(
      "PUT", base + "/" + urlEncode(kKernalItem) + "?value=" + urlEncode(name), true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal(response.errors.isEmpty() ? String("KERNAL FAILED") : response.errors, kColErr, now, 2400);
    return;
  }
  app.currentKernal = name;

  response = sendApiRequest("PUT", base + ":save_to_flash", true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal("SAVE FAILED", kColErr, now, 2400);
    return;
  }

  response = sendApiRequest("PUT", "/v1/machine:reboot", true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal("REBOOT FAILED", kColErr, now, 2400);
    return;
  }
  beep(2600, 40);
  setModal(kernalLabel(name), kColOk, now, 2200);
}

// ---------------------------------------------------------------------------
// Saving and loading the configuration
//
// It is saved in the c64u's own format (.cfg, like "Save to file" in the
// c64u menu): one section [category] per category, below it item=value.
// The REST API cannot write files, so file access goes through the c64u's
// FTP service (Network Settings > FTP File Service). Files from the Stick can
// thus be loaded and renamed in the c64u menu, and vice versa.
//
// Network Settings, Ethernet Settings and WiFi settings are always left out
// when saving and loading - otherwise a configuration could change the c64u
// so that the Stick cannot reach it any more.
// Loading is permanent: set the values via POST /v1/configs, save to flash,
// reboot the c64u.
// ---------------------------------------------------------------------------
constexpr const char* kCfgDefaultDir = "/Flash/config";
constexpr size_t      kCfgMaxEntries = 48;
constexpr size_t      kCfgMaxFile    = 32768;
enum class CfgAskKind  : uint8_t { SaveWhere, LoadWhere, Backup };
enum class CfgBrowse   : uint8_t { Save, Load };
enum class CfgEntryKind: uint8_t { Here, Up, Dir, File };
struct CfgEntry {
  String       name;
  CfgEntryKind kind = CfgEntryKind::Dir;
};
CfgEntry   gCfgEntries[kCfgMaxEntries];
size_t     gCfgCount      = 0;
String     gCfgPath       = "/";
CfgBrowse  gCfgMode       = CfgBrowse::Save;
CfgAskKind gCfgAsk        = CfgAskKind::SaveWhere;
int        gCfgAskIndex   = 0;     // 0 = yes, 1 = no
int        gCfgIndex      = 0;
int        gCfgMenuIndex  = 0;
String     gCfgPendingFile;        // full path of the file to be loaded

void publishProgress(size_t sent, size_t total);

bool cfgSkipCategory(const String& cat) {
  return cat.equalsIgnoreCase("Network Settings") || cat.equalsIgnoreCase("Ethernet Settings") ||
         cat.equalsIgnoreCase("WiFi settings");
}

String cfgJoin(const String& dir, const String& name) {
  if (dir.endsWith("/")) return dir + name;
  return dir + "/" + name;
}

String cfgParent(const String& path) {
  const int slash = path.lastIndexOf('/');
  if (slash <= 0) return "/";
  return path.substring(0, slash);
}

String cfgBaseName(const String& path) {
  const int slash = path.lastIndexOf('/');
  return slash >= 0 ? path.substring(slash + 1) : path;
}

// ---- FTP (only the essentials: login, PASV, LIST, RETR, STOR) ----------
// Reads the reply up to its last line ("123 text") and returns the code.
int ftpReply(WiFiClient& c, uint32_t timeoutMs = 8000, String* text = nullptr) {
  String line;
  const uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    while (c.available()) {
      const char ch = static_cast<char>(c.read());
      if (ch == '\n') {
        if (line.length() >= 4 && isdigit(static_cast<unsigned char>(line[0])) &&
            isdigit(static_cast<unsigned char>(line[1])) && isdigit(static_cast<unsigned char>(line[2])) &&
            line[3] == ' ') {
          if (text) *text = line;
          return line.substring(0, 3).toInt();
        }
        line = "";
      } else if (ch != '\r') {
        line += ch;
      }
    }
    if (!c.connected() && !c.available()) return -1;
    delay(2);
  }
  return -1;
}

int ftpCmd(WiFiClient& c, const String& cmd, String* text = nullptr) {
  c.print(cmd + "\r\n");
  return ftpReply(c, 8000, text);
}

bool ftpLogin(WiFiClient& c) {
  if (!c.connect(targetHost().c_str(), 21, 4000)) return false;
  if (ftpReply(c) != 220) return false;
  int code = ftpCmd(c, "USER anonymous");
  if (code == 331) code = ftpCmd(c, "PASS " + (targetPassword().isEmpty() ? String("c64uremote") : targetPassword()));
  if (code != 230) return false;
  return ftpCmd(c, "TYPE I") == 200;
}

// Passive mode: the c64u names address and port for the data connection.
bool ftpPasv(WiFiClient& c, WiFiClient& data) {
  String text;
  if (ftpCmd(c, "PASV", &text) != 227) return false;
  const int open = text.indexOf('(');
  const int close = text.indexOf(')', open + 1);
  if (open < 0 || close < 0) return false;
  int v[6];
  int field = 0;
  String part;
  const String inner = text.substring(open + 1, close) + ",";
  for (size_t i = 0; i < inner.length() && field < 6; ++i) {
    if (inner[i] == ',') { v[field++] = part.toInt(); part = ""; }
    else part += inner[i];
  }
  if (field != 6) return false;
  const uint16_t port = static_cast<uint16_t>(v[4] * 256 + v[5]);
  return data.connect(targetHost().c_str(), port, 4000);
}

// Reads the data connection to its end (at most maxLen characters).
bool ftpReadAll(WiFiClient& data, String* out, size_t maxLen) {
  uint32_t last = millis();
  while (data.connected() || data.available()) {
    while (data.available()) {
      const int ch = data.read();
      if (ch < 0) break;
      if (out->length() >= maxLen) { data.stop(); return false; }
      *out += static_cast<char>(ch);
      last = millis();
    }
    if (millis() - last > 8000) { data.stop(); return false; }
    delay(1);
  }
  data.stop();
  return true;
}

bool ftpRetr(const String& path, String* out) {
  WiFiClient c, data;
  if (!ftpLogin(c)) return false;
  bool ok = ftpPasv(c, data);
  if (ok) {
    const int code = ftpCmd(c, "RETR " + path);
    ok = (code == 150 || code == 125) && ftpReadAll(data, out, kCfgMaxFile) && ftpReply(c) == 226;
  }
  data.stop();
  ftpCmd(c, "QUIT");
  c.stop();
  return ok;
}

bool ftpStor(const String& path, const String& content) {
  WiFiClient c, data;
  if (!ftpLogin(c)) return false;
  bool ok = ftpPasv(c, data);
  if (ok) {
    const int code = ftpCmd(c, "STOR " + path);
    ok = (code == 150 || code == 125);
    if (ok) {
      size_t sent = 0;
      while (sent < content.length()) {
        const size_t n = data.write(reinterpret_cast<const uint8_t*>(content.c_str()) + sent,
                                    std::min<size_t>(1024, content.length() - sent));
        if (n == 0) { ok = false; break; }
        sent += n;
      }
      data.stop();
      ok = (ftpReply(c) == 226) && ok;
    }
  }
  data.stop();
  ftpCmd(c, "QUIT");
  c.stop();
  return ok;
}

// Read a directory. Result: subdirectories and .cfg files.
bool ftpList(const String& dir, bool withFiles, bool withHere) {
  gCfgCount = 0;
  if (withHere && dir != "/") gCfgEntries[gCfgCount++] = {"[ save here ]", CfgEntryKind::Here};
  if (dir != "/")             gCfgEntries[gCfgCount++] = {".. back", CfgEntryKind::Up};

  WiFiClient c, data;
  if (!ftpLogin(c)) return false;
  String listing;
  bool ok = ftpPasv(c, data);
  if (ok) {
    const int code = ftpCmd(c, "LIST " + dir);
    ok = (code == 150 || code == 125) && ftpReadAll(data, &listing, 16384) && ftpReply(c) == 226;
  }
  data.stop();
  ftpCmd(c, "QUIT");
  c.stop();
  if (!ok) return false;

  // Lines like "drw-rw-rw-   1 user  ftp   0 Jan 01  1980 Name with spaces"
  CfgEntry files[kCfgMaxEntries];
  size_t   fileCount = 0;
  int start = 0;
  while (start < static_cast<int>(listing.length())) {
    int end = listing.indexOf('\n', start);
    if (end < 0) end = listing.length();
    String line = listing.substring(start, end);
    start = end + 1;
    line.replace("\r", "");
    if (line.length() < 10) continue;
    const bool isDir = line[0] == 'd';
    int pos = 0;
    for (int field = 0; field < 8 && pos >= 0; ++field) {
      while (pos < static_cast<int>(line.length()) && line[pos] != ' ') ++pos;
      while (pos < static_cast<int>(line.length()) && line[pos] == ' ') ++pos;
    }
    if (pos <= 0 || pos >= static_cast<int>(line.length())) continue;
    const String name = line.substring(pos);
    if (name == "." || name == "..") continue;
    if (isDir) {
      if (gCfgCount < kCfgMaxEntries) gCfgEntries[gCfgCount++] = {name, CfgEntryKind::Dir};
    } else if (withFiles && name.length() > 4 && name.substring(name.length() - 4).equalsIgnoreCase(".cfg")) {
      if (fileCount < kCfgMaxEntries) files[fileCount++] = {name, CfgEntryKind::File};
    }
  }
  for (size_t i = 0; i < fileCount && gCfgCount < kCfgMaxEntries; ++i) gCfgEntries[gCfgCount++] = files[i];
  return true;
}

// Time via NTP (home network only). Empty if there is no valid time.
String cfgTimeStamp() {
  struct tm t;
  if (!getLocalTime(&t, 0) || t.tm_year < 124) {
    if (gDirectMode) return "";
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
    if (!getLocalTime(&t, 4000) || t.tm_year < 124) return "";
  }
  char buf[16];
  snprintf(buf, sizeof(buf), "%02d%02d%02d-%02d%02d", t.tm_year % 100, t.tm_mon + 1, t.tm_mday,
           t.tm_hour, t.tm_min);
  return String(buf);
}

// Only characters every file system copes with.
String cfgSafeName(const String& in) {
  String out;
  for (size_t i = 0; i < in.length(); ++i) {
    const char ch = in[i];
    if (isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' || ch == '#' || ch == '+') out += ch;
    else if (ch == ' ' || ch == '.') out += '_';
  }
  return out;
}

// Name for a new file: <Kernal>_<YYMMDD-hhmm>.cfg, at most 31 characters.
// If the Kernal name is too long, the date only. Without time (no NTP) "config".
String cfgNewName(const String& prefix, const String& stamp) {
  String base;
  if (stamp.isEmpty())                        base = prefix.isEmpty() ? String("config") : prefix.substring(0, 27);
  else if (prefix.isEmpty() || prefix.length() + 1 + stamp.length() > 27) base = stamp;
  else                                        base = prefix + "_" + stamp;
  return base;
}

// Appends -2, -3 ... if the name already exists in the directory.
String cfgUniqueName(const String& base) {
  for (int n = 1; n < 100; ++n) {
    const String name = (n == 1 ? base : base + "-" + String(n)) + ".cfg";
    bool taken = false;
    for (size_t i = 0; i < gCfgCount; ++i) {
      if (gCfgEntries[i].kind == CfgEntryKind::File && gCfgEntries[i].name.equalsIgnoreCase(name)) taken = true;
    }
    if (!taken) return name;
  }
  return base + ".cfg";
}

// Read the current configuration and store it as .cfg in dir. Empty = all good.
String cfgSaveTo(const String& dir, const String& prefix, String* savedName) {
  const ApiResponse list = sendApiRequest("GET", "/v1/configs", true);
  if (!list.jsonOk) return "categories missing";
  DynamicJsonDocument catDoc(4096);
  if (deserializeJson(catDoc, list.body) != DeserializationError::Ok) return "categories missing";
  JsonArray cats = catDoc["categories"].as<JsonArray>();
  const size_t total = cats.size();
  if (total == 0) return "categories missing";

  String text;
  text.reserve(8192);
  size_t index = 0;
  for (JsonVariant v : cats) {
    const String cat = v.as<const char*>();
    ++index;
    publishProgress(index, total + 1);
    if (cfgSkipCategory(cat)) continue;
    const ApiResponse r = sendApiRequest("GET", "/v1/configs/" + urlEncode(cat), true);
    if (!r.jsonOk) continue;
    DynamicJsonDocument doc(8192);
    if (deserializeJson(doc, r.body) != DeserializationError::Ok) continue;
    JsonObject items = doc[cat].as<JsonObject>();
    if (items.isNull()) continue;
    text += "[" + cat + "]\n";
    for (JsonPair kv : items) text += String(kv.key().c_str()) + "=" + jsonValueToString(kv.value()) + "\n";
    text += "\n";
  }
  if (text.isEmpty()) return "categories missing";

  app.busyDetail = "to the c64u ...";
  publishProgress(total, total + 1);
  if (!ftpList(dir, true, false)) return "FTP: no connection";
  const String name = cfgUniqueName(cfgNewName(cfgSafeName(prefix), cfgTimeStamp()));
  if (!ftpStor(cfgJoin(dir, name), text)) return "file not writable";
  if (savedName) *savedName = name;
  return "";
}

// POST with JSON content (for /v1/configs). Returns the HTTP code.
int cfgPostJson(const String& path, const String& payload, String* body) {
  return rawHttpRequest("POST", path, true, body, kRawMaxBody, &payload);
}

void cfgJsonAppend(String& out, const String& s) {
  out += '"';
  for (size_t i = 0; i < s.length(); ++i) {
    const char ch = s[i];
    if (ch == '"' || ch == '\\') { out += '\\'; out += ch; }
    else if (static_cast<uint8_t>(ch) >= 0x20) out += ch;
  }
  out += '"';
}

// Load a .cfg from the c64u: set, save to flash, reboot. Empty = all good.
String cfgLoadFile(const String& path) {
  String text;
  if (!ftpRetr(path, &text)) return "file not readable";

  // .cfg -> {"category":{"item":"value",...},...}. The value stays
  // unchanged (" 0 dB" has a leading space).
  String json = "{";
  bool   inCat = false, skip = false, firstCat = true, firstItem = true;
  int    items = 0;
  int    start = 0;
  while (start < static_cast<int>(text.length())) {
    int end = text.indexOf('\n', start);
    if (end < 0) end = text.length();
    String line = text.substring(start, end);
    start = end + 1;
    line.replace("\r", "");
    if (line.isEmpty()) continue;
    if (line[0] == '[' && line.endsWith("]")) {
      if (inCat) json += "}";
      const String cat = line.substring(1, line.length() - 1);
      skip  = cfgSkipCategory(cat);
      inCat = !skip;
      if (inCat) {
        if (!firstCat) json += ",";
        cfgJsonAppend(json, cat);
        json += ":{";
        firstCat  = false;
        firstItem = true;
      }
      continue;
    }
    if (!inCat) continue;
    const int eq = line.indexOf('=');
    if (eq <= 0) continue;
    if (!firstItem) json += ",";
    cfgJsonAppend(json, line.substring(0, eq));
    json += ":";
    cfgJsonAppend(json, line.substring(eq + 1));
    firstItem = false;
    ++items;
  }
  if (inCat) json += "}";
  json += "}";
  if (items == 0) return "file empty";

  app.busyDetail = "sending ...";
  publishProgress(1, 3);
  String body;
  const int code = cfgPostJson("/v1/configs", json, &body);
  // 400 = single items rejected (e.g. display-only values), the rest applies.
  if (code != 200 && code != 400) return "sending failed";

  app.busyDetail = "saving to flash ...";
  publishProgress(2, 3);
  if (!sendApiRequest("PUT", "/v1/configs:save_to_flash", true).apiOk) return "saving failed";

  app.busyDetail = "rebooting ...";
  publishProgress(3, 3);
  if (!sendApiRequest("PUT", "/v1/machine:reboot", true).apiOk) return "reboot failed";
  app.currentKernal = "";          // may have changed
  return "";
}

void cfgBeginBusy(const String& title, const String& detail) {
  app.returnScreen = app.screen;
  app.screen       = ScreenMode::Busy;
  app.busyTitle    = title;
  app.busyDetail   = detail;
  app.busySent     = 0;
  app.busyTotal    = 0;
  drawBusyScreen();
}

void cfgSaveNow(const String& dir, uint32_t now) {
  if (!requireNetwork(now)) return;
  refreshKernalChoices();
  cfgBeginBusy("Save config", "reading ...");
  String name;
  const String err = cfgSaveTo(dir, kernalLabel(app.currentKernal), &name);
  app.screen = ScreenMode::ConfigMenu;
  if (err.isEmpty()) { beep(2600, 40); setModal(String("SAVED: ") + name, kColOk, millis(), 2600); }
  else               { beep(500, 160); setModal(err, kColErr, millis(), 2600); }
}

void cfgLoadNow(const String& path, bool backup, uint32_t now) {
  if (!requireNetwork(now)) return;
  const ScreenMode back = (app.screen == ScreenMode::Busy) ? app.returnScreen : app.screen;
  cfgBeginBusy("Load config", cfgBaseName(path));
  if (backup) {
    String name;
    const String err = cfgSaveTo(cfgParent(path), "current", &name);
    if (!err.isEmpty()) {
      app.screen = back;
      beep(500, 160);
      setModal(String("Backup: ") + err, kColErr, millis(), 2600);
      return;
    }
    app.busyDetail = cfgBaseName(path);
  }
  const String err = cfgLoadFile(path);
  app.screen = (back == ScreenMode::CfgAsk || back == ScreenMode::CfgBrowse) ? ScreenMode::ConfigMenu : back;
  if (err.isEmpty()) { beep(2600, 40); setModal(String("LOADED: ") + cfgBaseName(path), kColOk, millis(), 2600); }
  else               { beep(500, 160); setModal(err, kColErr, millis(), 2600); }
}

void cfgOpenAsk(CfgAskKind kind, uint32_t now) {
  gCfgAsk      = kind;
  gCfgAskIndex = (kind == CfgAskKind::Backup) ? 1 : 0;   // backup: default no, otherwise yes
  setScreen(ScreenMode::CfgAsk, now);
}

void cfgOpenBrowse(CfgBrowse mode, const String& dir, uint32_t now) {
  if (!requireNetwork(now)) return;
  gCfgMode  = mode;
  gCfgPath  = dir;
  gCfgIndex = 0;
  if (!ftpList(dir, mode == CfgBrowse::Load, mode == CfgBrowse::Save)) {
    beep(500, 160);
    setModal("FTP: listing failed", kColErr, now, 2400);
    return;
  }
  setScreen(ScreenMode::CfgBrowse, now);
}

// For the card list: remember the .cfg files from /Flash/config.
void cfgRefreshCardFiles() {
  gCfgCardCount = 0;
  if (!ftpList(kCfgDefaultDir, true, false)) return;
  for (size_t i = 0; i < gCfgCount && gCfgCardCount < 24; ++i) {
    if (gCfgEntries[i].kind == CfgEntryKind::File) gCfgCardFiles[gCfgCardCount++] = gCfgEntries[i].name;
  }
}

void cfgMenuSelect(uint32_t now) {
  beep(2000, 20);
  if (gCfgMenuIndex == 0) cfgOpenAsk(CfgAskKind::SaveWhere, now);
  else                    cfgOpenAsk(CfgAskKind::LoadWhere, now);
}

void cfgAskSelect(uint32_t now) {
  const bool yes = (gCfgAskIndex == 0);
  switch (gCfgAsk) {
    case CfgAskKind::SaveWhere:
      if (yes) cfgSaveNow(kCfgDefaultDir, now);
      else     cfgOpenBrowse(CfgBrowse::Save, "/", now);
      break;
    case CfgAskKind::LoadWhere:
      cfgOpenBrowse(CfgBrowse::Load, yes ? String(kCfgDefaultDir) : String("/"), now);
      break;
    case CfgAskKind::Backup:
      cfgLoadNow(gCfgPendingFile, yes, now);
      break;
  }
}

void cfgBrowseSelect(uint32_t now) {
  if (gCfgCount == 0) return;
  const CfgEntry e = gCfgEntries[std::max(0, std::min(gCfgIndex, static_cast<int>(gCfgCount) - 1))];
  switch (e.kind) {
    case CfgEntryKind::Here: cfgSaveNow(gCfgPath, now); break;
    case CfgEntryKind::Up:   cfgOpenBrowse(gCfgMode, cfgParent(gCfgPath), now); break;
    case CfgEntryKind::Dir:  cfgOpenBrowse(gCfgMode, cfgJoin(gCfgPath, e.name), now); break;
    case CfgEntryKind::File:
      gCfgPendingFile = cfgJoin(gCfgPath, e.name);
      cfgOpenAsk(CfgAskKind::Backup, now);
      break;
  }
}

// Looks for the item with "Joystick" in its name inside a category.
bool inspectJoyCategory(const String& category, String* itemOut, String* valueOut) {
  const ApiResponse response = sendApiRequest("GET", "/v1/configs/" + urlEncode(category), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(6144);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;

  JsonVariant categoryObject = doc[category];
  if (categoryObject.isNull()) {
    for (JsonPair kv : doc.as<JsonObject>()) {
      if (String(kv.key().c_str()) != "errors" && kv.value().is<JsonObject>()) {
        categoryObject = kv.value();
        break;
      }
    }
  }
  if (categoryObject.isNull() || !categoryObject.is<JsonObject>()) return false;

  for (JsonPair kv : categoryObject.as<JsonObject>()) {
    const String key = kv.key().c_str();
    if (key.indexOf("Joystick") >= 0) {
      *itemOut  = key;
      *valueOut = jsonValueToString(kv.value());
      return true;
    }
  }
  return false;
}

// Fetches the list of values and the current state of the item found.
bool refreshJoyChoices() {
  if (app.joyCategory.isEmpty() || app.joyItem.isEmpty()) return false;

  const ApiResponse response = sendApiRequest(
      "GET", "/v1/configs/" + urlEncode(app.joyCategory) + "/" + urlEncode(app.joyItem), true);
  if (!response.apiOk) return false;

  DynamicJsonDocument doc(2048);
  if (deserializeJson(doc, response.body) != DeserializationError::Ok) return false;

  JsonVariant itemObject = doc[app.joyCategory][app.joyItem];
  if (itemObject.isNull()) return false;

  app.joyChoiceCount = 0;
  JsonArray values = itemObject["values"].as<JsonArray>();
  for (JsonVariant value : values) {
    if (app.joyChoiceCount >= kMaxJoyChoices) break;
    app.joyOptions[app.joyChoiceCount] = trimCopy(jsonValueToString(value));
    app.joyChoiceCount += 1;
  }
  if (app.joyChoiceCount == 0) return false;

  app.joyValue = trimCopy(jsonValueToString(itemObject["current"]));
  return true;
}

// Finds category and item name once and remembers them.
bool resolveJoyPath(String* detailOut = nullptr) {
  if (app.joyPathKnown) {
    if (app.joyChoiceCount == 0) refreshJoyChoices();
    return true;
  }

  String item, value;
  if (inspectJoyCategory("U64 Specific Settings", &item, &value)) {
    app.joyCategory  = "U64 Specific Settings";
    app.joyItem      = item;
    app.joyValue     = trimCopy(value);
    app.joyPathKnown = true;
    refreshJoyChoices();
    return true;
  }

  const ApiResponse listResponse = sendApiRequest("GET", "/v1/configs", true);
  if (!listResponse.apiOk) {
    if (detailOut) *detailOut = listResponse.errors.isEmpty() ? "Config list failed" : listResponse.errors;
    return false;
  }

  DynamicJsonDocument doc(4096);
  if (deserializeJson(doc, listResponse.body) != DeserializationError::Ok) {
    if (detailOut) *detailOut = "Config list parse failed";
    return false;
  }

  JsonArray categories = doc["categories"].as<JsonArray>();
  for (JsonVariant valueVariant : categories) {
    const String category = valueVariant.as<const char*>();
    if (inspectJoyCategory(category, &item, &value)) {
      app.joyCategory  = category;
      app.joyItem      = item;
      app.joyValue     = trimCopy(value);
      app.joyPathKnown = true;
      refreshJoyChoices();
      return true;
    }
  }
  if (detailOut) *detailOut = "Joystick item not found";
  return false;
}

// Sets the port mapping to a fixed value.
void applyJoystickValue(const String& wanted, uint32_t now) {
  clearPendingPowerOff();

  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  String detail;
  if (!resolveJoyPath(&detail)) {
    setModal(detail, rgb565(255, 120, 96), now, 1900);
    return;
  }

  const String target = joyValueFromToken(wanted);
  const String path = "/v1/configs/" + urlEncode(app.joyCategory) + "/" + urlEncode(app.joyItem)
                    + "?value=" + urlEncode(target);

  const ApiResponse response = sendApiRequest("PUT", path, true);
  if (response.apiOk) {
    app.joyValue = target;
    setModal("JOY " + joyLabelFromToken(target), rgb565(110, 230, 170), now, 1400);
  } else {
    const String text = response.errors.isEmpty() ? "JOY SET FAILED" : response.errors;
    setModal(text, rgb565(255, 120, 96), now, 1900);
  }
  app.home.frameDirty = true;
}

// Toggles between "Normal" and "Swapped". If the c64u sits on one of the WASD
// modes, it goes back to "Normal".
void toggleJoystickSwap(uint32_t now) {
  clearPendingPowerOff();
  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  String detail;
  if (!resolveJoyPath(&detail)) {
    setModal(detail, rgb565(255, 120, 96), now, 1900);
    return;
  }
  refreshJoyChoices();

  applyJoystickValue(joyTokenFromValue(app.joyValue) == "NORMAL" ? "SWAPPED" : "NORMAL", now);
}

// Steps through every value the c64u offers, used by the setup list.
void cycleJoystickValue(uint32_t now) {
  clearPendingPowerOff();
  if (!netReady()) {
    beginWiFi(now);
    setModal("NO WIFI", rgb565(255, 170, 84), now);
    return;
  }

  String detail;
  if (!resolveJoyPath(&detail)) {
    setModal(detail, rgb565(255, 120, 96), now, 1900);
    return;
  }
  refreshJoyChoices();
  if (app.joyChoiceCount == 0) {
    setModal("JOY?", rgb565(255, 120, 96), now, 1900);
    return;
  }

  size_t index = 0;
  for (size_t i = 0; i < app.joyChoiceCount; ++i) {
    if (joyTokenFromValue(app.joyOptions[i]) == joyTokenFromValue(app.joyValue)) { index = i; break; }
  }
  index = (index + 1) % app.joyChoiceCount;
  applyJoystickValue(app.joyOptions[index], now);
}


// ============================================================================
//  Evaluate and execute cards
// ============================================================================
bool render(uint32_t now);

// Runs a card command. The UID is needed so that a PowerOff
// can only be confirmed by the same card.
void runCardCommand(const CardCommand& cmd, const String& uid, uint32_t now) {
  app.rfidHint = cardCommandLabel(cmd);
  app.home.frameDirty = true;

  switch (cmd.cmd) {
    case CardCmd::Reset:
      performReset(now);
      return;

    case CardCmd::Reboot:
      performHardReset(now);
      return;

    case CardCmd::UltiMenu:
      performMenuButton(now);
      return;

    case CardCmd::DeviceOff:
      // A card still lying on the reader at power-up would switch the device
      // off again right away - so ignore it during the first seconds.
      if (millis() < kDeviceOffBootGuardMs) {
        setModal("REMOVE CARD", rgb565(255, 170, 84), now, 1500);
        return;
      }
      rfidRelease();
      shutdownDevice();
      return;

    case CardCmd::PowerOff: {
      const uint8_t sec = cardPowerOffSeconds(cmd);

      // Tapping the same card again within the window confirms.
      if (app.cardPowerOffPending && uid == app.cardPowerOffUid &&
          static_cast<int32_t>(now - app.cardPowerOffUntilMs) < 0) {
        app.cardPowerOffPending = false;
        performPowerOff(now);
        return;
      }

      if (sec == 0) {                       // "CMD:POWEROFF=0" - no confirmation
        performPowerOff(now);
        return;
      }

      app.cardPowerOffPending = true;
      app.cardPowerOffUid     = uid;
      app.cardPowerOffUntilMs = now + sec * 1000u;
      app.rfidHint            = "present the card again";
      setModal("POWER OFF? AGAIN!", rgb565(255, 190, 84), now, sec * 1000u);
      return;
    }

    case CardCmd::JoySwap:
      if (cmd.hasArg && !cmd.arg.isEmpty()) applyJoystickValue(cmd.arg, now);
      else                                  toggleJoystickSwap(now);
      return;

    case CardCmd::Kernal: {
      // Fetch the list fresh - the Kernal may have been changed on the c64u too.
      if (!requireNetwork(now)) return;
      if (!refreshKernalChoices()) {
        setModal("NO KERNAL LIST", kColErr, now, 2000);
        return;
      }
      const int index = kernalIndexFromName(cmd.arg);
      if (index < 0) {
        setModal("KERNAL MISSING: " + kernalLabel(cmd.arg), kColErr, now, 2600);
        return;
      }
      setKernal(index, now);
      return;
    }

    case CardCmd::Config: {
      // Without a path the file is in /Flash/config, without extension .cfg is meant.
      String path = cmd.arg;
      if (path.indexOf('.') < 0) path += ".cfg";
      if (!path.startsWith("/")) path = cfgJoin(kCfgDefaultDir, path);
      cfgLoadNow(path, false, now);
      return;
    }

    case CardCmd::Direct: {
      // Cards read repeatedly (card left lying) must not upset anything:
      // "on with network X" and "off" therefore do nothing if the state
      // is already right. Only the card without an argument toggles.
      String a = cmd.arg;
      a.trim();
      String upper = a;
      upper.toUpperCase();
      const bool wantOff = cmd.hasArg && upper == "OFF";
      const bool toggle  = !cmd.hasArg || a.isEmpty();
      if (!toggle && !wantOff && !directNetValid(a)) {
        setModal("CARD INVALID", rgb565(255, 120, 96), now, 2000);
        return;
      }
      if (wantOff || (toggle && gDirectMode)) {
        if (!gDirectMode) { setModal("DIRECT MODE IS OFF", rgb565(120, 220, 255), now, 1600); return; }
        setDirectMode(false, now);
        setModal("DIRECT MODE OFF", rgb565(255, 190, 84), now, 1800);
        return;
      }
      if (!toggle) {
        if (gDirectMode && gDirectNet == a) {
          setModal("DIRECT MODE RUNNING", rgb565(110, 230, 170), now, 1600);
          return;
        }
        setDirectNet(a, now);           // restarts a running AP right away
      }
      if (app.portalActive) stopPortal(now);
      setDirectMode(true, now);
      setModal("DIRECT " + gDirectNet + ".x", rgb565(110, 230, 170), now, 2000);
      return;
    }

    case CardCmd::CpuSpeed: {
      if (!app.cpuPathKnown) refreshCpuValue();
      const int index = cpuIndexFromValue(cmd.arg);
      setCpuSpeed(index, now);
      return;
    }

    default:
      setModal("UNKNOWN COMMAND", rgb565(255, 120, 96), now, 2000);
      return;
  }
}

// Takes WiFi credentials from a card and brings up the connection.
void applyWifiCard(const String& ssid, const String& pass, uint32_t now) {
  if (!wifiAddProfile(ssid, pass)) {
    app.rfidHint = "SSID or password too long";
    setModal("CARD INVALID", rgb565(255, 120, 96), now, 2200);
    return;
  }

  app.rfidHint = ssid;
  app.home.frameDirty = true;
  setModal("CONNECTING...", rgb565(120, 220, 255), now, kWifiCardConnectMs + 1500);
  render(now);

  // wifiAddProfile sorts the network to the front; from there only
  // this one network is tried instead of walking the whole list.
  const int index = wifiProfileIndex(ssid);
  gWifiTry = index >= 0 ? static_cast<size_t>(index) : 0;
  app.lastWiFiAttemptMs = 0;

  setDirectMode(false, now, false);        // WiFi card: direct mode ends
  if (app.portalActive) stopPortal(now);   // stops the AP and connects on its own
  else                  beginWiFi(now);

  // Wait briefly for the result so the feedback is worth something. Longer
  // than kWifiCardConnectMs we do not wait - the rest runs through the
  // regular retries in serviceWiFi.
  const uint32_t deadline = millis() + kWifiCardConnectMs;
  while (millis() < deadline && WiFi.status() != WL_CONNECTED) delay(100);

  const bool connected = WiFi.status() == WL_CONNECTED;
  app.modalText = "";
  app.rfidHint  = connected ? (ssid + "  " + WiFi.localIP().toString())
                            : (ssid + " not reachable");
  app.home.frameDirty = true;
  setModal(connected ? "WIFI ACTIVE" : "NETWORK NOT THERE",
           connected ? rgb565(110, 230, 170) : rgb565(255, 190, 84), millis(), 2400);
  refreshConnectionStatus(millis(), true);
  updateMiniJoyStatusLed();
}

// Handles a selected card according to the current screen.
void processCard(uint32_t now) {
  const CardKind kind = cardKind();
  if (kind == CardKind::None) {
    rfidRelease();
    app.rfidHint = "card type not supported";
    app.home.frameDirty = true;
    return;
  }

  const String uid = cardUidString();

  // ---- Write --------------------------------------------------------------
  if (app.screen == ScreenMode::NfcWrite) {
    String error;
    const bool ok = writeCardText(kind, app.pendingCardText, &error);
    rfidRelease();
    app.rfidHint = ok ? (String(cardKindLabel(kind)) + "  " + uid) : error;
    app.home.frameDirty = true;
    setModal(ok ? "CARD OK" : "WRITE ERROR",
             ok ? rgb565(110, 230, 170) : rgb565(255, 120, 96), now, ok ? 1800 : 2200);
    return;
  }

  // ---- Read ---------------------------------------------------------------
  const CardContent content = readCardContent(kind);
  rfidRelease();

  if (!content.ok) {
    app.rfidHint = content.error;
    app.home.frameDirty = true;
    setModal("CARD EMPTY?", rgb565(255, 190, 84), now, 2000);
    return;
  }

  const String text = sanitizeCardText(content.text);

  // ---- WiFi card on the setup page ----------------------------------------
  if (app.screen == ScreenMode::WifiCard) {
    String ssid;
    String pass;
    if (!parseWifiText(text, &ssid, &pass) || ssid.isEmpty()) {
      app.rfidHint = "that is not a WiFi card";
      app.home.frameDirty = true;
      setModal("WRONG CARD", rgb565(255, 120, 96), now, 2200);
      return;
    }
    applyWifiCard(ssid, pass, now);
    setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }

  // ---- WiFi card outside setup --------------------------------------------
  //
  // Just tap the card: the network is adopted and connected right away.
  if (textLooksLikeWifi(text)) {
    String ssid;
    String pass;
    if (!parseWifiText(text, &ssid, &pass) || ssid.isEmpty()) {
      app.rfidHint = "WiFi card without SSID";
      app.home.frameDirty = true;
      setModal("NO NETWORK", rgb565(255, 120, 96), now, 2200);
      return;
    }

    // Card with our own direct network: this device is the
    // access point, there is nothing to connect to.
    if (gDirectMode && ssid == gDirectSsid) {
      app.rfidHint = ssid;
      app.home.frameDirty = true;
      setModal("DIRECT MODE RUNNING", rgb565(110, 230, 170), now, 1800);
      return;
    }

    // If the connection is already up there is nothing to do. That also covers the
    // case where the card stays on the reader.
    if (WiFi.status() == WL_CONNECTED && staSsid() == ssid) {
      app.rfidHint = ssid;
      app.home.frameDirty = true;
      setModal("ALREADY CONNECTED", rgb565(110, 230, 170), now, 1800);
      return;
    }

    applyWifiCard(ssid, pass, now);
    return;
  }

  // ---- Command card -------------------------------------------------------
  CardCommand command;
  if (parseCardCommand(text, &command)) {
    runCardCommand(command, uid, now);
    return;
  }

  // ---- Everything else: path card -----------------------------------------
  // The Stick would need a microSD with the program files for that. The
  // The card stays valid, it just belongs on an M5Dial or Core.
  Serial.printf("card read (%s): '%s'\n",
                content.isNdef ? "NDEF-Text" : "legacy format", text.c_str());
  app.rfidHint = "program card - no SD card here";
  app.home.frameDirty = true;
  setModal("NEEDS SD CARD", rgb565(255, 190, 84), now, 2400);
}

// These screens normally wait for a card.
bool onRfidScreen() {
  return app.screen == ScreenMode::NfcRead ||
         app.screen == ScreenMode::NfcWrite ||
         app.screen == ScreenMode::WifiCard;
}

void serviceRfid(uint32_t now) {
  if (!app.rfidReady) return;

  // Drop an expired PowerOff prompt of a card
  if (app.cardPowerOffPending &&
      static_cast<int32_t>(now - app.cardPowerOffUntilMs) >= 0) {
    app.cardPowerOffPending = false;
  }

  const bool onCardScreen = onRfidScreen();

  if (onCardScreen) {
    if (now - app.lastRfidPollMs < kRfidPollMs) return;
  } else {
    // Background polling only on the home screen
    if (app.settings.autoNfc == AutoNfcMode::Off) return;
    if (app.screen != ScreenMode::Home) return;
    if (now - app.lastRfidPollMs < autoNfcIntervalMs(app.settings.autoNfc)) return;
  }
  app.lastRfidPollMs = now;

  // On the card screens with the full time window, in the background with the
  // short probe - otherwise the main loop stalls 25 ms on every pass.
  if (!(onCardScreen ? cardPresent() : cardPresentQuick())) return;

  // Otherwise a card left on the reader would be executed again
  // every second. The prompt of a PowerOff command may in turn
  // be confirmed at any time by tapping the card again.
  const String uid = cardUidString();
  if (!app.cardPowerOffPending && uid == app.lastCardUid &&
      now - app.lastCardMs < kRfidRepeatMs) {
    rfidRelease();
    return;
  }
  app.lastCardUid = uid;
  app.lastCardMs  = now;

  if (!onCardScreen) app.rfidHint = "card detected";
  processCard(now);
  rfidHoldCard();
}

// ---------------------------------------------------------------------------
// Reader detection
// ---------------------------------------------------------------------------
bool i2cDevicePresent(TwoWire& bus, uint8_t address) {
  bus.beginTransmission(address);
  return bus.endTransmission() == 0;
}

bool initRfid() {
  // If nothing answers at 0x28, no reader is on the Grove port.
  if (!i2cDevicePresent(Wire1, kRfidAddr)) return false;

  rfid.PCD_Init();
  delay(20);

  // For information only - the WS1850S does not always report the same
  // value as a real MFRC522, so no decision depends on it.
  const uint8_t version = rfid.PCD_ReadRegister(MFRC522_I2C::VersionReg);
  Serial.printf("RFID2 (I2C 0x%02X) VersionReg = 0x%02X\n", kRfidAddr, version);

  // Remember the timeout set by PCD_Init(), so that the fast probe
  // can restore it exactly afterwards.
  const uint16_t reload =
      static_cast<uint16_t>(rfid.PCD_ReadRegister(MFRC522_I2C::TReloadRegH) << 8) |
      rfid.PCD_ReadRegister(MFRC522_I2C::TReloadRegL);
  if (reload > kRfidProbeReload) gRfidTimerReload = reload;
  rfidFieldOff();   // field only when needed (see rfidFieldOn)
  return true;
}

// ------------------------------------------------------------
// Read MiniJoyC over I2C
// ------------------------------------------------------------
// ------------------------------------------------------------
// MiniJoyC: start the bus and set the RGB LED
//
// The joystick is read directly over Wire further below anyway. For
// these two small steps no separate library is needed -
// that saves a dependency and the ambiguity warnings from
// its source (requestFrom(uint8_t, int)).
// ------------------------------------------------------------
bool miniJoyBegin() {
  Wire.begin(kI2cSdaPin, kI2cSclPin, 100000UL);
  delay(10);
  Wire.beginTransmission(kMiniJoyAddr);
  return Wire.endTransmission() == 0;
}

// Color in 0xRRGGBB format. After the register the chip expects
// three bytes in the order red, green, blue.
void miniJoySetLedColor(uint32_t rgb888color) {
  Wire.beginTransmission(kMiniJoyAddr);
  Wire.write(kRegJoyRgbLed);
  Wire.write(static_cast<uint8_t>((rgb888color >> 16) & 0xFF));
  Wire.write(static_cast<uint8_t>((rgb888color >> 8) & 0xFF));
  Wire.write(static_cast<uint8_t>(rgb888color & 0xFF));
  Wire.endTransmission();
}

bool joyReadRegister(uint8_t reg, uint8_t* outValue) {
  Wire.beginTransmission(kMiniJoyAddr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;

  if (Wire.requestFrom(static_cast<int>(kMiniJoyAddr), 1) != 1) return false;
  *outValue = Wire.read();
  return true;
}

bool joyReadI8(uint8_t reg, int8_t* outValue) {
  uint8_t raw = 0;
  if (!joyReadRegister(reg, &raw)) return false;
  *outValue = static_cast<int8_t>(raw);
  return true;
}

bool joyReadButton(bool* outPressed) {
  uint8_t raw = 0;
  if (!joyReadRegister(kRegJoyButton, &raw)) return false;

  if (kJoyButtonActiveLow) {
    *outPressed = (raw == 0);
  } else {
    *outPressed = (raw != 0);
  }
  return true;
}

// ------------------------------------------------------------
// MiniJoyC RGB LED
// ------------------------------------------------------------
// The status LED is driven through the official MiniJoyC library.
// This exact method already worked in the separate test program
// and is therefore the most reliable variant here.
void updateMiniJoyStatusLed() {
  if (!miniJoyReady) return;

  if (!app.settings.joyLedEnabled) {
    miniJoySetLedColor(0x000000);
    return;
  }

  const uint8_t level = app.settings.joyLedBrightness;
  auto scale = [level](uint8_t channel) -> uint8_t {
    return static_cast<uint8_t>((static_cast<uint16_t>(channel) * level) / 255u);
  };

  uint8_t red = 0;
  uint8_t green = 0;
  uint8_t blue = 0;

  // Fine-grained LED status logic:
  // Red             = no WiFi
  // Blue            = target not reachable
  // Blue blinking   = target reachable, but auth failed
  // Green           = WiFi + target reachable + auth OK
  //
  // The blinking deliberately goes through the LED output only and changes no
  // other status data. The display stays calm while the LED
  // still shows the error state clearly.
  if (!netReady()) {
    red = 255;
  } else if (app.connection.targetReachable && app.connection.authOk) {
    green = 255;
  } else if (!app.connection.targetReachable) {
    blue = 255;
  } else {
    const bool blinkOn = ((millis() / 350u) % 2u) == 0u;
    blue = blinkOn ? 255 : 0;
  }

  const uint32_t color =
      (static_cast<uint32_t>(scale(red)) << 16) |
      (static_cast<uint32_t>(scale(green)) << 8) |
      static_cast<uint32_t>(scale(blue));
  miniJoySetLedColor(color);
}

// Direction mapping for your installation
JoyDir joyDirectionFromXY(int8_t x, int8_t y) {
  const int threshold = joyThresholdValue(app.settings.joyThreshold);
  if (y >= threshold)  return JoyDir::Right;
  if (y <= -threshold) return JoyDir::Left;
  if (x <= -threshold) return JoyDir::Up;
  if (x >= threshold)  return JoyDir::Down;
  return JoyDir::Center;
}

bool updateMiniJoy() {
  int8_t x = 0;
  int8_t y = 0;
  bool button = false;

  if (!joyReadI8(kRegJoyX, &x)) return false;
  if (!joyReadI8(kRegJoyY, &y)) return false;
  if (!joyReadButton(&button)) return false;

  app.joy.present = true;
  app.joy.x = x;
  app.joy.y = y;
  app.joy.button = button;
  app.joy.dir = joyDirectionFromXY(x, y);
  return true;
}

bool joyDirectionPressed(JoyDir dir) {
  return (app.joy.dir == dir && app.joy.lastDir != dir);
}

bool joyButtonPressed() {
  return (app.joy.button && !app.joy.buttonLast);
}

// ------------------------------------------------------------
// Joystick actions
// ------------------------------------------------------------

void applyJoyLeft(uint32_t now) {
  clearPendingPowerOff();
  app.pendingSoftReset = false;

  if (app.screen == ScreenMode::Home) {
    setModal("HOME", rgb565(120, 220, 255), now, 600);
    return;
  }
  goBack(now);
}

void applyJoyRight(uint32_t now) {
  app.pendingSoftReset = false;
  activateCurrent(now);
}

void applyJoyUp(uint32_t now) {
  if (app.screen == ScreenMode::Home) {
    app.pendingSoftReset = false;
    performReset(now);
    return;
  }
  clearPendingPowerOff();
  moveSelection(-1);
}

void applyJoyDown(uint32_t now) {
  if (app.screen == ScreenMode::Home) {
    app.pendingSoftReset = false;
    if (wolTileWakes()) { wolAskOpenNow(now); return; }
    requestPowerOff(now);
    return;
  }
  clearPendingPowerOff();
  moveSelection(+1);
}

void applyJoyButton(uint32_t now) {
  app.pendingSoftReset = false;
  performMenuButton(now);
}

void processJoy(uint32_t now) {
  if (!updateMiniJoy()) {
    if (app.joy.failCount < 255) {
      app.joy.failCount++;
    }

    if (app.joy.failCount >= kJoyOfflineThreshold) {
      if (app.joy.present) {
        app.joy.present = false;
        setModal("MINIJOYC OFFLINE", rgb565(255, 170, 84), now, 900);
      }
      app.joy.lastDir = JoyDir::Center;
    }
    return;
  }

  app.joy.failCount = 0;

  if (!app.joy.present) {
    app.joy.present = true;
    setModal("MINIJOYC OK", rgb565(110, 230, 170), now, 700);
  }

  // Request "Wake c64u?": left NO, right YES, up/down toggles, button confirms
  if (gWolAskOpen) {
    if (joyDirectionPressed(JoyDir::Left))  wolAskSelect(false, now);
    if (joyDirectionPressed(JoyDir::Right)) wolAskSelect(true, now);
    if (joyDirectionPressed(JoyDir::Up) || joyDirectionPressed(JoyDir::Down)) wolAskSelect(!gWolAskYes, now);
    if (joyButtonPressed()) wolAskAnswer(now, gWolAskYes);
    app.joy.lastDir    = app.joy.dir;
    app.joy.buttonLast = app.joy.button;
    return;
  }

  if (joyDirectionPressed(JoyDir::Left))  applyJoyLeft(now);
  if (joyDirectionPressed(JoyDir::Right)) applyJoyRight(now);
  if (joyDirectionPressed(JoyDir::Up))    applyJoyUp(now);
  if (joyDirectionPressed(JoyDir::Down))  applyJoyDown(now);

  if (joyButtonPressed()) {
    applyJoyButton(now);
  }

  app.joy.lastDir = app.joy.dir;
  app.joy.buttonLast = app.joy.button;
}

// ------------------------------------------------------------
// UI helpers
// ------------------------------------------------------------
void drawLabelValue(int x, int y, const char* label, const String& value, uint16_t valueColor = TFT_WHITE) {
  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString(label, x, y);
  canvas.setTextColor(valueColor);
  canvas.drawString(value, x, y + 12);
}

void drawWrappedText(int x, int y, int width, const String& text, int maxLines, int lineHeight, uint16_t color) {
  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(color);

  String remaining = trimCopy(text);

  for (int line = 0; line < maxLines && !remaining.isEmpty(); ++line) {
    String current;
    int split = -1;

    for (int i = 0; i < remaining.length(); ++i) {
      const char c = remaining[i];
      if (c == ' ') split = i;

      const String candidate = remaining.substring(0, i + 1);
      if (canvas.textWidth(candidate) > width) break;
      current = candidate;
    }

    if (current.isEmpty()) current = remaining;

    if (canvas.textWidth(current) > width) {
      if (split > 0) {
        current = remaining.substring(0, split);
      } else {
        current = remaining.substring(0, std::min(static_cast<int>(remaining.length()), 12));
      }
    }

    current.trim();
    String next = remaining.substring(current.length());
    next.trim();

    if (line == maxLines - 1 && !next.isEmpty()) {
      while (!current.isEmpty() && canvas.textWidth(current + "...") > width) {
        current.remove(current.length() - 1);
        current.trim();
      }
      current += "...";
      next = "";
    }

    canvas.drawString(current, x, y + line * lineHeight);
    remaining = next;
  }
}

void drawWrappedTextInfo(int x, int y, int width, const String& text, int maxLines, int lineHeight, uint16_t color) {
  drawWrappedText(x, y, width, text, maxLines, lineHeight, color);
}

uint16_t samplePlainLogoPixel(int x, int y) {
  if (x < 0 || x >= canvas.width() || y < 0 || y >= canvas.height()) return TFT_WHITE;
  return plainLogoPixels[y * canvas.width() + x];
}

int wrapCoord(int value, int limit) {
  if (limit <= 0) return 0;
  value %= limit;
  if (value < 0) value += limit;
  return value;
}

void drawBoxedLogoInner() {
  const int innerX = homeInnerX();
  const int innerY = homeInnerY();
  const int innerW = homeInnerW();
  const int innerH = homeInnerH();

  for (int y = 0; y < innerH; ++y) {
    canvas.pushImage(innerX, innerY + y, innerW, 1, boxedLogoPixels + (innerY + y) * canvas.width() + innerX);
  }
}

void drawPlainLogoFrame() {
  const int width = canvas.width();
  const int height = canvas.height();

  for (int y = 0; y < height; ++y) {
    canvas.pushImage(0, y, width, 1, plainLogoPixels + y * width);
  }
}

void drawLogoDistortedRows(uint32_t tickMs, bool waterMode) {
  const float t = static_cast<float>(tickMs) * 0.001f;
  const int width = canvas.width();
  const int height = canvas.height();
  const float cx = width * 0.5f;

  for (int y = 0; y < height; ++y) {
    const float baseWave = sinf(y * 0.10f + t * (waterMode ? 8.2f : 3.2f));
    const float secondWave = sinf(y * 0.035f - t * (waterMode ? 4.9f : 2.1f));
    const float xOffset = waterMode ? (baseWave * 10.8f + secondWave * 5.8f)
                                    : (baseWave * 7.0f + secondWave * 9.0f);
    const float yOffset = waterMode ? (secondWave * 3.0f) : (baseWave * 3.0f);
    const float shimmer = waterMode ? std::max(0.0f, sinf(y * 0.07f + t * 10.8f)) : 0.0f;
    const int srcY = std::max(0, std::min(height - 1, static_cast<int>(y + yOffset)));

    for (int x = 0; x < width; ++x) {
      const float sampleX = cx + (static_cast<float>(x) - cx) + xOffset;
      uint16_t color = samplePlainLogoPixel(static_cast<int>(sampleX), srcY);
      if (waterMode) {
        color = blend565(color, rgb565(180, 240, 255), shimmer * 0.28f);
        logoRow[x] = color;
      } else {
        logoRow[x] = blend565(color, rgb565(82, 180, 255), 0.08f);
      }
    }

    canvas.pushImage(0, y, width, 1, logoRow);
  }
}

void drawLogoRotoZoom(uint32_t tickMs) {
  const float t = static_cast<float>(tickMs) * 0.001f;
  const int width = canvas.width();
  const int height = canvas.height();
  const float srcCx = width * 0.5f;
  const float srcCy = height * 0.5f;
  const float dstCx = width * 0.5f;
  const float dstCy = height * 0.5f;
  const float angle = t * 1.8f;
  const float zoom = 1.33f + 0.65f * sinf(t * 1.25f);
  const float cs = cosf(angle) / zoom;
  const float sn = sinf(angle) / zoom;

  for (int y = 0; y < height; ++y) {
    const float py = static_cast<float>(y) - dstCy;
    for (int x = 0; x < width; ++x) {
      const float px = static_cast<float>(x) - dstCx;
      const int srcX = wrapCoord(static_cast<int>(srcCx + px * cs - py * sn), width);
      const int srcY = wrapCoord(static_cast<int>(srcCy + px * sn + py * cs), height);
      logoRow[x] = samplePlainLogoPixel(srcX, srcY);
    }
    canvas.pushImage(0, y, width, 1, logoRow);
  }
}

void drawLogoBumpRipple(uint32_t tickMs) {
  const float t = static_cast<float>(tickMs) * 0.001f;
  const int width = canvas.width();
  const int height = canvas.height();
  const float cx = width * 0.5f;
  const float cy = height * 0.5f;
  const float lightX = -0.58f;
  const float lightY = -0.42f;
  const float maxRadius = sqrtf(static_cast<float>(width * width + height * height)) * 0.5f;
  const float travel = t * 118.0f;
  const float span = maxRadius * 2.0f;
  const float waveFreq = 0.17f;
  const float timeFreq = 15.8f;
  const float displacementScale = 24.0f;
  const float sourceX[3] = {cx, cx - 40.0f, cx + 34.0f};
  const float sourceY[3] = {cy, cy + 28.0f, cy - 24.0f};
  const float sourceWeight[3] = {1.0f, 0.46f, 0.38f};

  for (int y = 0; y < height; ++y) {
    const float fy = static_cast<float>(y);
    for (int x = 0; x < width; ++x) {
      const float fx = static_cast<float>(x);
      float gradX = 0.0f;
      float gradY = 0.0f;
      float waveMix = 0.0f;

      for (int i = 0; i < 3; ++i) {
        const float dx = fx - sourceX[i];
        const float dy = fy - sourceY[i];
        const float radius = sqrtf(dx * dx + dy * dy) + 0.0001f;

        float reflected = fmodf(radius + travel * (0.94f + 0.08f * i), span);
        float bounceDir = 1.0f;
        if (reflected > maxRadius) {
          reflected = span - reflected;
          bounceDir = -1.0f;
        }

        const float normR = std::min(reflected / maxRadius, 1.0f);
        const float damping = 1.0f - normR * 0.55f;
        const float wave = reflected * waveFreq - t * (timeFreq + i * 0.8f);
        const float slope = cosf(wave) * waveFreq * damping * bounceDir * sourceWeight[i];

        gradX += slope * (dx / radius);
        gradY += slope * (dy / radius);
        waveMix += sinf(wave) * damping * sourceWeight[i];
      }

      const int srcX = std::max(0, std::min(width - 1, static_cast<int>(fx - gradX * displacementScale)));
      const int srcY = std::max(0, std::min(height - 1, static_cast<int>(fy - gradY * displacementScale)));

      uint16_t color = samplePlainLogoPixel(srcX, srcY);

      const float shade = std::max(0.0f, (-gradX * lightX - gradY * lightY) * 0.85f);
      const float highlight = std::min(0.48f, shade * 0.52f);
      const float shadow = std::min(0.26f, std::max(0.0f, (gradX * lightX + gradY * lightY) * 0.36f));

      color = blend565(color, rgb565(215, 244, 255), highlight);
      color = blend565(color, rgb565(18, 44, 76), shadow);
      color = blend565(color, rgb565(120, 196, 255), std::min(0.24f, fabsf(waveMix) * 0.10f));
      logoRow[x] = color;
    }

    canvas.pushImage(0, y, width, 1, logoRow);
  }
}

uint32_t homeModeDuration(HomeMode mode) {
  uint32_t baseMs = kHomeEffectMs;
  switch (mode) {
    case HomeMode::Static:
      baseMs = static_cast<uint32_t>(kHomeStaticMs * staticDurationFactor(app.settings.staticDuration));
      break;
    case HomeMode::RotoZoom:
    case HomeMode::RippleBump:
      baseMs = kHomeLongEffectMs;
      break;
    default:
      baseMs = kHomeEffectMs;
      break;
  }
  return static_cast<uint32_t>(baseMs * effectDurationFactor(app.settings.effectDuration));
}

void drawHomeTransitionFlash(uint32_t phaseTimeMs, HomeMode mode) {
  if (phaseTimeMs >= 150) return;

  if (phaseTimeMs < 40) {
    canvas.fillScreen(mode == HomeMode::Static ? rgb565(255, 252, 244) : rgb565(222, 236, 255));
    return;
  }

  const uint16_t flashColor = mode == HomeMode::Static ? rgb565(255, 246, 214) : rgb565(196, 224, 255);
  const int spacing = phaseTimeMs < 100 ? 3 : 5;

  for (int y = 0; y < canvas.height(); y += spacing) {
    canvas.drawFastHLine(0, y, canvas.width(), flashColor);
  }
  canvas.drawRect(0, 0, canvas.width(), canvas.height(), flashColor);
}

void drawRasterBarsBorder(uint32_t tickMs) {
  const float t = static_cast<float>(tickMs) * 0.0014f;
  const uint16_t palette[] = {
      rgb565(255, 92, 164), rgb565(255, 190, 94), rgb565(132, 255, 184), rgb565(96, 196, 255)};

  const int innerX = homeInnerX();
  const int innerY = homeInnerY();
  const int innerW = homeInnerW();
  const int innerH = homeInnerH();

  canvas.fillScreen(rgb565(100, 128, 214));

  for (int y = 0; y < canvas.height(); ++y) {
    const int band = static_cast<int>(fmodf(y + t * 120.0f, 56.0f) / 14.0f) & 3;
    const uint16_t color = palette[band];

    if (y < innerY || y >= innerY + innerH) {
      canvas.drawFastHLine(0, y, canvas.width(), color);
    } else {
      canvas.drawFastHLine(0, y, innerX, color);
      canvas.drawFastHLine(innerX + innerW, y, canvas.width() - (innerX + innerW), color);
    }
  }

  canvas.fillRect(innerX, innerY, innerW, innerH, rgb565(53, 75, 121));
  canvas.drawRect(innerX, innerY, innerW, innerH, rgb565(132, 170, 255));
  drawBoxedLogoInner();
}

HomeMode nextHomeEffect(uint8_t effectIndex) {
  switch (effectIndex % 5u) {
    case 0: return HomeMode::Water;
    case 1: return HomeMode::RotoZoom;
    case 2: return HomeMode::SineWave;
    case 3: return HomeMode::RippleBump;
    default: return HomeMode::RasterBars;
  }
}

void enterHomeMode(HomeMode mode, uint32_t now) {
  app.home.mode = mode;
  app.home.startedAtMs = now;
  app.home.frameDirty = true;
}

void updateHomeDemo(uint32_t now) {
  if (!app.settings.animationsEnabled || app.settings.effectMode == DisplayEffectMode::Static) {
    if (app.home.mode != HomeMode::Static || app.home.startedAtMs == 0) {
      enterHomeMode(HomeMode::Static, now);
    }
    return;
  }

  if (app.home.startedAtMs == 0) {
    enterHomeMode(HomeMode::Static, now);
    return;
  }

  const uint32_t durationMs = homeModeDuration(app.home.mode);
  if (now - app.home.startedAtMs < durationMs) return;

  if (app.home.mode == HomeMode::Static) {
    enterHomeMode(selectedCycleEffect(), now);
  } else {
    if (displayUsesAutoCycle()) {
      app.home.nextEffectIndex = static_cast<uint8_t>((app.home.nextEffectIndex + 1) % 5u);
    }
    enterHomeMode(HomeMode::Static, now);
  }
}

void drawHomeDemo(uint32_t now) {
  const HomeMode mode = currentConfiguredHomeMode();
  const uint32_t phaseTimeMs = now - app.home.startedAtMs;
  const uint32_t effectTickMs =
      static_cast<uint32_t>(static_cast<float>(phaseTimeMs) * animationSpeedFactor(app.settings.animationSpeed));

  switch (mode) {
    case HomeMode::Static:     drawPlainLogoFrame(); break;
    case HomeMode::Water:      drawLogoDistortedRows(effectTickMs, true); break;
    case HomeMode::RotoZoom:   drawLogoRotoZoom(effectTickMs); break;
    case HomeMode::SineWave:   drawLogoDistortedRows(effectTickMs, false); break;
    case HomeMode::RippleBump: drawLogoBumpRipple(effectTickMs); break;
    case HomeMode::RasterBars: drawRasterBarsBorder(effectTickMs); break;
  }

  drawHomeTransitionFlash(phaseTimeMs, mode);
}

void drawMenuTitle(const char* title) {
  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(196, 224, 255));
  canvas.drawString(title, canvas.width() / 2, 8);
}

// "Wake c64u?" prompt inside the modal box. The selected button is filled
// in colour (YES green, NO red); below it the box says what PWR will do.
void drawWolAsk() {
  const int boxW = 206;
  const int boxH = 80;
  const int x = (canvas.width() - boxW) / 2;
  const int y = (canvas.height() - boxH) / 2;
  const uint16_t green = rgb565(110, 230, 170);
  const uint16_t red   = rgb565(255, 120, 96);
  canvas.fillRoundRect(x, y, boxW, boxH, 12, rgb565(6, 10, 18));
  canvas.drawRoundRect(x, y, boxW, boxH, 12, kWolColWarn);
  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(kWolColWarn);
  canvas.drawString("Wake c64u?", canvas.width() / 2, y + 13);
  const int bw = 84, bh = 28, by = y + 26;
  for (int i = 0; i < 2; ++i) {
    const bool yes = (i == 1);
    const bool sel = (yes == gWolAskYes);
    const int  bx  = canvas.width() / 2 + (yes ? 6 : -6 - bw);
    canvas.fillRoundRect(bx, by, bw, bh, 6, sel ? (yes ? green : red) : rgb565(18, 30, 52));
    canvas.drawRoundRect(bx, by, bw, bh, 6, sel ? TFT_WHITE : rgb565(74, 108, 148));
    if (sel) canvas.drawRoundRect(bx + 1, by + 1, bw - 2, bh - 2, 5, TFT_WHITE);
    canvas.setTextColor(sel ? TFT_BLACK : rgb565(74, 108, 148));
    canvas.drawString(yes ? "YES" : "NO", bx + bw / 2, by + bh / 2);
  }
  canvas.setTextColor(gWolAskYes ? green : red);
  canvas.drawString(gWolAskYes ? "PWR = send wake-up" : "PWR = do not wake", canvas.width() / 2, y + 67);
}

void drawModal(uint32_t now) {
  if (gWolAskOpen) { drawWolAsk(); return; }
  if (app.modalText.isEmpty() || now > app.modalUntilMs) return;

  const int boxW = 206;
  const int boxH = 72;
  const int x = (canvas.width() - boxW) / 2;
  const int y = (canvas.height() - boxH) / 2;
  const uint16_t shell = rgb565(6, 10, 18);
  const uint16_t inner = rgb565(24, 32, 54);

  canvas.fillRoundRect(x, y, boxW, boxH, 12, shell);
  canvas.drawRoundRect(x, y, boxW, boxH, 12, app.modalColor);
  canvas.fillRoundRect(x + 6, y + 6, boxW - 12, boxH - 12, 10, inner);
  canvas.fillRoundRect(x + 12, y + 12, boxW - 24, 6, 3, app.modalColor);

  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font4);
  canvas.setTextColor(app.modalColor);

  const bool longText = canvas.textWidth(app.modalText) > (boxW - 24);
  if (longText) {
    canvas.setFont(&fonts::Font2);
    drawWrappedText(x + 12, y + 19, boxW - 24, app.modalText, 3, 14, app.modalColor);
  } else {
    canvas.drawString(app.modalText, canvas.width() / 2, y + 24);
  }
}

void drawMenu() {
  drawMenuTitle("MENU");

  constexpr int visibleRows = 4;
  const int selectedIndex = std::max(0, std::min(app.menuIndex, static_cast<int>(kMenuCount) - 1));
  const int start = std::max(0, std::min(selectedIndex - (visibleRows - 1), static_cast<int>(kMenuCount) - visibleRows));
  const int end = std::min(static_cast<int>(kMenuCount), start + visibleRows);

  for (int index = start; index < end; ++index) {
    const int row = index - start;
    const int y = 24 + row * 24;
    const bool selected = index == selectedIndex;
    const uint16_t fill = selected ? rgb565(58, 102, 184) : rgb565(18, 30, 52);
    const uint16_t border = selected ? rgb565(184, 228, 255) : rgb565(74, 108, 148);
    const uint16_t text = selected ? TFT_WHITE
                        : (index == kMenuSettings && gOtaNotice) ? kColInfo : rgb565(212, 226, 248);

    canvas.fillRoundRect(12, y, 216, 20, 8, fill);
    canvas.drawRoundRect(12, y, 216, 20, 8, border);
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font4);
    canvas.setTextColor(text);
    canvas.drawString((index == kMenuPowerOff && wolTileWakes()) ? "Wake" : kMenuItems[index],
                      canvas.width() / 2, y + 10);
  }

  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  char pageInfo[16];
  snprintf(pageInfo, sizeof(pageInfo), "%d/%d", selectedIndex + 1, static_cast<int>(kMenuCount));
  canvas.drawString(pageInfo, canvas.width() - 8, 8);

  if (start > 0) {
    canvas.setTextDatum(top_center);
    canvas.drawString("^", canvas.width() / 2, 20);
  }
  if (end < static_cast<int>(kMenuCount)) {
    canvas.setTextDatum(top_center);
    canvas.drawString("v", canvas.width() / 2, 121);
  }
}

void drawCpuMenu() {
  drawMenuTitle("CPU SPEED");
  drawLabelValue(12, 20, "Current", app.currentCpuValue, rgb565(110, 230, 170));

  const int choiceCount = static_cast<int>(app.cpuChoiceCount == 0 ? 1 : app.cpuChoiceCount);
  const int start = std::max(0, std::min(app.cpuIndex - 1, choiceCount - 3));
  const int end = std::min(choiceCount, start + 3);

  for (int index = start; index < end; ++index) {
    const int y = 52 + (index - start) * 24;
    const bool selected = index == app.cpuIndex;
    const uint16_t fill = selected ? rgb565(48, 94, 164) : rgb565(16, 25, 42);
    const uint16_t border = selected ? rgb565(122, 228, 174) : rgb565(66, 96, 132);

    canvas.fillRoundRect(18, y, 204, 20, 8, fill);
    canvas.drawRoundRect(18, y, 204, 20, 8, border);
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font4);
    canvas.setTextColor(selected ? rgb565(220, 255, 232) : TFT_WHITE);
    canvas.drawString(app.cpuChoiceCount == 0 ? "?" : app.cpuDisplayOptions[index], canvas.width() / 2, y + 10);
  }
}

void drawDisplaySettings() {
  drawMenuTitle("SETUP");

  const String values[kDisplayMenuCount] = {
      app.rfidReady ? String(autoNfcLabel(app.settings.autoNfc)) : String("no NFC"),
      cardConfirmLabel(app.settings.cardConfirmS),
      app.settings.animationsEnabled ? "On" : "Off",
      String(displayEffectModeLabel(app.settings.effectMode)),
      app.settings.joyOverlayEnabled ? "On" : "Off",
      app.settings.joyLedEnabled ? "On" : "Off",
      joyLedBrightnessLabel(app.settings.joyLedBrightness),
      String(joyThresholdLabel(app.settings.joyThreshold)),
      String(animationSpeedLabel(app.settings.animationSpeed)),
      String(effectDurationLabel(app.settings.effectDuration)),
      String(staticDurationLabel(app.settings.staticDuration)),
      brightnessLabel(app.settings.brightness),
      app.joyValue.isEmpty() ? String("?") : joyLabelFromToken(app.joyValue),
      otaSettingValue(),
      String(app.settings.autoUpdate ? "On" : "Off"),
      "Now"};

  constexpr int visibleRows = 4;
  const int selectedIndex = std::max(0, std::min(app.displaySettingsIndex, static_cast<int>(kDisplayMenuCount) - 1));
  const int start = std::max(0, std::min(selectedIndex - (visibleRows - 1),
                                         static_cast<int>(kDisplayMenuCount) - visibleRows));
  const int end = std::min(static_cast<int>(kDisplayMenuCount), start + visibleRows);

  for (int index = start; index < end; ++index) {
    const int row = index - start;
    const int y = 24 + row * 24;
    const bool selected = index == selectedIndex;
    const uint16_t fill = selected ? rgb565(48, 94, 164) : rgb565(16, 25, 42);
    const uint16_t border = selected ? rgb565(184, 228, 255) : rgb565(66, 96, 132);

    canvas.fillRoundRect(10, y, 220, 20, 8, fill);
    canvas.drawRoundRect(10, y, 220, 20, 8, border);

    canvas.setTextDatum(middle_left);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(rgb565(212, 226, 248));
    canvas.drawString(kDisplayMenuItems[index], 16, y + 10);

    canvas.setTextDatum(middle_right);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(selected ? rgb565(220, 255, 232) : TFT_WHITE);
    canvas.drawString(values[index], 224, y + 10);
  }

  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  char pageInfo[16];
  snprintf(pageInfo, sizeof(pageInfo), "%d/%d", selectedIndex + 1, static_cast<int>(kDisplayMenuCount));
  canvas.drawString(pageInfo, canvas.width() - 8, 8);

  if (start > 0) {
    canvas.setTextDatum(top_center);
    canvas.drawString("^", canvas.width() / 2, 20);
  }
  if (end < static_cast<int>(kDisplayMenuCount)) {
    canvas.setTextDatum(top_center);
    canvas.drawString("v", canvas.width() / 2, 121);
  }
}

void drawStatus() {
  drawMenuTitle((String(app.rfidReady ? "STATUS  -  RFID2" : "STATUS") + "   v" + kFwVersion).c_str());
  const bool wifiOk = WiFi.status() == WL_CONNECTED;

  if (gDirectMode && !app.portalActive) {
    // Direct mode: own access point, plus the number of connected devices
    drawLabelValue(12, 20, "Direct",
                   gDirectApUp ? String(static_cast<unsigned>(directStationCount())) + " device(s)"
                               : String("starting..."),
                   gDirectApUp ? rgb565(110, 230, 170) : rgb565(255, 170, 84));
  } else {
    drawLabelValue(12, 20, "WiFi", wifiOk ? staSsid() : String("Disconnected"),
                   wifiOk ? rgb565(110, 230, 170) : rgb565(255, 170, 84));
  }
  drawLabelValue(124, 20, "Target",
                 app.connection.targetReachable ? "Reachable" : "Not reached",
                 app.connection.targetReachable ? rgb565(110, 230, 170) : rgb565(255, 170, 84));
  drawLabelValue(12, 56, "Auth", app.connection.authOk ? "OK" : "Not verified",
                 app.connection.authOk ? rgb565(110, 230, 170) : rgb565(255, 170, 84));
  drawLabelValue(124, 56, "CPU", app.currentCpuValue, TFT_WHITE);
  drawLabelValue(12, 92, "Host", targetHost(), rgb565(208, 224, 248));

  canvas.fillRoundRect(118, 88, 110, 38, 8, rgb565(16, 24, 40));
  canvas.drawRoundRect(118, 88, 110, 38, 8, rgb565(74, 108, 148));
  drawWrappedTextInfo(126, 96, 94, app.connection.detail, 2, 12, rgb565(182, 198, 220));
}

void drawJoyOverlay() {
  if (!app.settings.joyOverlayEnabled) return;
  if (!app.joy.present) return;

  char buf[40];
  snprintf(buf, sizeof(buf), "J %4d %4d %c",
           static_cast<int>(app.joy.x),
           static_cast<int>(app.joy.y),
           app.joy.button ? '*' : '-');

  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(120, 220, 255), rgb565(8, 14, 30));
  canvas.drawString(buf, 6, 118);
}


// ------------------------------------------------------------
// List screens (NFC, WiFi, command selection)
//
// All lists look the same: title on top, four rows, the value on the right,
// plus page number and paging arrows.
// ------------------------------------------------------------
constexpr int kListRows = 4;

int listWindowStart(int selected, int count) {
  int start = std::max(0, std::min(selected - (kListRows - 1), count - kListRows));
  return std::max(0, start);
}

void drawListFrame(const char* title, int count, int selected) {
  drawMenuTitle(title);

  canvas.setFont(&fonts::Font2);
  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  char pageInfo[16];
  snprintf(pageInfo, sizeof(pageInfo), "%d/%d", selected + 1, std::max(1, count));
  canvas.drawString(pageInfo, canvas.width() - 8, 8);

  const int start = listWindowStart(selected, count);
  canvas.setTextDatum(top_center);
  if (start > 0)                    canvas.drawString("^", canvas.width() / 2, 20);
  if (start + kListRows < count)    canvas.drawString("v", canvas.width() / 2, 121);
}

void drawListEntry(int row, const String& label, const String& value, bool selected) {
  const int y = 24 + row * 24;
  const uint16_t fill   = selected ? rgb565(48, 94, 164) : rgb565(16, 25, 42);
  const uint16_t border = selected ? rgb565(184, 228, 255) : rgb565(66, 96, 132);

  canvas.fillRoundRect(10, y, 220, 20, 8, fill);
  canvas.drawRoundRect(10, y, 220, 20, 8, border);

  canvas.setTextDatum(middle_left);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(212, 226, 248));
  canvas.drawString(label, 16, y + 10);

  if (!value.isEmpty()) {
    canvas.setTextDatum(middle_right);
    canvas.setTextColor(selected ? rgb565(220, 255, 232) : TFT_WHITE);
    canvas.drawString(value, 224, y + 10);
  }
}

// ---- NFC submenu ----------------------------------------------------------
String nfcMenuValue(size_t index) {
  if (!app.rfidReady) return "no NFC";
  switch (index) {
    case kNfcRead:      return "present";
    case kNfcWriteCmd:  return "command";
    case kNfcWriteWifi: return gWifiCount == 0 ? "empty" : "write";
    default:            return "";
  }
}

void drawNfcMenu() {
  const int count    = static_cast<int>(kNfcMenuCount);
  const int selected = std::max(0, std::min(app.nfcMenuIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame("NFC / RFID", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, kNfcMenuItems[index], nfcMenuValue(index), index == selected);
  }
}

// ---- WiFi submenu ---------------------------------------------------------
String wifiMenuValue(size_t index) {
  switch (index) {
    case kWifiDirect:       return gDirectMode ? "on" : "off";
    case kWifiDirectNet:    return gDirectNet;
    case kWifiDirectNum: {
      const int num = directNumFromSsid(gDirectSsid);
      return num < 0 ? String("custom") : num == 0 ? String("-") : String(num);
    }
    case kWifiFromCard:  return app.rfidReady ? "present" : "no NFC";
    case kWifiPortal:    return app.portalActive ? "on" : "off";
    case kWifiSavedList: return String(static_cast<unsigned>(gWifiCount));
    case kWifiToCard:    return !app.rfidReady ? "no NFC"
                              : (gWifiCount == 0 ? "empty" : "write");
    case kWifiDeleteOne: return gWifiCount == 0 ? "empty" : "select";
    case kWifiDeleteAll: return "Reset";
    default:             return "";
  }
}

void drawWifiMenu() {
  const int count    = static_cast<int>(kWifiMenuCount);
  const int selected = std::max(0, std::min(app.wifiMenuIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame("WiFi", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, kWifiMenuItems[index], wifiMenuValue(index), index == selected);
  }
}

// ---- Saved networks -------------------------------------------------------
void drawWifiSaved() {
  const int count = static_cast<int>(gWifiCount);
  drawMenuTitle(app.wifiSavedDelete ? "DELETE NETWORK" : "SAVED");

  if (count == 0) {
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(rgb565(255, 190, 84));
    canvas.drawString("no network stored", canvas.width() / 2, 60);
    return;
  }

  const int selected = std::max(0, std::min(app.wifiSavedIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame(app.wifiSavedDelete ? "DELETE NETWORK" : "SAVED", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    const bool online = WiFi.status() == WL_CONNECTED &&
                        staSsid() == gWifiProfiles[index].ssid;
    drawListEntry(row, gWifiProfiles[index].ssid,
                  app.wifiSavedDelete ? "delete" : (online ? "active" : "connect"),
                  index == selected);
  }
}

// ---- Select a command for a card ------------------------------------------
void drawCmdPick() {
  const int count    = static_cast<int>(cmdListCount());
  const int selected = std::max(0, std::min(app.cmdIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame("COMMAND CARD", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, cardCommandLabel(cmdListAt(index)),
                  cmdListTag(static_cast<size_t>(index)), index == selected);
  }
}

// ---- "Tap card" -----------------------------------------------------------
void drawCardWait(const char* title, const String& hint) {
  drawMenuTitle(title);

  const int boxW = 208;
  const int boxH = 62;
  const int x = (canvas.width() - boxW) / 2;
  const int y = 26;
  canvas.fillRoundRect(x, y, boxW, boxH, 10, rgb565(16, 25, 42));
  canvas.drawRoundRect(x, y, boxW, boxH, 10, rgb565(74, 108, 148));

  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font4);
  canvas.setTextColor(rgb565(120, 220, 255));
  canvas.drawString("PRESENT CARD", canvas.width() / 2, y + 8);

  canvas.setFont(&fonts::Font2);
  drawWrappedText(x + 8, y + 32, boxW - 16, hint.isEmpty() ? String("waiting for a card") : hint,
                  2, 13, rgb565(212, 226, 248));

  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("A = back", canvas.width() / 2, 100);
}

// ---- Setup portal ---------------------------------------------------------
void drawPortal() {
  drawMenuTitle("SETUP-PORTAL");

  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Network", 12, 24);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(kPortalSsid, 12, 38);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Password", 12, 56);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(kPortalPass, 12, 70);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Browser", 12, 88);
  canvas.setTextColor(rgb565(110, 230, 170));
  canvas.drawString(WiFi.softAPIP().toString(), 12, 102);

  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("A = close", canvas.width() - 8, 102);
}

// Direct mode: everything to enter on the c64u at a glance.
void drawDirect() {
  drawMenuTitle("DIRECT MODE");

  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("WiFi on the c64u", 12, 24);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(gDirectSsid, 12, 38);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Password", 12, 56);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(gDirectPass, 12, 70);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("c64u", 12, 88);
  canvas.setTextColor(app.connection.authOk ? rgb565(110, 230, 170) : rgb565(255, 190, 84));
  canvas.drawString(targetHost(), 12, 102);

  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString(String(static_cast<unsigned>(directStationCount())) + " device(s)",
                    canvas.width() - 8, 88);
  canvas.drawString("Power = off", canvas.width() - 8, 102);
}

// ===========================================================================
//  Firmware update from the internet (OTA)
// ===========================================================================
// The installation page (webflash, build-webflash.sh) puts an ota.json next
// to the firmware.bin of every device and language:
//   {"variant":"stick-en","version":"1.7.0","size":1198928,
//    "sha256":"<64 hex digits>","sig":"<Base64>","file":"firmware.bin"}
// "sig" is an ECDSA signature (P-256, SHA-256) over the text
// "<variant>|<version>|<sha256>", made with Martin's private key.
// It is only installed when the signature matches the public key built in
// here and the downloaded file has exactly this checksum.
// So it does not matter which way the file came. That is why the HTTPS
// connection is deliberately not checked against a root certificate: Let's
// Encrypt changes its roots, a built-in certificate would make updates
// impossible at some point.
// It is written to the second program slot (partitions min_spiffs.csv); only
// after a successful check does the device start from there. The old layout
// (huge_app.csv) has no second slot - then it has to be installed once
// via USB or webflash.
// ===========================================================================
#ifndef C64U_OTA_BASE_URL
#define C64U_OTA_BASE_URL "https://1mhz.de/M5-webflash/firmware/"
#endif
// Can be overridden for testing by build flag, e.g. -DC64U_OTA_BASE_URL=\"http://192.168.1.10:8000/\"
constexpr const char* kOtaBaseUrl = C64U_OTA_BASE_URL;
constexpr const char* kOtaVariant = "stick-en";
static const char kOtaPubKey[] =
    "-----BEGIN PUBLIC KEY-----\n"
    "MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEyoEpN6Mj9S5ja9mmVtad3+FazVpg\n"
    "yfPRmLrmInidqSQ46fVy7jWciQWoxYgKBlzb5vzjH8DdV5oiQ3QAEUdFLg==\n"
    "-----END PUBLIC KEY-----\n";

enum class OtaState : uint8_t { Idle, UpToDate, Available, Error };
struct OtaInfo {
  OtaState state = OtaState::Idle;
  String   version;
  String   sha256;
  String   sig;
  String   file;
  String   detail;
  size_t   size = 0;
};
OtaInfo gOta;

String otaSettingValue() {
  return gOta.state == OtaState::Available ? String("new ") + gOta.version : String("v") + kFwVersion;
}

// "1.10.0" is newer than "1.9.2": compare part by part as numbers.
int compareVersions(const String& a, const String& b) {
  size_t ia = 0, ib = 0;
  for (int part = 0; part < 4; ++part) {
    long va = 0, vb = 0;
    while (ia < a.length() && isdigit(static_cast<unsigned char>(a[ia]))) va = va * 10 + (a[ia++] - '0');
    while (ib < b.length() && isdigit(static_cast<unsigned char>(b[ib]))) vb = vb * 10 + (b[ib++] - '0');
    if (va != vb) return va < vb ? -1 : 1;
    if (ia < a.length()) ++ia;
    if (ib < b.length()) ++ib;
  }
  return 0;
}

String otaHex(const uint8_t* data, size_t len) {
  static const char* hex = "0123456789abcdef";
  String out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out += hex[data[i] >> 4];
    out += hex[data[i] & 0x0F];
  }
  return out;
}

// Is there a second program slot an update fits into?
bool otaSlotAvailable() { return esp_ota_get_next_update_partition(nullptr) != nullptr; }

// Check the signature from ota.json against the built-in key.
bool otaSignatureOk(const String& message, const String& sigB64) {
  uint8_t sig[96];
  size_t  sigLen = 0;
  if (mbedtls_base64_decode(sig, sizeof(sig), &sigLen,
                            reinterpret_cast<const unsigned char*>(sigB64.c_str()), sigB64.length()) != 0) {
    return false;
  }
  uint8_t hash[32];
  const mbedtls_md_info_t* md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (mbedtls_md(md, reinterpret_cast<const unsigned char*>(message.c_str()), message.length(), hash) != 0) {
    return false;
  }
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  int rc = mbedtls_pk_parse_public_key(&pk, reinterpret_cast<const unsigned char*>(kOtaPubKey), sizeof(kOtaPubKey));
  if (rc == 0) rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, sigLen);
  mbedtls_pk_free(&pk);
  return rc == 0;
}

// https -> encrypted, but without certificate check (see above); http only for testing.
bool otaBegin(HTTPClient& http, WiFiClientSecure& tls, WiFiClient& plain, const String& url) {
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (url.startsWith("https://")) {
    tls.setInsecure();
    return http.begin(tls, url);
  }
  return http.begin(plain, url);
}

void otaFail(OtaInfo& o, const String& detail) {
  o.state  = OtaState::Error;
  o.detail = detail;
}
void otaFail(const String& detail) { otaFail(gOta, detail); }

// Fetch and check ota.json. The result is in gOta afterwards.
void otaFetch(OtaInfo& out) {
  out = OtaInfo();
  if (gDirectMode || WiFi.status() != WL_CONNECTED) { otaFail(out, "home network only"); return; }

  WiFiClientSecure tls;
  WiFiClient       plain;
  HTTPClient       http;
  if (!otaBegin(http, tls, plain, String(kOtaBaseUrl) + kOtaVariant + "/ota.json")) {
    otaFail(out, "no connection");
    return;
  }
  const char* wantHeaders[] = {"Content-Type"};
  http.collectHeaders(wantHeaders, 1);
  const int code = http.GET();
  if (code != 200) {
    http.end();
    otaFail(out, code > 0 ? "HTTP " + String(code) : String("no internet"));
    return;
  }
  // An ota.json is small (below 1 KB). Do not even read web pages (missing file).
  const String ctype = http.header("Content-Type");
  if (ctype.indexOf("html") >= 0 || http.getSize() > 4096) {
    http.end();
    otaFail(out, "no update file");
    return;
  }
  const String body = http.getString();
  http.end();

  DynamicJsonDocument doc(1024);
  // If the file is missing, the web server redirects to an HTML page (HTTP 200).
  if (body.startsWith("<") || body.indexOf("<html") >= 0) { otaFail(out, "no update file"); return; }
  if (deserializeJson(doc, body) != DeserializationError::Ok) { otaFail(out, "ota.json broken"); return; }
  const String variant = doc["variant"] | "";
  out.version = String(doc["version"] | "");
  out.sha256  = String(doc["sha256"] | "");
  out.sig     = String(doc["sig"] | "");
  out.file    = String(doc["file"] | "firmware.bin");
  out.size    = doc["size"] | 0;
  out.sha256.toLowerCase();

  if (variant != kOtaVariant) { otaFail(out, "wrong device"); return; }
  if (out.version.isEmpty() || out.size == 0 || out.sha256.length() != 64 || out.sig.isEmpty() ||
      out.file.indexOf('/') >= 0) {
    otaFail(out, "ota.json incomplete");
    return;
  }
  if (!otaSignatureOk(variant + "|" + out.version + "|" + out.sha256, out.sig)) {
    otaFail(out, "signature invalid");
    return;
  }
  out.state = compareVersions(out.version, kFwVersion) > 0 ? OtaState::Available : OtaState::UpToDate;
}

volatile bool gOtaAutoRunning = false;
volatile bool gOtaAutoDone    = false;
OtaInfo       gOtaAutoResult;
bool          gOtaAutoTried   = false;   // without time: once per power-on
uint32_t      gOtaAutoRetryMs = 0;

void otaCheck() {
  // If the background check is running, wait for it to finish (never two TLS connections).
  while (gOtaAutoRunning) delay(20);
  otaFetch(gOta);
}

// Automatic check: at most once a day, home network only, only on the home
// screen, in a task of its own (the TLS setup takes 1-3 s and must not stall
// the display). It only notifies and never installs by itself.
// The day is kept in NVS (c64uremote/ota_day, YYYYMMDD); without a valid time
// it checks once per power-on.
void otaAutoTask(void*) {
  OtaInfo result;
  otaFetch(result);
  gOtaAutoResult  = result;
  __sync_synchronize();
  gOtaAutoDone    = true;
  gOtaAutoRunning = false;
  vTaskDelete(nullptr);
}

uint32_t otaToday() {
  struct tm t;
  if (!getLocalTime(&t, 0) || t.tm_year < 124) return 0;
  return static_cast<uint32_t>((t.tm_year + 1900) * 10000 + (t.tm_mon + 1) * 100 + t.tm_mday);
}

void otaAutoService(uint32_t now) {
  static bool ntpStarted = false;
  if (gOtaAutoDone) {
    gOtaAutoDone = false;
    const OtaInfo result = gOtaAutoResult;
    Serial.printf("[OTA] auto: state=%d v=%s %s screen=%d\n", static_cast<int>(result.state),
                  result.version.c_str(), result.detail.c_str(), static_cast<int>(app.screen));
    if (result.state == OtaState::UpToDate || result.state == OtaState::Available) {
      const uint32_t today = otaToday();
      if (today != 0) {
        prefs.begin("c64uremote", false);
        prefs.putUInt("ota_day", today);
        prefs.end();
      }
      if (result.state == OtaState::Available && app.screen != ScreenMode::FwUpdate) {
        gOta              = result;
        gOtaNotice        = true;
        gOtaNoticeVersion = result.version;
        app.home.frameDirty = true;
        if (app.screen == ScreenMode::Home) setModal("UPDATE v" + result.version, kColInfo, now, 6000);
      }
    } else {
      gOtaAutoRetryMs = now + 3600000UL;   // no internet etc.: try again in an hour
      gOtaAutoTried   = false;
    }
    return;
  }
  if (!app.settings.autoUpdate || gOtaAutoRunning || gDirectMode || !netReady()) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (!ntpStarted) {
    configTzTime("CET-1CEST,M3.5.0,M10.5.0/3", "pool.ntp.org", "time.google.com");
    ntpStarted = true;
  }
  if (now < 45000UL) return;                                   // let the start settle first
  if (gOtaAutoRetryMs != 0 && static_cast<int32_t>(now - gOtaAutoRetryMs) < 0) return;
  if (app.screen != ScreenMode::Home || now - app.lastInteractionMs < 5000) return;
  if (gOta.state == OtaState::Available) return;              // already found
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 45000) return;

  const uint32_t today = otaToday();
  if (today != 0) {
    prefs.begin("c64uremote", true);
    const uint32_t last = prefs.getUInt("ota_day", 0);
    prefs.end();
#ifndef C64U_OTA_BASE_URL
    if (last == today) return;     // test server build: check on every power-on
#else
    (void)last;
    if (gOtaAutoTried) return;
#endif
  } else {
    if (now < 180000UL || gOtaAutoTried) return;               // wait 3 min for NTP
  }
  gOtaAutoTried   = true;
  gOtaAutoRetryMs = 0;
  gOtaAutoRunning = true;
  Serial.printf("[OTA] auto: checking (heap %u)\n", static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  if (xTaskCreate(otaAutoTask, "otaAuto", 12288, nullptr, 1, nullptr) != pdPASS) gOtaAutoRunning = false;
}

// Loads the firmware into the free program slot. Empty = all good.
String otaDownload() {
  WiFiClientSecure tls;
  WiFiClient       plain;
  HTTPClient       http;
  if (!otaBegin(http, tls, plain, String(kOtaBaseUrl) + kOtaVariant + "/" + gOta.file)) return "no connection";
  const int code = http.GET();
  if (code != 200) {
    http.end();
    return code > 0 ? "HTTP " + String(code) : String("download failed");
  }
  const int len = http.getSize();
  if (len > 0 && static_cast<size_t>(len) != gOta.size) { http.end(); return "size does not match"; }
  if (!Update.begin(gOta.size, U_FLASH)) { http.end(); return "no room for update"; }

  mbedtls_md_context_t md;
  mbedtls_md_init(&md);
  mbedtls_md_setup(&md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 0);
  mbedtls_md_starts(&md);

  WiFiClient* stream = http.getStreamPtr();
  static uint8_t buf[2048];
  size_t   done     = 0;
  uint32_t lastData = millis();
  uint32_t lastDraw = 0;
  String   err;
  while (done < gOta.size) {
    const size_t avail = stream->available();
    if (avail == 0) {
      if (!http.connected())                { err = "connection lost";   break; }
      if (millis() - lastData > 15000)      { err = "timeout"; break; }
      delay(2);
      continue;
    }
    const size_t want = std::min(sizeof(buf), std::min(avail, gOta.size - done));
    const int n = stream->readBytes(buf, want);
    if (n <= 0) continue;
    lastData = millis();
    mbedtls_md_update(&md, buf, n);
    if (Update.write(buf, n) != static_cast<size_t>(n)) { err = "write error"; break; }
    done += n;
    if (millis() - lastDraw > 250) {
      publishProgress(done, gOta.size);
      lastDraw = millis();
    }
  }
  http.end();

  uint8_t hash[32];
  mbedtls_md_finish(&md, hash);
  mbedtls_md_free(&md);
  if (err.isEmpty() && done != gOta.size)                err = "download incomplete";
  if (err.isEmpty() && otaHex(hash, 32) != gOta.sha256)  err = "checksum wrong";
  if (!err.isEmpty()) {
    Update.abort();
    return err;
  }
  if (!Update.end(true)) return "update failed";   // sets the new boot slot
  return "";
}

// After confirming: download, check, switch over, restart.
void otaInstall(uint32_t now) {
  if (gOta.state != OtaState::Available) return;
  if (!otaSlotAvailable()) {
    otaFail("reinstall via USB first");
    beep(500, 160);
    return;
  }
  app.returnScreen = app.screen;
  app.screen       = ScreenMode::Busy;
  app.busyTitle    = "Firmware update";
  app.busyDetail   = "v" + gOta.version;
  app.busySent     = 0;
  app.busyTotal    = gOta.size;
  drawBusyScreen();

  const String err = otaDownload();
  if (err.isEmpty()) {
    beep(2600, 80);
    app.busyDetail = "done - restarting";
    publishProgress(gOta.size, gOta.size);
    delay(1500);
    ESP.restart();
  }
  app.screen = app.returnScreen;
  otaFail(err);
  beep(500, 160);
  setModal(err, kColErr, millis(), 3000);
}

// ---- Kernal, Konfiguration, Firmware-Update ------------------------------
void drawKernalMenu() {
  const int count    = static_cast<int>(app.kernalChoiceCount);
  const int selected = std::max(0, std::min(app.kernalIndex, count - 1));
  drawListFrame("KERNAL", count, selected);
  if (count == 0) {
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(kColErr);
    canvas.drawString("no Kernal list", canvas.width() / 2, 66);
    return;
  }
  const int start = listWindowStart(selected, count);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, kernalLabel(app.kernalOptions[index]),
                  app.kernalOptions[index] == app.currentKernal ? "active" : "", index == selected);
  }
}

void drawConfigMenu() {
  drawListFrame("CONFIG", 2, gCfgMenuIndex);
  drawListEntry(0, "Save", "", gCfgMenuIndex == 0);
  drawListEntry(1, "Load", "", gCfgMenuIndex == 1);
}

void drawCfgAsk() {
  drawMenuTitle(gCfgAsk == CfgAskKind::SaveWhere ? "SAVE"
                : gCfgAsk == CfgAskKind::LoadWhere ? "LOAD" : "BACKUP");
  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(kColWarn);
  if (gCfgAsk == CfgAskKind::Backup) {
    canvas.drawString("back up current config first?", canvas.width() / 2, 28);
    canvas.setTextColor(kColLabel);
    canvas.drawString("as current-date.cfg", canvas.width() / 2, 46);
  } else {
    canvas.drawString(gCfgAsk == CfgAskKind::SaveWhere ? "save in /Flash/config?" : "load from /Flash/config?", canvas.width() / 2, 34);
  }
  drawListEntry(2, "Yes", "", gCfgAskIndex == 0);
  drawListEntry(3, gCfgAsk == CfgAskKind::Backup ? "No" : "No, choose directory", "", gCfgAskIndex == 1);
}

void drawCfgBrowse() {
  const int count    = static_cast<int>(gCfgCount);
  const int selected = std::max(0, std::min(gCfgIndex, count - 1));
  drawListFrame(gCfgPath.c_str(), count, selected);
  if (count == 0) {
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(kColLabel);
    canvas.drawString("(empty)", canvas.width() / 2, 66);
    return;
  }
  const int start = listWindowStart(selected, count);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const CfgEntry& e = gCfgEntries[start + row];
    const char* tag = e.kind == CfgEntryKind::Dir ? "DIR" : e.kind == CfgEntryKind::File ? "CFG" : "";
    drawListEntry(row, e.name, tag, start + row == selected);
  }
}

void drawFwUpdate() {
  drawMenuTitle("FIRMWARE");
  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(kColText);
  canvas.drawString(String("installed: v") + kFwVersion, canvas.width() / 2, 26);

  String   line1;
  String   line2;
  uint16_t color = kColInfo;
  switch (gOta.state) {
    case OtaState::Idle:      line1 = "looking for update ..."; break;
    case OtaState::UpToDate:  line1 = "up to date"; line2 = "no newer version"; color = kColOk; break;
    case OtaState::Available:
      line1 = "v" + gOta.version + " available";
      line2 = String(static_cast<unsigned>(gOta.size / 1024)) + " kB";
      color = kColWarn;
      break;
    case OtaState::Error:     line1 = "Error"; line2 = gOta.detail; color = kColErr; break;
  }
  canvas.setFont(&fonts::Font4);
  canvas.setTextColor(color);
  canvas.drawString(line1, canvas.width() / 2, 48);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(kColLabel);
  canvas.drawString(line2, canvas.width() / 2, 80);
  if (!otaSlotAvailable()) {
    canvas.setTextColor(kColWarn);
    canvas.drawString("update only after USB install", canvas.width() / 2, 98);
  }
  canvas.setTextColor(kColLabel);
  canvas.drawString(gOta.state == OtaState::Available ? "PWR = install" : "PWR = search again", canvas.width() / 2, 116);
}

void otaOpenPage(uint32_t now) {
  gOtaNotice = false;
  gOta = OtaInfo();
  setScreenMode(ScreenMode::FwUpdate, now);
  render(now);
  otaCheck();
  app.home.frameDirty = true;
}

// ============================================================================
//  Navigation
// ============================================================================
void openNfcMenu(uint32_t now);
void openWifiMenu(uint32_t now);

// Pointer to the selection index of the current list screen
int* listSelection(int* countOut) {
  switch (app.screen) {
    case ScreenMode::Menu:
      *countOut = static_cast<int>(kMenuCount);
      return &app.menuIndex;
    case ScreenMode::CpuMenu:
      *countOut = static_cast<int>(std::max<size_t>(1, app.cpuChoiceCount));
      return &app.cpuIndex;
    case ScreenMode::DisplaySettings:
      *countOut = static_cast<int>(kDisplayMenuCount);
      return &app.displaySettingsIndex;
    case ScreenMode::NfcMenu:
      *countOut = static_cast<int>(kNfcMenuCount);
      return &app.nfcMenuIndex;
    case ScreenMode::WifiMenu:
      *countOut = static_cast<int>(kWifiMenuCount);
      return &app.wifiMenuIndex;
    case ScreenMode::WifiSaved:
      *countOut = static_cast<int>(gWifiCount);
      return &app.wifiSavedIndex;
    case ScreenMode::CmdPick:
      *countOut = static_cast<int>(cmdListCount());
      return &app.cmdIndex;
    case ScreenMode::KernalMenu:
      *countOut = static_cast<int>(std::max<size_t>(1, app.kernalChoiceCount));
      return &app.kernalIndex;
    case ScreenMode::ConfigMenu:
      *countOut = 2;
      return &gCfgMenuIndex;
    case ScreenMode::CfgAsk:
      *countOut = 2;
      return &gCfgAskIndex;
    case ScreenMode::CfgBrowse:
      *countOut = static_cast<int>(std::max<size_t>(1, gCfgCount));
      return &gCfgIndex;
    default:
      *countOut = 0;
      return nullptr;
  }
}

void moveSelection(int delta) {
  int count = 0;
  int* target = listSelection(&count);
  if (target == nullptr || count <= 0) return;

  *target = ((*target + delta) % count + count) % count;
  app.home.frameDirty = true;
}

// One level back
void goBack(uint32_t now) {
  clearPendingPowerOff();

  switch (app.screen) {
    case ScreenMode::Home:
      break;
    case ScreenMode::Menu:
      setScreenMode(ScreenMode::Home, now);
      break;
    case ScreenMode::CfgAsk:
    case ScreenMode::CfgBrowse:
      setScreenMode(ScreenMode::ConfigMenu, now);
      break;
    case ScreenMode::FwUpdate:
      setScreenMode(ScreenMode::DisplaySettings, now);
      break;
    case ScreenMode::NfcRead:
    case ScreenMode::NfcWrite:
    case ScreenMode::CmdPick:
      app.pendingCardText = "";
      setScreenMode(ScreenMode::NfcMenu, now);
      break;
    case ScreenMode::WifiCard:
    case ScreenMode::WifiSaved:
      app.wifiSavedDelete = false;
      setScreenMode(ScreenMode::WifiMenu, now);
      break;
    case ScreenMode::WifiPortal:
      stopPortal(now);
      setScreenMode(ScreenMode::WifiMenu, now);
      break;
    case ScreenMode::WifiDirect:
      setScreenMode(ScreenMode::WifiMenu, now);   // direct mode keeps running
      break;
    default:
      setScreenMode(ScreenMode::Menu, now);
      break;
  }
}

// ---- Selection in the NFC menu --------------------------------------------
void nfcMenuSelect(uint32_t now) {
  if (!app.rfidReady) {
    setModal("NO RFID2", rgb565(255, 120, 96), now, 1800);
    return;
  }

  switch (app.nfcMenuIndex) {
    case kNfcRead:
      app.pendingCardText = "";
      app.rfidHint = "waiting for a card";
      setScreenMode(ScreenMode::NfcRead, now);
      break;

    case kNfcWriteCmd:
      // The CPU steps come from the c64u - load them once so the list
      // offers the values that are actually available.
      if (!app.cpuPathKnown) refreshCpuValue();
      if (!app.joyPathKnown) resolveJoyPath();
      // Kernal ROMs and .cfg files from the c64u for the card list
      if (netReady()) { refreshKernalChoices(); cfgRefreshCardFiles(); }
      app.cmdIndex = 0;
      setScreenMode(ScreenMode::CmdPick, now);
      break;

    case kNfcWriteWifi:
      if (gWifiCount == 0) {
        setModal("NO NETWORK", rgb565(255, 190, 84), now, 1800);
        return;
      }
      app.pendingCardText = wifiCardText(gWifiProfiles[0].ssid, gWifiProfiles[0].pass);
      app.rfidHint = gWifiProfiles[0].ssid;
      setScreenMode(ScreenMode::NfcWrite, now);
      break;

    default:
      break;
  }
}

void cmdPickSelect(uint32_t now) {
  const CardCommand cmd = cmdListAt(static_cast<size_t>(app.cmdIndex));
  const String text = cardCommandText(cmd);
  if (text.isEmpty()) {
    setModal("UNKNOWN COMMAND", rgb565(255, 120, 96), now, 1600);
    return;
  }
  app.pendingCardText = text;
  app.rfidHint = cardCommandLabel(cmd);
  setScreenMode(ScreenMode::NfcWrite, now);
}

// ---- Selection in the WiFi menu -------------------------------------------
void wifiMenuSelect(uint32_t now) {
  switch (app.wifiMenuIndex) {
    case kWifiDirect:
      if (!gDirectMode) {
        if (app.portalActive) stopPortal(now);
        setDirectMode(true, now);
        setModal("DIRECT MODE ON", rgb565(110, 230, 170), now, 1600);
      }
      setScreenMode(ScreenMode::WifiDirect, now);
      break;

    case kWifiDirectNet:
      // Switch between the two usual ranges.
      setDirectNet(gDirectNet == kDirectNetDef ? String(kDirectNetAlt) : String(kDirectNetDef), now);
      setModal(String("NET ") + gDirectNet + ".x", rgb565(120, 220, 255), now, 1800);
      break;

    case kWifiDirectNum: {
      // 0 (without number), 1 ... 9, then 0 again
      const int num = directNumFromSsid(gDirectSsid);
      setDirectNum(num < 0 ? 1 : (num + 1) % 10, now);
      setModal(gDirectSsid, rgb565(120, 220, 255), now, 1800);
      break;
    }

    case kWifiFromCard:
      if (!app.rfidReady) {
        setModal("NO RFID2", rgb565(255, 120, 96), now, 1800);
        return;
      }
      app.rfidHint = "present WiFi card";
      setScreenMode(ScreenMode::WifiCard, now);
      break;

    case kWifiPortal:
      if (app.portalActive) {
        stopPortal(now);
        setModal("PORTAL OFF", rgb565(255, 190, 84), now, 1400);
        return;
      }
      startPortal(now);
      setScreenMode(ScreenMode::WifiPortal, now);
      break;

    case kWifiSavedList:
      if (gWifiCount == 0) {
        setModal("NO NETWORK", rgb565(255, 190, 84), now, 1600);
        return;
      }
      app.wifiSavedIndex  = 0;
      app.wifiSavedDelete = false;
      setScreenMode(ScreenMode::WifiSaved, now);
      break;

    case kWifiToCard:
      if (!app.rfidReady) {
        setModal("NO RFID2", rgb565(255, 120, 96), now, 1800);
        return;
      }
      if (gWifiCount == 0) {
        setModal("NO NETWORK", rgb565(255, 190, 84), now, 1600);
        return;
      }
      app.pendingCardText = wifiCardText(gWifiProfiles[0].ssid, gWifiProfiles[0].pass);
      app.rfidHint = gWifiProfiles[0].ssid;
      setScreenMode(ScreenMode::NfcWrite, now);
      break;

    case kWifiDeleteOne:
      if (gWifiCount == 0) {
        setModal("NO NETWORK", rgb565(255, 190, 84), now, 1600);
        return;
      }
      app.wifiSavedIndex  = 0;
      app.wifiSavedDelete = true;
      setScreenMode(ScreenMode::WifiSaved, now);
      break;

    case kWifiDeleteAll:
      wifiClearProfiles();
      setModal("ALL DELETED", rgb565(255, 190, 84), now, 1800);
      break;

    default:
      break;
  }
}

// In the list of saved networks the side button toggles between
// "connect" and "delete"; here it is only executed.
void wifiSavedSelect(uint32_t now) {
  if (gWifiCount == 0) {
    setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }
  const size_t index = static_cast<size_t>(
      std::max(0, std::min(app.wifiSavedIndex, static_cast<int>(gWifiCount) - 1)));

  if (app.wifiSavedDelete) {
    const String ssid = gWifiProfiles[index].ssid;
    wifiRemoveProfile(index);
    app.wifiSavedIndex  = 0;
    app.wifiSavedDelete = false;
    setModal(ssid + " GONE", rgb565(255, 190, 84), now, 1600);
    if (gWifiCount == 0) setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }

  gWifiTry = index;
  app.lastWiFiAttemptMs = 0;
  setDirectMode(false, now, false);     // explicitly into WiFi: direct mode ends
  beginWiFi(now);
  setModal("CONNECTING...", rgb565(120, 220, 255), now, 1800);
  setScreenMode(ScreenMode::WifiMenu, now);
}

void openNfcMenu(uint32_t now) {
  app.nfcMenuIndex = 0;
  setScreenMode(ScreenMode::NfcMenu, now);
}

void openWifiMenu(uint32_t now) {
  app.wifiMenuIndex  = 0;
  app.wifiSavedDelete = false;
  setScreenMode(ScreenMode::WifiMenu, now);
}

// Select / execute on the current screen
void activateCurrent(uint32_t now) {
  if (gWolAskOpen) { wolAskAnswer(now, gWolAskYes); return; }
  // If the prompt of a PowerOff command card is pending, the button
  // press confirms it - just like tapping the same card again.
  if (app.cardPowerOffPending) {
    app.cardPowerOffPending = false;
    if (static_cast<int32_t>(now - app.cardPowerOffUntilMs) < 0) {
      performPowerOff(now);
      return;
    }
  }

  switch (app.screen) {
    case ScreenMode::Home:
      clearPendingPowerOff();
      setScreenMode(ScreenMode::Menu, now);
      break;
    case ScreenMode::Menu:            handleMenuSelect(now); break;
    case ScreenMode::CpuMenu:         setCpuSpeed(app.cpuIndex, now); break;
    case ScreenMode::KernalMenu:      setKernal(app.kernalIndex, now); break;
    case ScreenMode::ConfigMenu:      cfgMenuSelect(now); break;
    case ScreenMode::CfgAsk:          cfgAskSelect(now); break;
    case ScreenMode::CfgBrowse:       cfgBrowseSelect(now); break;
    case ScreenMode::FwUpdate:
      if (gOta.state == OtaState::Available) {
        otaInstall(now);
      } else {
        gOta = OtaInfo();
        render(now);
        otaCheck();
      }
      break;
    case ScreenMode::Busy:            break;
    case ScreenMode::Status:          runConnectionTest(now); break;
    case ScreenMode::DisplaySettings: activateDisplaySetting(now); break;
    case ScreenMode::NfcMenu:         nfcMenuSelect(now); break;
    case ScreenMode::CmdPick:         cmdPickSelect(now); break;
    case ScreenMode::WifiMenu:        wifiMenuSelect(now); break;
    case ScreenMode::WifiSaved:       wifiSavedSelect(now); break;
    case ScreenMode::NfcRead:
    case ScreenMode::NfcWrite:
    case ScreenMode::WifiCard:
    case ScreenMode::WifiPortal:
      goBack(now);
      break;
    case ScreenMode::WifiDirect:
      setDirectMode(false, now);
      setScreenMode(ScreenMode::WifiMenu, now);
      setModal("DIRECT MODE OFF", rgb565(255, 190, 84), now, 1800);
      break;
  }
}

void drawAppUi() {
  canvas.fillScreen(rgb565(8, 14, 30));

  switch (app.screen) {
    case ScreenMode::Home:            break;
    case ScreenMode::Menu:            drawMenu(); break;
    case ScreenMode::CpuMenu:         drawCpuMenu(); break;
    case ScreenMode::KernalMenu:      drawKernalMenu(); break;
    case ScreenMode::ConfigMenu:      drawConfigMenu(); break;
    case ScreenMode::CfgAsk:          drawCfgAsk(); break;
    case ScreenMode::CfgBrowse:       drawCfgBrowse(); break;
    case ScreenMode::FwUpdate:        drawFwUpdate(); break;
    case ScreenMode::Busy:            drawBusyContent(); break;
    case ScreenMode::Status:          drawStatus(); break;
    case ScreenMode::DisplaySettings: drawDisplaySettings(); break;
    case ScreenMode::NfcMenu:         drawNfcMenu(); break;
    case ScreenMode::CmdPick:         drawCmdPick(); break;
    case ScreenMode::NfcRead:         drawCardWait("READ CARD", app.rfidHint); break;
    case ScreenMode::NfcWrite:        drawCardWait("WRITE CARD", app.rfidHint); break;
    case ScreenMode::WifiMenu:        drawWifiMenu(); break;
    case ScreenMode::WifiSaved:       drawWifiSaved(); break;
    case ScreenMode::WifiCard:        drawCardWait("WIFI CARD", app.rfidHint); break;
    case ScreenMode::WifiPortal:      drawPortal(); break;
    case ScreenMode::WifiDirect:      drawDirect(); break;
  }

  drawJoyOverlay();
}

void setScreenMode(ScreenMode nextScreen, uint32_t now) {
  if (app.screen == nextScreen) return;

  if (app.screen == ScreenMode::Home && nextScreen != ScreenMode::Home) {
    app.home.pausedAtMs = now;
  } else if (app.screen != ScreenMode::Home && nextScreen == ScreenMode::Home) {
    if (app.home.startedAtMs == 0) {
      enterHomeMode(HomeMode::Static, now);
    } else if (app.home.pausedAtMs != 0) {
      app.home.startedAtMs += now - app.home.pausedAtMs;
      app.home.pausedAtMs = 0;
    }
  }

  app.screen = nextScreen;
  app.home.frameDirty = true;
}

bool render(uint32_t now) {
  const bool modalVisible = gWolAskOpen || (!app.modalText.isEmpty() && now <= app.modalUntilMs);
  const HomeMode effectiveHomeMode = currentConfiguredHomeMode();

  // During the setup portal the logo cache is released - then there is
  // just an empty area on the home screen instead of a crash.
  if (app.screen == ScreenMode::Home && plainLogoPixels == nullptr) {
    if (!app.home.frameDirty && modalVisible == app.lastModalVisible) return false;
    canvas.fillScreen(rgb565(8, 14, 30));
    if (modalVisible) drawModal(now);
    canvas.pushSprite(0, 0);
    app.lastModalVisible = modalVisible;
    app.home.frameDirty = false;
    return true;
  }

  if (app.screen == ScreenMode::Home && effectiveHomeMode == HomeMode::Static) {
    const bool needsRedraw = app.home.frameDirty || modalVisible != app.lastModalVisible;
    if (!needsRedraw) return false;
    drawPlainLogoFrame();
  } else if (app.screen == ScreenMode::Home) {
    drawHomeDemo(now);
  } else {
    drawAppUi();
  }

  if (modalVisible) {
    drawModal(now);
  }

  canvas.pushSprite(0, 0);
  app.lastModalVisible = modalVisible;
  app.home.frameDirty = false;
  return true;
}

void handleMenuSelect(uint32_t now) {
  switch (app.menuIndex) {
    case kMenuPowerOff:
      if (wolTileWakes()) { wolAskOpenNow(now); break; }
      requestPowerOff(now);
      break;

    case kMenuCpuSpeed:
      refreshCpuValue();
      app.cpuIndex = cpuIndexFromValue(app.currentCpuValue);
      setScreenMode(ScreenMode::CpuMenu, now);
      break;

    case kMenuKernal:
      clearPendingPowerOff();
      if (!requireNetwork(now)) break;
      if (!refreshKernalChoices()) { setModal("NO KERNAL LIST", kColErr, now, 2000); break; }
      app.kernalIndex = std::max(0, kernalIndexFromName(app.currentKernal));
      setScreenMode(ScreenMode::KernalMenu, now);
      break;

    case kMenuConfig:
      clearPendingPowerOff();
      if (!requireNetwork(now)) break;
      gCfgMenuIndex = 0;
      setScreenMode(ScreenMode::ConfigMenu, now);
      break;

    case kMenuNfc:
      openNfcMenu(now);
      break;

    case kMenuWifi:
      openWifiMenu(now);
      break;

    case kMenuJoySwap:
      toggleJoystickSwap(now);
      break;

    case kMenuStatus:
      setScreenMode(ScreenMode::Status, now);
      break;

    case kMenuSettings:
      app.displaySettingsIndex = 0;
      setScreenMode(ScreenMode::DisplaySettings, now);
      break;

    default:
      break;
  }
}

}  // namespace

// ------------------------------------------------------------
// setup()
// ------------------------------------------------------------

void setup() {
  auto cfg = M5.config();
  cfg.clear_display = true;
  // If auto detection ever gets it wrong, the Plus2 is assumed.
  // Otherwise the display stays dark because the wrong panel is driven.
  cfg.fallback_board = m5::board_t::board_M5StickCPlus2;
  M5.begin(cfg);

  Serial.begin(115200);
  Serial.printf("C64uRemote StickC Plus2 v%s (%s)\n", kFwVersion, kFwDate);
  M5.Display.setRotation(3);

  canvas.setColorDepth(16);
  canvas.createSprite(M5.Display.width(), M5.Display.height());
  canvas.setSwapBytes(true);

  // If memory is short, the device keeps running without logo effects.
  // It used to hang here - a dark screen without any hint at all.
  const bool logoReady = ensureLogoCache();

  setFallbackCpuChoices();
  loadDisplaySettings();
  loadNetConfig();
  applyBrightness();

  // Initialize the MiniJoyC on the HAT port.
  // Important: the bus runs at 100 kHz. That is how the separate
  // test program for the RGB LED worked reliably.
  miniJoyReady = miniJoyBegin();

  uint8_t dummy = 0;
  if (miniJoyReady && joyReadRegister(kRegJoyX, &dummy)) {
    app.joy.present = true;
    setModal("MINIJOYC OK", rgb565(110, 230, 170), millis(), 1000);
  } else {
    app.joy.present = false;
    setModal("MINIJOYC ?", rgb565(255, 170, 84), millis(), 1200);
  }

  // Apply the LED status right after initialization.
  updateMiniJoyStatusLed();

  // Unit RFID2 on the Grove port. Own I2C bus, so that the MiniJoyC on the
  // HAT port stays untouched.
  Wire1.begin(kRfidSdaPin, kRfidSclPin, 100000UL);
  app.rfidReady = initRfid();
  Serial.printf("RFID2 %s\n", app.rfidReady ? "found" : "not found");

  // With several saved networks, the one with the best signal comes first.
  if (!gDirectMode && gWifiCount > 1) {
    WiFi.mode(WIFI_STA);
    wifiPickBestProfile();
  }

  app.configReady = configReady();
  beginWiFi(millis());
  refreshConnectionStatus(millis(), true);
  updateMiniJoyStatusLed();

  if (app.rfidReady) {
    setModal("RFID2 OK", rgb565(110, 230, 170), millis(), 1000);
  }

  if (!logoReady) {
    setModal("LOW MEMORY", rgb565(255, 170, 84), millis(), 2400);
  } else if (gDirectMode) {
    setModal("DIRECT MODE", rgb565(120, 220, 255), millis(), 2000);
  } else if (!app.configReady) {
    setModal(hasWiFiConfig() ? "HOST MISSING" : "SET UP WIFI",
             rgb565(255, 170, 84), millis(), 2400);
  }
}

// ------------------------------------------------------------
// loop()
// ------------------------------------------------------------
void loop() {
  static uint32_t nextFrameMs = 0;

  M5.update();
  const uint32_t now = millis();

  if (M5.BtnA.wasPressed() || M5.BtnB.wasPressed() || M5.BtnPWR.wasPressed()) app.lastInteractionMs = now;
  serviceWiFi(now);
  servicePortal(now);
  refreshConnectionStatus(now);
  wolService(now);
  otaAutoService(now);
  updateMiniJoyStatusLed();
  serviceRfid(now);

  // Drop the PowerOff confirmation after the timeout
  if (app.pendingPowerOff && (now - app.pendingPowerOffAtMs > kPowerOffConfirmMs)) {
    app.pendingPowerOff = false;
  }

  if (app.screen == ScreenMode::Home) {
    updateHomeDemo(now);
  }

  // Internal buttons
  //   A (big, front)  : one level back; on the home screen reset
  //                     (two short presses = reboot)
  //   B (side)        : next entry; on the home screen Ultimate menu
  //   Power (short)   : select / execute
  if (M5.BtnA.wasPressed() && gWolAskOpen) {
    wolAskAnswer(now, false);              // A = NO
  } else if (M5.BtnA.wasPressed()) {
    clearPendingPowerOff();

    if (app.screen == ScreenMode::Home) {
      if (app.pendingSoftReset && now - app.pendingSoftResetAtMs <= kDoublePressMs) {
        app.pendingSoftReset = false;
        performHardReset(now);
      } else {
        app.pendingSoftReset = true;
        app.pendingSoftResetAtMs = now;
      }
    } else {
      goBack(now);
    }
  }

  if (M5.BtnB.wasPressed() && gWolAskOpen) {
    wolAskSelect(!gWolAskYes, now);        // B toggles NO/YES
  } else if (M5.BtnB.wasPressed()) {
    clearPendingPowerOff();

    if (app.screen == ScreenMode::Home) {
      app.pendingSoftReset = false;
      performMenuButton(now);
    } else {
      moveSelection(+1);
    }
  }

  if (M5.BtnPWR.wasPressed()) {
    app.pendingSoftReset = false;
    activateCurrent(now);
  }

  // MiniJoyC
  processJoy(now);

  // Delayed soft reset after a single click on BtnA
  if (app.pendingSoftReset && now - app.pendingSoftResetAtMs > kDoublePressMs) {
    app.pendingSoftReset = false;
    performReset(now);
  }

  // Reload the CPU value once WiFi is up
  if (netReady() && app.connection.targetReachable && app.currentCpuValue == "Unknown" && app.screen == ScreenMode::Home) {
    refreshCpuValue();
  }

  // Refresh the screen
  if (nextFrameMs == 0 || static_cast<int32_t>(now - nextFrameMs) >= 0) {
    render(now);
    nextFrameMs = now + kFrameMs;
  }

  delay(5);
}
