// ============================================================================
//  C64uRemote  -  M5StickC Plus2  +  Unit RFID2 (WS1850S) am Grove-Port
// ----------------------------------------------------------------------------
//  Fernbedienung fuer den Commodore 64 Ultimate (c64u) / Ultimate64 Elite-II
//  ueber die ReST-API der Ultimate-Firmware (ab 3.11).
//
//  Basiert auf der Originalidee von Karl Prosser (@klumsy)
//      https://github.com/ReadyOS-C64/C64uRemote
//  erweitert von Martin Oswald (@mad) - https://1MHz.de
//
//  Lizenz: MIT - siehe LICENSE im Projektstamm.
//    Copyright (c) 2026 Karl Prosser  (Originalprojekt C64uRemote,
//                                      https://github.com/ReadyOS-C64/C64uRemote)
//    Copyright (c) 2026 Martin Oswald (Portierung und Erweiterungen)
//
//  Neu gegenueber der ersten StickC-Fassung:
//    * Unit RFID2 (WS1850S, I2C 0x28) am Grove-Port HY2.0-4P - optional.
//      Erkannt wird der Leser beim Start; fehlt er, bleibt alles wie bisher.
//        - WLAN-Karten LESEN: SSID und Passwort landen direkt im Geraet,
//          ohne neu zu flashen. Format identisch zu M5Dial und Core.
//        - Befehlskarten (CMD) lesen und ausfuehren: Reset, Reboot,
//          Ultimate-Menue, PowerOff (mit Rueckfrage) und CPU-Umschaltung.
//        - Karten BESCHREIBEN: Befehlskarten und WLAN-Karten.
//      Pfadkarten (Spiele) brauchen eine microSD und bleiben deshalb dem
//      Core / M5Dial vorbehalten - der Stick meldet das freundlich.
//    * Bis zu vier WLAN-Zugaenge im internen Speicher (NVS). Beim Start
//      nimmt das Geraet das Netz mit dem besten Empfang.
//    * Setup-Portal: eigener Accesspoint, Eingabe im Browser - der
//      Rettungsweg, wenn gerade keine WLAN-Karte zur Hand ist.
//    * build_env.h liefert nur noch die STARTWERTE fuer den ersten Start.
//
//  Der MiniJoyC (HAT-Port, I2C G0/G26) bleibt unveraendert unterstuetzt und
//  laeuft auf einem eigenen Bus - Joystick und RFID2 stoeren sich nicht.
//
//  Speicherhinweis: der ESP32-PICO-V3-02 hat 2 MB PSRAM im Gehaeuse, dort
//  liegen die beiden Logo-Caches (je 240*135*2 = 64 kB). Solange das
//  Setup-Portal laeuft, werden sie freigegeben und danach wieder angelegt -
//  Accesspoint und Webserver brauchen den internen Heap.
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

//#include "commodore_logo_rgb565.h"   // commodore Logo von Karl Prosser
#include "1MHz_logo_rgb565.h"     //1Mhz.de Logo von mad

namespace {

// ---------------------------------------------------------------------------
// Firmware-Stand. Bei jeder neuen Version mitpflegen - steht auf der
// Statusseite und im Startprotokoll und gehoert zum Eintrag im CHANGELOG.
// ---------------------------------------------------------------------------
constexpr const char* kFwVersion = "1.7.0";
constexpr const char* kFwDate    = "2026-12-27";

// ------------------------------------------------------------
// Zeit- und UI-Konstanten
// ------------------------------------------------------------
constexpr uint32_t kModalMs = 1400;
constexpr uint32_t kApiRetryDelayMs  = 250;    // Pause vor dem zweiten Versuch
constexpr uint32_t kHttpTimeoutMs = 2500;
// Frist fuer den Verbindungsaufbau zum c64u, je Versuch. Kommt keine
// Verbindung zustande, folgen bis zu zwei weitere Versuche (kApiConnectAttempts).
constexpr uint32_t kHttpConnectTimeoutMs = 1500;
// Im Direktnetz ist der c64u eine Funkstrecke entfernt - da genuegt 1 s.
constexpr uint32_t kHttpConnectDirectMs  = 1000;
// So oft wird ein fehlgeschlagener Verbindungsaufbau versucht (insgesamt).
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

// MiniJoyC: erst nach mehreren Lesefehlern als offline behandeln
constexpr uint8_t kJoyOfflineThreshold = 6;

// Falls der Stick-Button invertiert reagiert: auf true setzen
constexpr bool kJoyButtonActiveLow = false;

// PowerOff muss innerhalb dieses Zeitfensters ein zweites Mal bestätigt werden
constexpr uint32_t kPowerOffConfirmMs = 2000;

// ------------------------------------------------------------
// I2C-Pins fuer den MiniJoyC
// SDA -> G0
// SCL -> G26
// ------------------------------------------------------------
constexpr int kI2cSdaPin = 0;
constexpr int kI2cSclPin = 26;

// ------------------------------------------------------------
// Unit RFID2 (WS1850S) am Grove-Port HY2.0-4P
//   SDA -> G32   SCL -> G33   (eigener Bus: Wire1)
// Der MiniJoyC bleibt dadurch ungestoert auf Wire (G0/G26).
// ------------------------------------------------------------
constexpr int     kRfidSdaPin = 32;
constexpr int     kRfidSclPin = 33;
constexpr uint8_t kRfidAddr   = 0x28;

// Abstand der Hintergrundabfrage und Sperrzeit, damit dieselbe liegen
// gebliebene Karte nicht dauernd erneut ausgeloest wird.
constexpr uint32_t kRfidPollMs    = 250;
constexpr uint32_t kRfidRepeatMs  = 2500;

// ------------------------------------------------------------
// WLAN-Verwaltung
// ------------------------------------------------------------
constexpr size_t   kWifiProfileMax = 4;         // gespeicherte Netze
constexpr uint32_t kPortalIdleMs   = 300000;    // Portal nach 5 min beenden
constexpr uint32_t kPortalCloseMs  = 2500;      // Nachlauf nach dem Speichern
constexpr uint32_t kWifiCardConnectMs = 8000;   // Wartezeit nach WLAN-Karte

constexpr const char* kPortalSsid    = "C64uRemote-Setup";
constexpr const char* kPortalPass    = "c64ultimate";
constexpr uint8_t     kPortalDnsPort = 53;

// ---------------------------------------------------------------------------
// Direktmodus
//
// Fuer Treffen ohne Router: der StickC spannt selbst ein WLAN auf, und der
// c64u meldet sich dort an. Der c64u kann sich nur ein Netz merken - dort wird
// also einmal SSID und Passwort des Direktnetzes eingetragen.
//
//   StickC  <netz>.1    Accesspoint, verteilt die Adressen per DHCP
//   c64u    <netz>.64   erste Adresse, die der DHCP-Server vergibt
//
// Meldet sich zuerst ein anderes Geraet an (z.B. ein Handy), bekommt es die
// .64 und der c64u die naechste. Dann probiert der Statustest der Reihe nach
// alle angemeldeten Geraete durch, bis sich der c64u meldet.
//
// Ein zweites Geraet (M5Dial, M5Core ...) kann sich ganz normal als WLAN-Client
// im Direktnetz anmelden. Erkennt es die SSID des Direktnetzes, spricht es den
// c64u ebenfalls unter <netz>.64 an - die Heimadresse bleibt dabei erhalten.
// ---------------------------------------------------------------------------
constexpr const char* kDirectSsidDef    = "C64uRemote-Direct";
constexpr const char* kDirectPassDef    = "c64ultimate";
constexpr const char* kDirectNetDef     = "192.168.4";
constexpr const char* kDirectNetAlt     = "192.168.2";   // zweite Wahl im Menue
constexpr uint8_t     kDirectApHost     = 1;
constexpr uint8_t     kDirectC64Host    = 64;
constexpr uint8_t     kDirectChannel    = 6;
constexpr uint8_t     kDirectMaxClients = 8;
constexpr size_t      kDirectCandMax    = 11;    // .64 + bis zu zehn Geraete

// ------------------------------------------------------------
// MiniJoyC I2C-Adresse und Register
// ------------------------------------------------------------
constexpr uint8_t kMiniJoyAddr = 0x54;
constexpr uint8_t kRegJoyX = 0x20;
constexpr uint8_t kRegJoyY = 0x21;
constexpr uint8_t kRegJoyButton = 0x30;
constexpr uint8_t kRegJoyRgbLed = 0x40;

// ------------------------------------------------------------
// Schaltschwellen fuer alle Richtungen MiniJoyC 
// ------------------------------------------------------------
constexpr int kJoyThreshold = 100;

// ------------------------------------------------------------
// Menüeinträge
// ------------------------------------------------------------

// Reihenfolge des Hauptmenues. Die Namen verhindern, dass beim Einfuegen
// eines Eintrags die Auswertung in handleMenuSelect() verrutscht.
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
    "WLAN",
    "Joystick Swap",
    "Status",
    "Settings",
};

// Setup-Liste. Auch hier gibt es Namen statt roher Indizes.
enum SettingsId : uint8_t {
  kSetAutoNfc = 0,
  kSetCardConfirm,     // Abfragezeit der PowerOff-Befehlskarte (NFC-Cmd)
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
  kSetJoystick,        // Portbelegung im c64u (Config "Joystick Swapper")
  kSetFwUpdate,        // Firmware-Update aus dem Internet
  kSetAutoUpdate,      // taeglich im Hintergrund nach neuer Firmware sehen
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
    "Firmware-Update",
    "Update-Suche",
    "Factory Reset",
};
constexpr size_t kDisplayMenuCount = sizeof(kDisplayMenuItems) / sizeof(kDisplayMenuItems[0]);
static_assert(kDisplayMenuCount == static_cast<size_t>(kSetItemCount),
              "kDisplayMenuItems und SettingsId sind aus dem Tritt geraten");
constexpr size_t kMenuCount = sizeof(kMenuItems) / sizeof(kMenuItems[0]);
String otaSettingValue();
void   otaOpenPage(uint32_t now);
// Hinweis "neue Firmware", bis die Update-Seite einmal offen war.
bool   gOtaNotice = false;
String kernalLabel(const String& file);
String     gCfgCardFiles[24];      // .cfg-Dateien aus /Flash/config fuer die Kartenliste
size_t     gCfgCardCount  = 0;
String gOtaNoticeVersion;
static_assert(kMenuCount == static_cast<size_t>(kMenuIdCount),
              "kMenuItems und MenuId sind aus dem Tritt geraten");

// Untermenue NFC / RFID
enum NfcMenuId : uint8_t {
  kNfcRead = 0,        // Karte auflegen und ausfuehren
  kNfcWriteCmd,        // Befehlskarte schreiben
  kNfcWriteWifi,       // WLAN-Zugang auf eine Karte schreiben
  kNfcMenuCount
};

constexpr const char* kNfcMenuItems[kNfcMenuCount] = {
    "Karte lesen",
    "CMD-Karte",
    "WLAN auf Karte",
};

// Untermenue WLAN
enum WifiMenuId : uint8_t {
  kWifiDirect = 0,     // Direktmodus an/aus (eigener Accesspoint)
  kWifiDirectNet,      // Adressbereich des Direktnetzes
  kWifiDirectNum,      // Nummer des Direktnetzes (mehrere Geraete an einem Tisch)
  kWifiFromCard,       // Zugang von einer NFC-Karte lesen
  kWifiPortal,         // Setup-Portal starten
  kWifiSavedList,      // gespeicherte Netze: verbinden
  kWifiToCard,         // aktuellen Zugang auf eine Karte schreiben
  kWifiDeleteOne,      // ein einzelnes Netz verwerfen
  kWifiDeleteAll,      // alle Netze verwerfen
  kWifiMenuCount
};

constexpr const char* kWifiMenuItems[kWifiMenuCount] = {
    "Direktmodus",
    "Direkt-Netz",
    "Direkt-Nr.",
    "Von NFC-Karte",
    "Setup-Portal",
    "Gespeichert",
    "Auf NFC-Karte",
    "Netz loeschen",
    "Alle loeschen",
};

enum class ScreenMode : uint8_t {
  Home,
  Menu,
  CpuMenu,
  Status,
  DisplaySettings,
  NfcMenu,        // Untermenue NFC / RFID
  NfcRead,        // Karte auflegen -> Inhalt ausfuehren
  CmdPick,        // Befehl auswaehlen, der auf die Karte soll
  NfcWrite,       // Karte auflegen -> Text schreiben
  WifiMenu,       // Untermenue WLAN
  WifiCard,       // Karte auflegen -> Zugangsdaten lesen
  WifiSaved,      // gespeicherte Netze
  WifiPortal,     // Setup-Accesspoint laeuft
  WifiDirect,     // Direktmodus: Zugangsdaten fuer den c64u anzeigen
  KernalMenu,
  ConfigMenu,
  CfgAsk,
  CfgBrowse,
  FwUpdate,
  Busy,
};

// Was auf einer Karte stehen kann, wenn es kein Dateipfad ist.
// Auf der Karte steht dann z. B. "CMD:RESET" oder "CMD:CPU=10".
enum class CardCmd : uint8_t {
  None,
  Reset,
  Reboot,
  UltiMenu,
  PowerOff,        // Argument = Bestaetigungszeit in Sekunden, 0 = sofort
  DeviceOff,       // den Stick selbst ausschalten ("CMD:M5OFF")
  CpuSpeed,        // Argument = gewuenschter Wert, z. B. "10"
  JoySwap,         // Argument = Zielwert; ohne Argument wird umgeschaltet
  Kernal,          // Argument = ROM-Datei auf dem c64u, z. B. "JiffyDOS_C64.bin"
  Config,          // Argument = .cfg-Datei auf dem c64u (ohne Pfad: /Flash/config/)
  Direct,          // Argument = Netz (z. B. "192.168.4") oder OFF; ohne = umschalten
};

struct CardCommand {
  CardCmd cmd = CardCmd::None;
  String  arg;                 // PowerOff: Sekunden, CpuSpeed: MHz, JoySwap: Ziel
  bool    hasArg = false;
};

// Kartenfamilie - danach richtet sich, wie gelesen und geschrieben wird.
enum class CardKind : uint8_t { None, Classic, Ultralight };

// Hintergrundabfrage des Lesers auf dem Startbild
enum class AutoNfcMode : uint8_t { Off, Slow, Normal, Fast };

// Ein gespeicherter WLAN-Zugang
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
// Status-/Datenstrukturen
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
  // Anzeige-/Bedienoptionen, die dauerhaft im Flash gespeichert werden.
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

  // Abstand der Hintergrundabfrage des RFID-Lesers
  AutoNfcMode autoNfc = AutoNfcMode::Normal;
  // Wie lange nach einem PowerOff-Kartenbefehl auf die Bestaetigung
  // gewartet wird (Sekunden). Die Karte muss so lange erneut aufgelegt
  // oder eine Taste gedrueckt werden.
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
  bool     rfidReady   = false;          // Leser beim Start gefunden
  String   rfidHint    = "";             // Text auf dem Kartenbildschirm
  String   pendingCardText;              // was beim Schreiben auf die Karte soll
  String   lastCardUid;                  // zuletzt gesehene Karte
  uint32_t lastCardMs  = 0;
  uint32_t lastRfidPollMs = 0;

  // Offene Rueckfrage eines PowerOff-Kartenbefehls
  bool     cardPowerOffPending = false;
  uint32_t cardPowerOffUntilMs = 0;
  String   cardPowerOffUid;

  // ---- WLAN -------------------------------------------------------------
  bool     wifiSavedDelete = false;      // Liste im Loesch-Modus
  bool     portalActive    = false;
  uint32_t portalStartedMs = 0;
  uint32_t portalSavedMs   = 0;
  String   wifiPendingSsid;              // Netz, auf dessen Verbindung wir warten
  uint32_t wifiPendingMs   = 0;

  HomeDemoState home = {};
  JoyState joy = {};
  SettingsState settings = {};
} app;

// ------------------------------------------------------------
// Grafik / Logo
// ------------------------------------------------------------
M5Canvas canvas(&M5.Display);
Preferences prefs;

// RFID2 haengt am zweiten I2C-Bus (Grove-Port). Der Treiber bekommt die
// Instanz in initRfid() zugewiesen.
MFRC522_I2C rfid(kRfidAddr, -1, &Wire1);

// Setup-Portal
WebServer gPortal(80);
DNSServer gPortalDns;

// Gespeicherte Netze und Ziel-Daten (NVS)
WifiProfile gWifiProfiles[kWifiProfileMax];
size_t      gWifiCount = 0;
size_t      gWifiTry   = 0;      // welches Netz als naechstes probiert wird
String      gTargetHost;
// Wake on LAN: WLAN-MAC des c64u ("AA:BB:CC:DD:EE:FF", leer = unbekannt).
// Wird beim Verbinden aus /v1/info gelernt oder kommt aus der wifi.txt.
String      gC64Mac;
bool        gWolMissing      = false;   // c64u zuletzt nicht erreicht
uint32_t    gWolMissingSince = 0;       // seit wann er fehlt
bool        gWolOffered      = false;   // Rueckfrage fuer diesen Ausfall schon gezeigt
bool        gWolAskOpen      = false;   // Rueckfrage "c64u wecken?" steht
bool        gWolAskYes       = true;    // Auswahl in der Rueckfrage
bool        gWolAskArmed     = false;   // Taste nach dem Oeffnen gedrueckt
uint32_t    gWolAskOpenedMs  = 0;
uint32_t    gWolAskUntilMs   = 0;       // schliesst sich von selbst
uint32_t    gWolWakeAtMs     = 0;       // Zeitpunkt des letzten Weckrufs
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
// Hilfsfunktionen String / Config
// ------------------------------------------------------------
String trimCopy(const String& value) {
  String result = value;
  result.trim();
  return result;
}

String configString(const char* value) {
  return trimCopy(value == nullptr ? "" : value);
}

// Die Werte aus build_env.h sind seit der WLAN-Einrichtung im Geraet nur
// noch STARTWERTE: sie gelten so lange, bis zum ersten Mal etwas im NVS
// gespeichert wurde (WLAN-Karte, Setup-Portal).
const String& buildWifiSsid() { static const String v = configString(C64U_WIFI_SSID);     return v; }
const String& buildWifiPass() { static const String v = configString(C64U_WIFI_PASSWORD); return v; }
const String& buildHost()     { static const String v = configString(C64U_TARGET_HOST);   return v; }
const String& buildHostPass() { static const String v = configString(C64U_TARGET_PASSWORD); return v; }

// Direktmodus (siehe kDirectSsidDef). Gespeichert im selben NVS-Namensraum
// wie die WLAN-Profile.
bool   gDirectMode = false;
String gDirectSsid = kDirectSsidDef;
String gDirectPass = kDirectPassDef;
String gDirectNet  = kDirectNetDef;      // die ersten drei Stellen, z.B. "192.168.4"
String gDirectHost;                      // gerade angesprochene Adresse im Direktnetz
bool   gDirectApUp = false;              // Accesspoint des Direktmodus laeuft

String directIp(uint8_t host) { return gDirectNet + "." + String(static_cast<unsigned>(host)); }

// Drei Zahlen 0..255, durch Punkte getrennt - mehr wird nicht geprueft.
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

// Netzname und Signalstaerke der WLAN-Verbindung, hoechstens einmal pro
// Sekunde beim Treiber abgefragt. WiFi.SSID() und WiFi.RSSI() fragen bei
// JEDEM Aufruf den WLAN-Treiber (esp_wifi_sta_get_ap_info). targetHost()
// braucht den Netznamen und wird staendig aufgerufen - das waren tausende
// Treiberanfragen pro Sekunde, die den Funk unnoetig belastet haben.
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

// Als normaler WLAN-Client im Direktnetz eines anderen Geraets angemeldet?
bool onDirectNetAsClient() {
  return !gDirectMode && !gDirectSsid.isEmpty() &&
         WiFi.status() == WL_CONNECTED && staSsid() == gDirectSsid;
}

// Netz nutzbar: im Direktmodus der eigene Accesspoint, sonst die Verbindung
// zum gespeicherten WLAN.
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
// Farben / Grafik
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
// Logo-Cache
//
// Zwei Vollbilder zu je 240*135*2 = 64 kB, nach Moeglichkeit im PSRAM.
// Waehrend des Setup-Portals werden sie freigegeben (Accesspoint und
// Webserver brauchen den internen Heap) und danach wieder angelegt.
// ------------------------------------------------------------
void releaseLogoCache() {
  if (plainLogoPixels != nullptr) { free(plainLogoPixels); plainLogoPixels = nullptr; }
  if (boxedLogoPixels != nullptr) { free(boxedLogoPixels); boxedLogoPixels = nullptr; }
}

// Ein Vollbild anfordern: der ESP32-PICO-V3-02 im StickC Plus2 hat 2 MB
// PSRAM, dort ist der Cache am besten aufgehoben. Ist PSRAM nicht aktiv
// (BOARD_HAS_PSRAM fehlt im Build), wird der interne Speicher genommen.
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
    Serial.printf("logo cache alloc failed (%u Byte je Bild, frei: %u)\n",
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
// Kleine Zustands-Helfer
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

// Vorwärtsdeklarationen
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

// Abfragezeit einer PowerOff-Befehlskarte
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
// Zeit Einstellungen für Statik Logo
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
      applyDisplaySettingChange(now, String("UPDATE-SUCHE ") + (app.settings.autoUpdate ? "ON" : "OFF"));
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
// URL-Encoding / JSON-Helfer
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
// REST-Request
// ------------------------------------------------------------
// ---------------------------------------------------------------------------
// Joystick-Ports des c64u
//
// Gemeint ist hier nicht der MiniJoyC am HAT-Port, sondern die Portbelegung
// im c64u. Einen eigenen "machine:"-Befehl gibt es dafuer in der ReST-API
// nicht: der c64u fuehrt sie als Konfigurationseintrag "Joystick Swapper" in
// der Kategorie "U64 Specific Settings". Gesetzt wird also ueber /v1/configs,
// genau wie die CPU-Stufe. Die Werteliste kommt vom Geraet und heisst je nach
// Firmware "Normal", "Swapped", "WASD Port 1", "WASD Port 2".
// ---------------------------------------------------------------------------

// Kurzform fuer die Karte: "Swapped" -> "SWAPPED", "WASD Port 1" -> "WASD1".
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

// Sucht zu einer Kurzform den Wert, den der c64u erwartet. Ist die Liste noch
// unbekannt, wird die Kurzform unveraendert durchgereicht.
String joyValueFromToken(const String& token) {
  const String want = joyTokenFromValue(token);
  for (size_t i = 0; i < app.joyChoiceCount; ++i) {
    if (joyTokenFromValue(app.joyOptions[i]) == want) return app.joyOptions[i];
  }
  return trimCopy(token);
}

// Kurzer Text fuer Liste und Meldung.
String joyLabelFromToken(const String& token) {
  const String t = joyTokenFromValue(token);
  if (t == "NORMAL")  return "Normal";
  if (t == "SWAPPED") return "Swapped";
  if (t == "WASD")    return "WASD";
  if (t.startsWith("WASD")) return "WASD P" + t.substring(4);
  return trimCopy(token);
}

// ---------------------------------------------------------------------------
// Eigener, schlanker HTTP-Weg zum c64u
// ---------------------------------------------------------------------------
// HTTPClient bzw. WiFiClient warten beim Verbindungsaufbau und beim Lesen
// blockierend. Am Heimnetz kam damit ein Grossteil der Abfragen nie an
// ("connection refused" bzw. "read Timeout"), obwohl der c64u jedem Rechner
// sofort antwortet - der Vortest dagegen, der die Verbindung ohne Warten
// immer wieder nachschaut, bekam JEDES Mal in rund 50 ms seine Antwort.
// Deshalb laufen alle Abfragen jetzt auf diese Art: Verbindung aufbauen und
// Antwort lesen, ohne im Netzwerkstapel zu warten, und die Verbindung erst
// schliessen, wenn der c64u sie selbst beendet hat.
constexpr size_t kRawMaxBody = 16384;

// Baut die Verbindung auf. 0 = steht, sonst HTTPC_ERROR_CONNECTION_REFUSED.
void rfidFieldOff();

int rawOpen(uint32_t connectMs, int* fdOut) {
  rfidFieldOff();   // WLAN braucht die Antenne (siehe rfidHoldCard)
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

// Schickt alles ab. timeoutMs gilt ab dem letzten Fortschritt.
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

// Liest die Antwort, bis der c64u die Verbindung schliesst (bzw. kurz nach
// dem letzten angekuendigten Byte). Liefert den HTTP-Status oder einen
// HTTPC_ERROR_...; body erhaelt den Rumpf (hoechstens maxBody Bytes).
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

// Eine komplette Anfrage: verbinden, senden, Antwort lesen, schliessen.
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

// Kam keine Verbindung zustande, hat der c64u nichts erhalten - ein neuer
// Versuch ist gefahrlos, auch fuer einen PUT. Andere Fehler (z. B. keine
// Antwort mehr) werden nicht wiederholt, weil der Befehl dann womoeglich schon
// ausgefuehrt wurde.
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
// CPU-Speed-Abfrage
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
//  Netz-Konfiguration im internen Speicher (NVS)
// ----------------------------------------------------------------------------
//  Bis zu vier WLAN-Zugaenge plus Adresse und Passwort des c64u. Beim ersten
//  Start (noch nichts gespeichert) kommen die Werte aus build_env.h.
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
  // Direktmodus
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

  // Unbrauchbare Werte des Direktnetzes durch die Vorgaben ersetzen. WPA2
  // verlangt acht bis 63 Zeichen Passwort.
  if (gDirectSsid.isEmpty() || gDirectSsid.length() > 32) gDirectSsid = kDirectSsidDef;
  if (gDirectPass.length() < 8 || gDirectPass.length() > 63) gDirectPass = kDirectPassDef;
  if (!directNetValid(gDirectNet)) gDirectNet = kDirectNetDef;
  gDirectHost = directIp(kDirectC64Host);

  // Noch nie etwas gespeichert -> Startwerte aus build_env.h uebernehmen.
  if (!known && !buildWifiSsid().isEmpty()) {
    gWifiProfiles[0].ssid = buildWifiSsid();
    gWifiProfiles[0].pass = buildWifiPass();
    gWifiCount = 1;
  }
}

// Index eines bereits gespeicherten Netzes, sonst -1
int wifiProfileIndex(const String& ssid) {
  const String needle = trimCopy(ssid);
  for (size_t i = 0; i < gWifiCount; ++i) {
    if (gWifiProfiles[i].ssid.equalsIgnoreCase(needle)) return static_cast<int>(i);
  }
  return -1;
}

// Netz aufnehmen oder aktualisieren. Ist die Liste voll, fliegt der aelteste
// Eintrag raus - die zuletzt benutzten Netze stehen dadurch vorn.
bool wifiAddProfile(const String& ssidRaw, const String& pass, bool store = true) {
  const String ssid = trimCopy(ssidRaw);
  if (ssid.isEmpty()) return false;

  const int existing = wifiProfileIndex(ssid);
  if (existing >= 0) {
    gWifiProfiles[existing].pass = pass;
    // nach vorn holen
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
//  WLAN-Karten
//
//  Auf der Karte steht das gleiche Schema wie in einem WLAN-QR-Code:
//      WIFI:S:MeinNetz;T:WPA;P:geheim;;
//  Sonderzeichen sind mit Backslash geschuetzt. Genau dieses Format
//  schreiben auch M5Dial und Core - eine dort beschriebene Karte laeuft
//  hier unveraendert.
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

// Gegenstueck zu parseWifiText.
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

// Das Netz mit dem besten Empfang nach vorn holen, damit beginWiFi() es
// zuerst probiert. Ohne Treffer bleibt die Reihenfolge wie sie ist.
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
//  Setup-Portal: eigener Accesspoint mit kleiner Weboberflaeche
// ----------------------------------------------------------------------------
//  Waehrend das Portal laeuft, werden die beiden Logo-Caches freigegeben:
//  Accesspoint und Webserver brauchen den internen Heap. Beim Beenden legt
//  ensureLogoCache() sie wieder an.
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
  String page = F("<!doctype html><html lang=\"de\"><head><meta charset=\"utf-8\">"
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

  page += F("<label>WLAN-Name (SSID)</label><input name=\"ssid\" maxlength=\"32\" value=\"");
  page += htmlEscape(gWifiCount > 0 ? gWifiProfiles[0].ssid : String());
  page += F("\">");
  page += F("<label>WLAN-Passwort</label><input name=\"pass\" type=\"password\" maxlength=\"63\" value=\"\">");
  page += F("<label>Adresse des c64u</label><input name=\"host\" maxlength=\"40\" value=\"");
  page += htmlEscape(gTargetHost);
  page += F("\">");
  page += F("<label>Passwort des c64u (falls gesetzt)</label><input name=\"hostpw\" type=\"password\" maxlength=\"40\" value=\"\">");
  page += F("<button type=\"submit\">Speichern</button></form>");
  page += F("<p class=\"note\">Leer gelassene Passwortfelder lassen den bisherigen "
            "Wert unveraendert. Nach dem Speichern schaltet der Stick den "
            "Accesspoint ab und verbindet sich mit dem neuen Netz.</p>"
            "</body></html>");

  gPortal.send(200, "text/html; charset=utf-8", page);
}

void portalSendSaved(const String& ssid) {
  String page = F("<!doctype html><html lang=\"de\"><head><meta charset=\"utf-8\">"
                  "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
                  "<title>Gespeichert</title><style>"
                  "body{background:#0b1020;color:#dce6f8;font-family:system-ui,sans-serif;margin:0;padding:18px}"
                  "h1{font-size:20px}p{max-width:420px;color:#9cbee4}"
                  "</style></head><body><h1>Gespeichert</h1><p>");
  page += htmlEscape(ssid.isEmpty() ? String("Einstellungen uebernommen.")
                                    : ("Der Stick verbindet sich jetzt mit \"" + ssid + "\"."));
  page += F("</p><p>Diese Seite kann geschlossen werden - der Accesspoint "
            "schaltet sich gleich ab.</p></body></html>");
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
    // Leeres Passwortfeld: bekanntes Netz behaelt sein Passwort.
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

  releaseLogoCache();          // Heap fuer AP + Webserver freimachen

  WiFi.disconnect(true, false);
  gDirectApUp = false;         // ein laufender Direkt-AP wird ersetzt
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
  gWifiTry = 0;                 // zuletzt gespeichertes Netz zuerst
  app.lastWiFiAttemptMs = 0;
  beginWiFi(now);
}

void servicePortal(uint32_t now) {
  if (!app.portalActive) return;

  gPortalDns.processNextRequest();
  gPortal.handleClient();

  // Nach dem Speichern kurz nachlaufen lassen, damit die Antwortseite
  // noch beim Browser ankommt.
  if (app.portalSavedMs != 0 && now - app.portalSavedMs >= kPortalCloseMs) {
    stopPortal(now);
    setModal("WLAN GESPEICHERT", rgb565(110, 230, 170), now, 1600);
    setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }

  if (now - app.portalStartedMs >= kPortalIdleMs) {
    stopPortal(now);
    setModal("PORTAL BEENDET", rgb565(255, 170, 84), now, 1600);
    setScreenMode(ScreenMode::WifiMenu, now);
  }
}

// ============================================================================
//  NFC-Karten  (Unit RFID2 / WS1850S am Grove-Port)
// ----------------------------------------------------------------------------
//  Das Kartenformat ist identisch zu M5Dial und M5Stack Core: ein ganz
//  gewoehnlicher NDEF-Textrecord. Unterstuetzt werden
//
//    A) NTAG213/215/216 und MIFARE Ultralight (SAK 0x00, 4 Byte je Seite,
//       kein Schluessel): NDEF-TLV ab Seite 4. Die Seiten 0..3 (UID, Lock,
//       Capability Container) bleiben unangetastet.
//
//    B) MIFARE Classic 1K/4K/Mini (16 Byte je Block): NDEF-TLV in den
//       Datenbloecken ab Block 4, Sektor-Trailer werden uebersprungen.
//       Authentifiziert wird erst mit dem NDEF-Schluessel D3F7D3F7D3F7,
//       ersatzweise mit dem Werksschluessel FFFFFFFFFFFF. Trailer und MAD
//       werden nie beschrieben - eine Karte kann so nicht unbrauchbar
//       werden.
//
//  Beim Lesen wird zusaetzlich das alte Rohformat "C64UPATH" erkannt, damit
//  bereits beschriebene Karten weiter funktionieren.
// ============================================================================
constexpr size_t  kMaxTextLen  = 246;   // wie TeensyROM
constexpr size_t  kNdefBufSize = 288;   // TLV + Record + Text + Reserve
constexpr uint8_t kUlDataPage  = 4;     // NDEF beginnt auf Seite 4
constexpr uint8_t kMagic[8]    = {'C', '6', '4', 'U', 'P', 'A', 'T', 'H'};

MFRC522_I2C::MIFARE_Key kKeyNdef    = {{0xD3, 0xF7, 0xD3, 0xF7, 0xD3, 0xF7}};
MFRC522_I2C::MIFARE_Key kKeyFactory = {{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF}};
bool gClassicNdefFormatted = false;     // Ergebnis der letzten Authentifizierung
bool gClassicTryNdefFirst  = true;      // pro Karte zurueckgesetzt

uint8_t trailerForBlock(uint8_t block) { return static_cast<uint8_t>((block / 4) * 4 + 3); }

// Linearer Index -> Datenblock, Sektor-Trailer werden ausgelassen.
// 0->4, 1->5, 2->6, 3->8, 4->9, 5->10, 6->12 ...
uint8_t classicDataBlock(size_t index) {
  const size_t sector = 1 + index / 3;
  return static_cast<uint8_t>(sector * 4 + (index % 3));
}

// Nach einem fehlgeschlagenen Auth ist die Karte im HALT-Zustand und
// antwortet nur noch auf WUPA. Deshalb gezielt aufwecken und neu auswaehlen.
bool reselectCard() {
  uint8_t atqa[2];
  uint8_t size = sizeof(atqa);
  if (rfid.PICC_WakeupA(atqa, &size) != MFRC522_I2C::STATUS_OK) return false;
  return rfid.PICC_Select(&(rfid.uid), 0) == MFRC522_I2C::STATUS_OK;
}

bool classicAuth(uint8_t block) {
  const uint8_t trailer = trailerForBlock(block);

  // Den zuletzt erfolgreichen Schluessel zuerst probieren, sonst kostet jeder
  // Block einen unnoetigen Fehlversuch samt Neuauswahl.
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
// Funkfeld des NFC-Lesers nur bei Bedarf
//
// Der Treiber laesst das 13,56-MHz-Feld nach dem Start dauerhaft an. Beim
// M5Dial, dessen Leser direkt neben der WLAN-Antenne sitzt, hat das den
// WLAN-Empfang spuerbar gestoert. Hier sitzt der Leser zwar weiter weg, das
// Feld ist trotzdem nur fuer die eigentliche Probe an und nur so lange eine
// Karte bearbeitet wird - das spart ausserdem Strom.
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

bool gRfidHold = false;   // bearbeitete Karte liegt noch auf, Feld bleibt an
bool rfidHeldCardGone();

bool cardPresent() {
  if (!rfidHeldCardGone()) return false;
  rfidFieldOn();
  const bool found = rfid.PICC_IsNewCardPresent() && rfid.PICC_ReadCardSerial();
  if (found) gClassicTryNdefFirst = true;   // bei jeder neuen Karte neu ermitteln
  else       rfidFieldOff();
  return found;
}

// ---------------------------------------------------------------------------
// Schnelle Anwesenheitsprobe fuer die Hintergrundabfrage
//
// Liegt keine Karte auf, wartet der MFRC522 nach dem REQA-Kommando, bis sein
// interner Timer ablaeuft - PCD_Init() stellt dafuer 0x03E8 = 1000 Schritte
// zu je 25 us ein, also 25 ms. Genau so lange haengt sonst die Hauptschleife.
// Eine Karte antwortet weit schneller, fuer die reine Probe genuegen 2 ms.
// ---------------------------------------------------------------------------
uint16_t gRfidTimerReload = 0x03E8;         // in initRfid() vom Chip gelesen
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
  setRfidTimerReload(gRfidTimerReload);     // vor der Auswahl zurueckstellen
  if (!present || !rfid.PICC_ReadCardSerial()) {
    rfidFieldOff();
    return false;
  }
  gClassicTryNdefFirst = true;
  return true;
}

// ---------------------------------------------------------------------------
// Bearbeitete Karte festhalten
//
// Eine Karte soll nur einmal ausgefuehrt bzw. beschrieben werden, solange sie
// aufliegt. Das Funkfeld soll aber trotzdem aus sein: Laut M5Stack teilen sich
// beim M5Dial RFID und WLAN die Antenne, und das WLAN ist blockiert, solange
// das RFID-Feld an ist. Nach dem Ausschalten wacht eine liegen gebliebene
// Karte beim naechsten Einschalten frisch auf - deshalb merkt sich die
// Firmware ihre UID. Bei jeder Abfrage geht das Feld kurz an; meldet sich
// dieselbe Karte, passiert nichts und das Feld geht sofort wieder aus. Erst
// wenn sie zweimal in Folge fehlt oder eine andere Karte aufliegt, ist der
// Weg fuer die naechste frei.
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
  // Erst nach zwei Fehlanzeigen in Folge gilt die Karte als weg.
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
  // NTAG213/215/216 und Ultralight melden sich alle mit SAK 0x00
  if (type == MFRC522_I2C::PICC_TYPE_MIFARE_UL) return CardKind::Ultralight;
  return CardKind::None;
}

const char* cardKindLabel(CardKind kind) {
  switch (kind) {
    case CardKind::Classic:    return "MIFARE Classic";
    case CardKind::Ultralight: return "NTAG / Ultralight";
    default:                   return "unbekannt";
  }
}

// ---- Ultralight / NTAG: 4 Byte pro Seite ----------------------------------
// MIFARE_Read liefert immer 16 Byte, also vier Seiten auf einmal.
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

// ---- Zugriff auf den NDEF-Datenbereich, 16 Byte am Stueck ------------------
bool cardReadChunk(CardKind kind, size_t chunk, uint8_t* out16) {
  if (kind == CardKind::Classic) return rfidReadBlock(classicDataBlock(chunk), out16);
  return ulRead16(static_cast<uint8_t>(kUlDataPage + chunk * 4), out16);
}

bool cardWriteChunk(CardKind kind, size_t chunk, const uint8_t* data16) {
  if (kind == CardKind::Classic) return rfidWriteBlock(classicDataBlock(chunk), data16);
  return ulWrite16(static_cast<uint8_t>(kUlDataPage + chunk * 4), data16);
}

// ---------------------------------------------------------------------------
// NDEF: ein einzelner Text-Record (Well Known, UTF-8, Sprache "en")
//
//   TLV      : 03 <len> ... FE
//   Record   : D1 01 <plen> 54 | 02 'e' 'n' | <text>
//              D1 = MB|ME|SR|TNF=1 (Well Known), 54 = 'T'
// ---------------------------------------------------------------------------
size_t buildNdefText(const String& text, uint8_t* out, size_t cap) {
  const size_t textLen    = text.length();
  const size_t payloadLen = 3 + textLen;          // Status + "en" + Text
  const size_t recordLen  = 4 + payloadLen;       // Header + Typlaenge + Laenge + Typ
  const size_t total      = 2 + recordLen + 1;    // TLV-Kopf + Record + Terminator
  if (payloadLen > 255 || total > cap) return 0;

  size_t i = 0;
  out[i++] = 0x03;                                       // TLV: NDEF-Nachricht
  out[i++] = static_cast<uint8_t>(recordLen);
  out[i++] = 0xD1;                                       // MB|ME|SR|TNF=Well Known
  out[i++] = 0x01;                                       // Typlaenge
  out[i++] = static_cast<uint8_t>(payloadLen);
  out[i++] = 'T';                                        // Typ "Text"
  out[i++] = 0x02;                                       // UTF-8, Sprachcode 2 Zeichen
  out[i++] = 'e';
  out[i++] = 'n';
  for (size_t k = 0; k < textLen; ++k) out[i++] = static_cast<uint8_t>(text[k]);
  out[i++] = 0xFE;                                       // TLV: Ende

  // Auf ein Vielfaches von 16 auffuellen, damit ganze Bloecke geschrieben werden
  while (i % 16 != 0 && i < cap) out[i++] = 0x00;
  return i;
}

// Sucht im Datenstrom den ersten Text-Record und gibt seinen Inhalt zurueck.
bool parseNdefText(const uint8_t* data, size_t len, String* out) {
  size_t i = 0;

  // TLV-Kette abklappern, bis die NDEF-Nachricht kommt
  size_t msgStart = 0;
  size_t msgLen   = 0;
  while (i < len) {
    const uint8_t tag = data[i++];
    if (tag == 0x00) continue;                     // NULL-TLV
    if (tag == 0xFE) return false;                 // Ende ohne Nachricht
    if (i >= len) return false;

    size_t tlvLen = data[i++];
    if (tlvLen == 0xFF) {                          // 3-Byte-Laenge
      if (i + 1 >= len) return false;
      tlvLen = (static_cast<size_t>(data[i]) << 8) | data[i + 1];
      i += 2;
    }
    if (tag == 0x03) { msgStart = i; msgLen = tlvLen; break; }
    i += tlvLen;                                   // anderes TLV ueberspringen
  }
  if (msgLen == 0 || msgStart + msgLen > len) return false;

  // Records der Nachricht durchgehen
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

    // Manche Schreiber tragen eine falsche Payload-Laenge ein. Beim letzten
    // Record (ME-Flag) hat deshalb die TLV-Laenge Vorrang.
    if ((header & 0x40) != 0 && payloadPos < end) {
      const size_t fromTlv = end - payloadPos;
      if (fromTlv != payloadLen) payloadLen = fromTlv;
    }
    if (payloadPos + payloadLen > len) {
      if (payloadPos >= len) return false;
      payloadLen = len - payloadPos;          // lieber kuerzen als aufgeben
    }

    // Well Known "T" = Text-Record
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
          if (b == 0x00 || b == 0xFE) break;   // Fuellbytes / TLV-Ende
          text += static_cast<char>(b);
        }
        *out = text;
        return true;
      }
    }

    p = payloadPos + payloadLen;
    if ((header & 0x40) != 0) break;               // ME: letzter Record
  }
  return false;
}

// ---------------------------------------------------------------------------
// Karteninhalt lesen: erst NDEF, ersatzweise das alte Rohformat "C64UPATH"
// ---------------------------------------------------------------------------
struct CardContent {
  bool   ok       = false;
  bool   isNdef   = false;
  bool   isLegacy = false;
  String text;                 // Rohtext von der Karte
  String error;
};

CardContent readCardContent(CardKind kind) {
  CardContent result;
  if (kind == CardKind::None) {
    result.error = "Kartentyp nicht unterstuetzt";
    return result;
  }

  static uint8_t buffer[kNdefBufSize];
  memset(buffer, 0, sizeof(buffer));

  if (!cardReadChunk(kind, 0, buffer)) {
    result.error = (kind == CardKind::Classic) ? "Block 4 nicht lesbar (Schluessel?)"
                                               : "Seite 4 nicht lesbar";
    return result;
  }
  cardReadChunk(kind, 1, buffer + 16);

  // Altes Rohformat?
  if (memcmp(buffer, kMagic, sizeof(kMagic)) == 0) {
    const uint8_t len = buffer[9];
    if (len == 0 || len > 128) {
      result.error = "Laenge ungueltig";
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
        result.error = "Lesefehler (Altformat)";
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

  // NDEF: Laenge aus dem TLV holen und nur so viel nachladen wie noetig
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

  result.error = (buffer[0] == 0x03) ? "NDEF ohne Text-Record" : "kein NDEF-Text";
  return result;
}

// ---------------------------------------------------------------------------
// Karte beschreiben: immer als NDEF-Text-Record
// ---------------------------------------------------------------------------
bool writeCardText(CardKind kind, const String& text, String* errorOut) {
  if (kind == CardKind::None) {
    if (errorOut) *errorOut = "Kartentyp nicht unterstuetzt";
    return false;
  }
  if (text.isEmpty() || text.length() > kMaxTextLen) {
    if (errorOut) *errorOut = "Text zu lang (max " + String(kMaxTextLen) + ")";
    return false;
  }

  static uint8_t buffer[kNdefBufSize];
  const size_t total = buildNdefText(text, buffer, sizeof(buffer));
  if (total == 0) {
    if (errorOut) *errorOut = "NDEF passt nicht";
    return false;
  }

  const size_t chunks = total / 16;
  for (size_t chunk = 0; chunk < chunks; ++chunk) {
    if (!cardWriteChunk(kind, chunk, buffer + chunk * 16)) {
      if (errorOut) {
        *errorOut = (chunk == 0) ? "Karte nicht beschreibbar"
                                 : "Karte zu klein ab Block " + String(chunk);
      }
      return false;
    }
  }

  // Kontrolle: zurueklesen und vergleichen
  const CardContent check = readCardContent(kind);
  if (!check.ok || check.text != text) {
    if (errorOut) *errorOut = check.ok ? "Kontrolle abweichend" : check.error;
    return false;
  }
  return true;
}

// ---------------------------------------------------------------------------
// Geraet selbst ausschalten (Befehlskarte CMD:M5OFF)
//
// M5.Power.powerOff() schaltet am Akku ganz ab. Haengt USB dran, laeuft der
// ESP32 weiter - M5Unified legt ihn dann in den Tiefschlaf, ein Druck auf die
// Einschalt- bzw. Reset-Taste startet neu.
// ---------------------------------------------------------------------------
constexpr uint32_t kDeviceOffBootGuardMs = 8000;

void shutdownDevice() {
  M5.Display.fillScreen(TFT_BLACK);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(rgb565(255, 170, 84), TFT_BLACK);
  M5.Display.setTextSize(3);
  M5.Display.drawString("AUS", M5.Display.width() / 2, M5.Display.height() / 2);
  delay(600);
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  delay(100);
  M5.Power.powerOff();
}

// ---------------------------------------------------------------------------
// Befehlskarten
//
//     CMD:RESET
//     CMD:REBOOT
//     CMD:MENU
//     CMD:POWEROFF=0      sofort ausschalten
//     CMD:POWEROFF=8      nachfragen, 8 s Zeit fuer die Bestaetigung
//     CMD:POWEROFF        nachfragen mit der am Geraet eingestellten Zeit
//     CMD:M5OFF           den Stick selbst ausschalten
//     CMD:KERNAL=JiffyDOS_C64.bin  Kernal wechseln (dauerhaft, Neustart)
//     CMD:CFG=JiffyDos601.cfg      Konfiguration vom c64u laden (dauerhaft, Neustart)
//     CMD:CPU=10          CPU auf 10 MHz stellen
//     CMD:JOY             Joystickports umschalten (Normal <-> Swapped)
//     CMD:JOY=SWAPPED     Ports fest setzen; auch NORMAL, WASD1, WASD2
//     CMD:DIRECT=192.168.4  Direktmodus mit diesem Netz einschalten
//     CMD:DIRECT=OFF      Direktmodus aus, zurueck ins gespeicherte WLAN
//     CMD:DIRECT          Direktmodus umschalten
//
// Gross-/Kleinschreibung und Leerzeichen sind egal. Dasselbe Format benutzen
// M5Dial und Core - eine Karte laeuft an allen Geraeten.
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

// Bestaetigungszeit eines PowerOff-Befehls in Sekunden.
// Ohne Argument gilt die Geraeteeinstellung, 0 bedeutet "ohne Nachfrage".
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
      return sec == 0 ? String("PowerOff direkt")
                      : ("PowerOff, " + String(sec) + "s Abfrage");
    }
    case CardCmd::DeviceOff: return "Stick Power Off";
    case CardCmd::CpuSpeed: return "CPU " + c.arg + " MHz";
    case CardCmd::JoySwap:  return (c.hasArg && !c.arg.isEmpty())
                                   ? ("Joystick " + joyLabelFromToken(c.arg))
                                   : String("Joystick tauschen");
    case CardCmd::Kernal:   return "Kernal " + kernalLabel(c.arg);
    case CardCmd::Config:   return "Config " + c.arg;
    case CardCmd::Direct: {
      String a = c.arg;
      a.toUpperCase();
      if (!c.hasArg)   return "Direktmodus an/aus";
      if (a == "OFF")  return "Direktmodus aus";
      return "Direktmodus " + c.arg + ".x";
    }
    default:                return "?";
  }
}

// ---- Auswahlliste zum Beschreiben einer Karte -----------------------------
// Feste Befehle zuerst, danach die Joystickwerte und die CPU-Stufen, die
// der c64u anbietet.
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
    case 6: c.cmd = CardCmd::JoySwap; return c;   // umschalten, ohne Argument
    // Direktmodus: zuerst das gerade eingestellte Netz, dann das andere der
    // beiden ueblichen, zuletzt "aus".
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

// Kuerzel rechts neben dem Listeneintrag.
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
// WLAN
// ------------------------------------------------------------
// Verbindet mit dem naechsten gespeicherten Netz. Bei mehreren Eintraegen
// wird bei jedem Versuch weitergeschaltet, bis eines antwortet.
void startDirectAp(uint32_t now);

void beginWiFi(uint32_t now) {
  if (gDirectMode) { startDirectAp(now); return; }
  if (!hasWiFiConfig()) return;
  if (gWifiTry >= gWifiCount) gWifiTry = 0;

  const WifiProfile& profile = gWifiProfiles[gWifiTry];

  // Waehrend das Setup-Portal laeuft, bleibt der Accesspoint bestehen.
  if (!app.portalActive) WiFi.mode(WIFI_STA);
  WiFi.persistent(false);
  WiFi.setAutoReconnect(true);
  WiFi.setSleep(false);                  // kein Modem-Sleep, sonst zaehe Antworten
  WiFi.begin(profile.ssid.c_str(), profile.pass.c_str());
  app.lastWiFiAttemptMs = now;

  if (gWifiCount > 1) gWifiTry = (gWifiTry + 1) % gWifiCount;
}

// Merkt sich, mit welchem Netz die Verbindung zustande kam. Nach einem
// Aussetzer wird dann zuerst wieder dieses versucht statt blind das naechste.
// Sind zwei Netze gespeichert und nur eines ist erreichbar, kostet das sonst
// jedes zweite Mal einen kompletten Wiederholungstakt.
bool gWifiNoted = false;

// ---------------------------------------------------------------------------
// Direktmodus: eigener Accesspoint
// ---------------------------------------------------------------------------
// Wie beim Setup-Portal ohne Station-Teil: eine aktive STA wuerde im
// Hintergrund nach dem Heimnetz suchen, dabei den Kanal wechseln und den c64u
// immer wieder aus dem Netz werfen.
// Nummer des Direktnetzes. Mehrere Geraete im Direktmodus an einem Tisch
// brauchen verschiedene Netznamen, sonst bucht sich ein c64u womoeglich beim
// falschen ein: "C64uRemote-Direct-1" bis "-9". Ohne Nummer bleibt der alte
// Name. Die Nummer steckt nur im Netznamen (gDirectSsid), ein ueber
// /wifi.txt frei gesetzter Name gilt als "frei" (-1).
int directNumFromSsid(const String& ssid) {
  if (ssid == kDirectSsidDef) return 0;
  const String prefix = String(kDirectSsidDef) + "-";
  if (ssid.length() == prefix.length() + 1 && ssid.startsWith(prefix)) {
    const char c = ssid[ssid.length() - 1];
    if (c >= '1' && c <= '9') return c - '0';
  }
  return -1;
}

// Funkkanal: ohne Nummer wie bisher 6, mit Nummer reihum 1, 6, 11 - die drei
// Kanaele im 2,4-GHz-Band, die sich nicht ueberlappen.
uint8_t directChannel() {
  const int num = directNumFromSsid(gDirectSsid);
  if (num <= 0) return kDirectChannel;
  static const uint8_t kChannels[3] = {1, 6, 11};
  return kChannels[(num - 1) % 3];
}

void startDirectAp(uint32_t now) {
  app.lastWiFiAttemptMs = now;
  if (app.portalActive) return;          // Portal hat Vorrang, danach geht es hier weiter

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
  // Erst den AP starten, dann die Adressen setzen. Andersherum bleibt je nach
  // Core-Version die Vorgabe 192.168.4.1 stehen - beim Setup-Portal faellt das
  // nicht auf, weil es genau diese Adresse benutzt.
  gDirectApUp = WiFi.softAP(gDirectSsid.c_str(), gDirectPass.c_str(), directChannel(),
                            0 /*sichtbar*/, kDirectMaxClients);
  delay(100);
  // Der DHCP-Server vergibt ab <netz>.64 - wer zuerst kommt, bekommt die .64.
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0), leaseStart);
  delay(60);

  gDirectHost = directIp(kDirectC64Host);
  Serial.printf("Direktmodus %s: SSID %s, IP %s, c64u %s\n",
                gDirectApUp ? "aktiv" : "FEHLER", gDirectSsid.c_str(),
                WiFi.softAPIP().toString().c_str(), gDirectHost.c_str());
}

void stopDirectAp() {
  if (!gDirectApUp) return;
  WiFi.softAPdisconnect(true);
  gDirectApUp = false;
}

// Adressen aller Geraete, die gerade am Accesspoint angemeldet sind.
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

// Der c64u antwortet nicht unter der gerade versuchten Adresse: die naechste
// in Frage kommende nehmen. Reihenfolge: erst <netz>.64, dann alle
// angemeldeten Geraete. Nach der letzten geht es wieder vorne los.
//
// Hat der c64u unter der aktuellen Adresse schon einmal geantwortet, wird erst
// beim zweiten Fehlschlag in Folge gewechselt - er weist gelegentlich von sich
// aus ab (siehe sendApiRequest), das soll nicht gleich zum Adresswechsel fuehren.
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

// Wie staSsid(): die Zahl der Stationen hoechstens alle 500 ms beim Treiber
// erfragen - serviceWiFi() braucht sie in jedem Schleifendurchlauf.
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

// Nach dem Anmelden eines Geraets braucht der c64u ein paar Sekunden fuer
// DHCP und seinen HTTP-Server - der erste Test kommt dann oft zu frueh. Statt
// erst nach kConnectionProbeMs noch einmal zu fragen, wird einige Male kurz
// hintereinander nachgesehen, auf jeder Seite, bis er antwortet.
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

// Hat sich das letzte Geraet abgemeldet, den DHCP-Server neu starten. Er
// vergibt Adressen ueber einen Zeiger, der nur vorwaerts laeuft: Gibt der c64u
// beim Abmelden seine Adresse frei oder fragt beim Wiederkommen nach der alten,
// verliert der Server den Eintrag und nimmt die naechste (.65, .66 ...). Ein
// Neustart leert die Tabelle und stellt den Zeiger wieder auf <netz>.64.
// Nur ohne angemeldete Geraete - sonst koennte eine Adresse doppelt vergeben
// werden, weil der Server die bestehenden Zuteilungen vergisst.
void directRestartDhcp() {
  IPAddress apIp;
  IPAddress leaseStart;
  apIp.fromString(directIp(kDirectApHost));
  leaseStart.fromString(directIp(kDirectC64Host));
  WiFi.softAPConfig(apIp, apIp, IPAddress(255, 255, 255, 0), leaseStart);
  gDirectHost = directIp(kDirectC64Host);
  Serial.println("Direktmodus: alle Geraete abgemeldet, DHCP beginnt wieder bei .64");
}

void probeAbort();
// ---------------------------------------------------------------------------
// Direktmodus umschalten
// ---------------------------------------------------------------------------
// Alles, was zur alten Verbindung gehoert (Statustest, gefundene Adresse,
// CPU-Wert), wird verworfen - danach wird frisch geprueft.
void resetDirectState() {
  probeAbort();
  app.connection            = ConnectionState();
  app.lastConnectionProbeMs = 0;
  app.currentCpuValue       = "Unknown";
  gDirectConfirmed          = "";
  gDirectMisses             = 0;
  gDirectHost               = directIp(kDirectC64Host);
}

// reconnect = false: der Aufrufer verbindet anschliessend selbst (z.B. mit
// einem gerade gewaehlten Netz).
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
  if (reconnect && !app.portalActive) beginWiFi(now);   // startet den AP bzw. verbindet ins WLAN
}

// Neuer Adressbereich. Laeuft der Direktmodus, startet der AP gleich neu -
// der c64u meldet sich dann von selbst wieder an.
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

// Neue Netznummer (0 = ohne Nummer). Laeuft der Direktmodus, startet der AP
// mit neuem Namen und Kanal gleich neu.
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
  if (app.portalActive) return;          // Portal hat Vorrang
  if (gDirectMode) {
    // Ist der Accesspoint weg (Start fehlgeschlagen oder von aussen beendet),
    // im normalen Wiederholungstakt neu starten.
    if ((!gDirectApUp || WiFi.getMode() != WIFI_AP) &&
        (app.lastWiFiAttemptMs == 0 || now - app.lastWiFiAttemptMs >= kWiFiRetryMs)) {
      startDirectAp(now);
    }
    // Letztes Geraet weg: DHCP zuruecksetzen, damit der c64u wieder die .64 bekommt.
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

// Aktualisiert den bekannten Verbindungsstatus im Hintergrund in groben Abstaenden.
// Dadurch kann die RGB-LED den echten Gesamtstatus anzeigen, ohne dass jedes Mal
// manuell auf der Statusseite nachgesehen werden muss.
// ---------------------------------------------------------------------------
// Nicht blockierender Vortest (wie beim M5Dial)
//
// Ist der c64u aus oder nicht im Netz, wartet jeder HTTP-Aufruf bis zum Ablauf
// der Verbindungsfrist (bis zu drei Versuche) - so lange steht die Schleife,
// und Tasten und Bild reagieren nicht. Solange der c64u als nicht erreichbar
// gilt, klopft der regelmaessige Statustest deshalb zuerst mit einem nicht
// blockierenden TCP-Aufbau an Port 80 an. Die Schleife laeuft dabei weiter;
// erst wenn sich der c64u meldet, folgt die eigentliche HTTP-Abfrage.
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
  // Nur mit einer reinen IP-Adresse - ein Hostname braeuchte eine blockierende
  // Namensaufloesung, dann wie bisher direkt per HTTP fragen.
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

// Schaut ohne zu warten nach, wie weit der Vortest ist. Er schickt eine
// vollstaendige Anfrage und liest die Antwort bis zum Ende: Der HTTP-Server
// im c64u bedient nur eine Verbindung zur Zeit, eine halb offene Verbindung
// soll ihn nicht aufhalten.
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
      // ECONNREFUSED: der c64u ist da und hat nur gerade abgewiesen.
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
    break;   // 0 = c64u hat geschlossen, sonst Fehler oder Frist abgelaufen
  }
  probeAbort();
  // Die Verbindung stand - der c64u ist da. Den Rest klaert der normale Weg.
  return ProbeState::Answered;
}

// ===========================================================================
//  Wake on LAN
// ===========================================================================
// Ab c64u-Firmware 1.2 laesst sich der c64u ueber WLAN wecken (Einstellung
// "Wake on LAN" in der Gruppe Power Settings). Geweckt wird per Magic Packet
// an die WLAN-MAC - nicht an die IP-Adresse. Die MAC meldet der c64u unter
// /v1/info als "wifi_mac"; sie wird beim Verbinden gelernt und gespeichert.
// Fehlt der c64u eine Weile, oeffnet sich die Rueckfrage "c64u wecken?" mit
// NEIN/JA (B oder Joystick waehlt, Power-Taste oder Joystick-Knopf bestaetigt,
// A = NEIN) - einmal pro Ausfall. Der Menuepunkt PowerOff heisst dann Wecken;
// er und Joystick runter auf dem Startbild oeffnen dieselbe Rueckfrage.
// Im Direktmodus geht der Weckruf an das eigene Funknetz; gefragt wird dort
// nur, wenn ein Geraet angemeldet ist (der schlafende c64u).
const uint16_t kWolColOk   = rgb565(110, 230, 170);
const uint16_t kWolColWarn = rgb565(255, 170, 84);
const uint16_t kWolColErr  = rgb565(255, 120, 96);
constexpr uint32_t kWolAskDelayMs  = 5000;    // so lange muss der c64u fehlen
constexpr uint32_t kWolAskDirectMs = 15000;   // Direktmodus: Zeit nach der Anmeldung
constexpr uint32_t kWolAskMs       = 20000;   // Rueckfrage schliesst sich (= NEIN)
// Nach dem Weckruf so oft nachsehen, ob der c64u da ist (ms nach dem Senden)
constexpr uint32_t kWolRecheckMs[] = {4000, 8000, 13000, 20000, 30000, 45000};
constexpr uint8_t  kWolRecheckCount = sizeof(kWolRecheckMs) / sizeof(kWolRecheckMs[0]);
// Der Weckruf wird 30 s lang alle 0,7 s wiederholt (ms nach dem ersten
// Senden). Ein schlafender c64u hoert nur in Abstaenden ins WLAN; ein
// einzelnes Paketbuendel geht dann leicht verloren. Sobald er antwortet,
// hoert das Wiederholen auf.
constexpr uint32_t kWolRepeatEveryMs = 700;
constexpr uint32_t kWolRepeatForMs   = 30000;
uint32_t gWolLastRepeatMs = 0;
// JA bestaetigt, aber das WLAN steht noch nicht (z. B. direkt nach dem
// Einschalten): Der Weckruf geht raus, sobald die Verbindung da ist.
bool     gWolWakePending   = false;
uint32_t gWolPendingSince  = 0;
constexpr uint32_t kWolPendingMaxMs = 60000;   // danach aufgeben

int hexNibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Liest 12 Hex-Ziffern, Trenner (: - . Leerzeichen) sind egal.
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

// Neu zeichnen, wenn sich die Rueckfrage aendert bzw. der c64u kommt oder geht.
void wolAskRedraw()      { app.home.frameDirty = true; }
void wolMissingChanged() { app.home.frameDirty = true; }

bool wolAvailable() {
  return netReady() && configReady() && !gC64Mac.isEmpty();
}

// Rueckfrage und WECKEN gibt es schon, bevor das WLAN steht - gesendet wird
// dann, sobald es da ist (gWolWakePending).
bool wolCanAsk() { return configReady() && !gC64Mac.isEmpty(); }

// Solange der c64u fehlt oder (noch) nicht erreichbar ist - auch direkt nach
// dem Einschalten -, weckt Power statt auszuschalten.
bool wolTileWakes() { return wolCanAsk() && (gWolMissing || !app.connection.targetReachable); }

// Die Rueckfrage erscheint nur auf dem Startbild und im Menue.
bool wolAskScreen() {
  return app.screen == ScreenMode::Home || app.screen == ScreenMode::Menu;
}

// Im Direktmodus erst fragen, wenn ein Geraet am eigenen Accesspoint
// angemeldet ist und trotzdem eine Weile kein c64u antwortet - ein frisch
// startender c64u braucht erst DHCP und seinen HTTP-Server.
bool wolDirectReady(uint32_t now) {
  static uint32_t stationSince = 0;
  if (!gDirectMode) { stationSince = 0; return true; }
  if (directStationCount() == 0) { stationSince = 0; return false; }
  if (stationSince == 0) stationSince = now | 1u;
  return now - stationSince >= kWolAskDirectMs;
}

// Magic Packet: 6x FF, dann 16x die MAC. Geht als Broadcast ins eigene Netz
// (Port 9 und 7), dreimal - UDP kommt nicht immer an. Im Direktmodus ist das
// eigene Netz das Funknetz des StickC.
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
    setModal("WECKRUF FOLGT, SOBALD WLAN DA", kWolColWarn, now, 3000);
    return;
  }
  if (!wolSendMagic()) {
    setModal("WECKEN FEHLGESCHLAGEN", kWolColErr, now, 2000);
    return;
  }
  setModal("WECKRUF GESENDET", kWolColOk, now, 2500);
  gWolWakeAtMs   = now;
  gWolLastRepeatMs = now;
  gWolRecheckIdx = 0;
}

// Rueckfrage "c64u wecken?" oeffnen. Vorauswahl JA, Druecken bestaetigt.
void wolAskOpenNow(uint32_t now) {
  gWolOffered     = true;          // pro Ausfall nur einmal von selbst
  gWolAskOpen     = true;
  gWolAskYes      = true;
  gWolAskArmed    = false;         // erst ein neuer Tastendruck zaehlt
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

// Auswahl in der Rueckfrage aendern (JA = true).
void wolAskSelect(bool yes, uint32_t now) {
  gWolAskUntilMs = now + kWolAskMs;
  if (gWolAskYes == yes) return;
  gWolAskYes = yes;
  wolAskRedraw();
}

// Wird bei jedem fehlgeschlagenen Verbindungsversuch aufgerufen.
void wolOnTargetMissing(uint32_t now) {
  if (gWolMissing) return;
  gWolMissing      = true;
  gWolMissingSince = now;
  wolMissingChanged();
}

// Holt die WLAN-MAC aus /v1/info (ab c64u-Firmware 1.2) und speichert sie.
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

// Laeuft in jedem loop()-Durchlauf.
void wolService(uint32_t now) {
  // Steht die Verbindung neu, die MAC des c64u abholen.
  static bool wasOk = false;
  const bool ok = app.connection.wifiConnected && app.connection.authOk;
  if (ok && !wasOk) wolLearnMac();
  wasOk = ok;

  const bool directReady = wolDirectReady(now);
  if (app.connection.targetReachable) {
    if (gWolMissing) { gWolMissing = false; wolMissingChanged(); }
    gWolOffered  = false;     // beim naechsten Ausfall wieder fragen
    gWolWakeAtMs = 0;
    gWolWakePending = false;
    if (gWolAskOpen) { gWolAskOpen = false; wolAskRedraw(); }     // er ist von selbst gekommen
  }

  // Vorgemerkten Weckruf senden, sobald das WLAN steht.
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

  // Weckruf wiederholen, bis der c64u antwortet (siehe kWolRepeatEveryMs).
  if (gWolWakeAtMs != 0 && !app.connection.targetReachable &&
      now - gWolWakeAtMs < kWolRepeatForMs && now - gWolLastRepeatMs >= kWolRepeatEveryMs) {
    gWolLastRepeatMs = now;
    wolSendMagic(1);
  }

  // Nach dem Weckruf in kurzen Abstaenden anklopfen statt alle 15 s.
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

// Entscheidet, ob die (blockierende) HTTP-Statusabfrage jetzt laufen soll.
// Gilt der c64u als nicht erreichbar, wird erst nicht blockierend angeklopft.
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

  // Direktmodus: meldet sich ein neues Geraet am Accesspoint an, ist das
  // meist der c64u - dann sofort nachsehen, wieder beginnend bei <netz>.64.
  static size_t lastStations = 0;
  const size_t stations = directStationCount();
  if (gDirectMode && stations > lastStations && !app.connection.authOk) {
    gDirectHost = directIp(kDirectC64Host);
    force       = true;
    directScheduleRechecks(now);
  }
  lastStations = stations;
  // Nachpruefung nach dem Anmelden (siehe directRecheckDue)
  if (directRecheckDue(now)) force = true;

  if (gDirectMode && app.connection.wifiConnected && stations == 0) {
    // Niemand angemeldet - dann braucht es auch keinen Versuch.
    gDirectHost                    = directIp(kDirectC64Host);
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = "Direkt: c64u nicht angemeldet";
    // Ist der c64u ausgeschaltet, meldet er sich ab - er fehlt dann, und
    // POWER weckt statt auszuschalten.
    wolOnTargetMissing(now);
    return;
  }

  if (!configReady()) {
    app.connection.targetReachable = false;
    app.connection.authOk = false;
    app.connection.detail = hasWiFiConfig() ? "Host nicht gesetzt" : "WLAN nicht eingerichtet";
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
  // Ein c64u antwortet auf /v1/version mit JSON - oder, wenn er ein Passwort
  // verlangt und keins mitkam, mit 401/403.
  const bool looksLikeC64u = reach.jsonOk || reach.httpCode == 401 || reach.httpCode == 403;
  if (gDirectMode && looksLikeC64u) directConfirmHost();

  if (!reach.transportOk) {
    app.connection.authOk = false;
    app.connection.detail = reach.errors.isEmpty() ? "Target unreachable" : reach.errors;
    wolOnTargetMissing(now);
    directNextCandidate();                 // im Direktmodus naechste Adresse probieren
    return;
  }

  if (gDirectMode && !looksLikeC64u) {
    // Im Direktnetz hat zwar jemand geantwortet, aber kein c64u - weitersuchen.
    app.connection.targetReachable = false;
    app.connection.authOk          = false;
    app.connection.detail          = "Direkt: kein c64u unter " + gDirectHost;
    directNextCandidate();
    return;
  }

  // Ohne hinterlegtes Passwort waere die zweite Anfrage byte-gleich mit der
  // ersten - der Header X-Password wird ja nur gesetzt, wenn eines da ist.
  // Jede gesparte Anfrage macht auf dem c64u Platz fuer ein zweites Geraet.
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
// Verbindungstest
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
// REST-Aktionen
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
  // Ohne erreichbaren c64u gibt es nichts auszuschalten.
  if (!app.connection.targetReachable) {
    app.pendingPowerOff = false;
    setModal("c64u NICHT ERREICHBAR", rgb565(255, 120, 96), now, 2000);
    return;
  }
  if (app.pendingPowerOff && (now - app.pendingPowerOffAtMs <= kPowerOffConfirmMs)) {
    performPowerOff(now);
    return;
  }

  app.pendingPowerOff = true;
  app.pendingPowerOffAtMs = now;
  setModal("POWER OFF? NOCHMAL!", rgb565(255, 170, 84), now, 1600);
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
// Hilfen fuer Kernal, Konfiguration und Firmware-Update (wie Core/Dial)
// ---------------------------------------------------------------------------
const uint16_t kColOk    = rgb565(110, 230, 170);
const uint16_t kColErr   = rgb565(255, 120, 96);
const uint16_t kColWarn  = rgb565(255, 170, 84);
const uint16_t kColInfo  = rgb565(120, 220, 255);
const uint16_t kColLabel = rgb565(156, 190, 228);
const uint16_t kColText  = rgb565(212, 226, 248);

inline void beep(uint16_t = 2000, uint32_t = 40) {}   // der Stick hat keinen Lautsprecher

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
    canvas.drawString("bitte warten...", canvas.width() / 2, 92);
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
// Kernal-ROM wechseln
//
// Der c64u fuehrt den Kernal als Konfigurationseintrag "Kernal ROM" in der
// Kategorie "C64 and Cartridge Settings". Zur Auswahl ("presets") stehen die
// ROM-Dateien, die im c64u abgelegt sind. Gewechselt wird in drei Schritten:
// Wert setzen, Kategorie im Flash sichern (gilt dann auch nach dem
// Ausschalten) und den c64u neu starten (machine:reboot), damit der C64 mit
// dem neuen Kernal hochkommt.
// ---------------------------------------------------------------------------
constexpr const char* kKernalCategory = "C64 and Cartridge Settings";
constexpr const char* kKernalItem     = "Kernal ROM";

// Anzeigename: ohne die Endung .bin bzw. .rom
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
    if (trimCopy(name).isEmpty()) continue;   // leerer Eintrag = kein Ersatz-ROM
    app.kernalOptions[app.kernalChoiceCount++] = name;
  }
  app.currentKernal = jsonValueToString(item["current"]);
  return app.kernalChoiceCount > 0;
}

// Index zu einem Namen (z. B. von einer Karte): erst genau, dann ohne
// Gross-/Kleinschreibung, zuletzt auch ohne Endung. -1 = nicht vorhanden.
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
    setModal("KERNAL UNBEKANNT", kColErr, now, 2000);
    return;
  }
  const String name = app.kernalOptions[index];
  if (name == app.currentKernal) {
    setModal("KERNAL IST AKTIV", kColInfo, now, 1600);
    return;
  }

  const String base = "/v1/configs/" + urlEncode(kKernalCategory);
  ApiResponse response = sendApiRequest(
      "PUT", base + "/" + urlEncode(kKernalItem) + "?value=" + urlEncode(name), true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal(response.errors.isEmpty() ? String("KERNAL FEHLER") : response.errors, kColErr, now, 2400);
    return;
  }
  app.currentKernal = name;

  response = sendApiRequest("PUT", base + ":save_to_flash", true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal("SPEICHERN FEHLGESCHLAGEN", kColErr, now, 2400);
    return;
  }

  response = sendApiRequest("PUT", "/v1/machine:reboot", true);
  if (!response.apiOk) {
    beep(500, 120);
    setModal("REBOOT FEHLGESCHLAGEN", kColErr, now, 2400);
    return;
  }
  beep(2600, 40);
  setModal(kernalLabel(name), kColOk, now, 2200);
}

// ---------------------------------------------------------------------------
// Konfiguration speichern und laden
//
// Gespeichert wird im eigenen Format des c64u (.cfg, wie "Save to file" im
// Menue des c64u): je Kategorie ein Abschnitt [Kategorie], darunter
// Eintrag=Wert. Die REST-API kann keine Dateien schreiben, deshalb laeuft der
// Dateizugriff ueber den FTP-Dienst des c64u (Network Settings > FTP File
// Service). Dateien des Stick lassen sich so im Menue des c64u laden und
// umbenennen, und umgekehrt.
// Network Settings, Ethernet Settings und WiFi settings werden beim Speichern
// und Laden immer ausgelassen - sonst koennte eine Konfiguration den c64u so
// umstellen, dass der Stick ihn nicht mehr erreicht.
// Laden ist dauerhaft: Werte per POST /v1/configs setzen, im Flash sichern,
// c64u neu starten.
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
int        gCfgAskIndex   = 0;     // 0 = Ja, 1 = Nein
int        gCfgIndex      = 0;
int        gCfgMenuIndex  = 0;
String     gCfgPendingFile;        // voller Pfad der Datei, die geladen werden soll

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

// ---- FTP (nur das Noetigste: Anmelden, PASV, LIST, RETR, STOR) ----------
// Liest die Antwort bis zur letzten Zeile ("123 Text") und liefert den Code.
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

// Passiver Modus: der c64u nennt Adresse und Port fuer die Datenverbindung.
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

// Liest die Datenverbindung bis zum Ende (hoechstens maxLen Zeichen).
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

// Verzeichnis lesen. Ergebnis: Unterverzeichnisse und .cfg-Dateien.
bool ftpList(const String& dir, bool withFiles, bool withHere) {
  gCfgCount = 0;
  if (withHere && dir != "/") gCfgEntries[gCfgCount++] = {"[ hier speichern ]", CfgEntryKind::Here};
  if (dir != "/")             gCfgEntries[gCfgCount++] = {".. zurueck", CfgEntryKind::Up};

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

  // Zeilen wie "drw-rw-rw-   1 user  ftp   0 Jan 01  1980 Name mit Leerzeichen"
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

// Uhrzeit per NTP (nur im Heimnetz). Leer, wenn keine gueltige Zeit da ist.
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

// Nur Zeichen, die jedes Dateisystem verkraftet.
String cfgSafeName(const String& in) {
  String out;
  for (size_t i = 0; i < in.length(); ++i) {
    const char ch = in[i];
    if (isalnum(static_cast<unsigned char>(ch)) || ch == '-' || ch == '_' || ch == '#' || ch == '+') out += ch;
    else if (ch == ' ' || ch == '.') out += '_';
  }
  return out;
}

// Name fuer eine neue Datei: <Kernal>_<JJMMTT-hhmm>.cfg, hoechstens 31 Zeichen.
// Ist der Kernal-Name zu lang, nur das Datum. Ohne Uhrzeit (kein NTP) "config".
String cfgNewName(const String& prefix, const String& stamp) {
  String base;
  if (stamp.isEmpty())                        base = prefix.isEmpty() ? String("config") : prefix.substring(0, 27);
  else if (prefix.isEmpty() || prefix.length() + 1 + stamp.length() > 27) base = stamp;
  else                                        base = prefix + "_" + stamp;
  return base;
}

// Haengt -2, -3 ... an, falls es den Namen im Verzeichnis schon gibt.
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

// Aktuelle Konfiguration lesen und als .cfg in dir ablegen. Leer = alles gut.
String cfgSaveTo(const String& dir, const String& prefix, String* savedName) {
  const ApiResponse list = sendApiRequest("GET", "/v1/configs", true);
  if (!list.jsonOk) return "Kategorien fehlen";
  DynamicJsonDocument catDoc(4096);
  if (deserializeJson(catDoc, list.body) != DeserializationError::Ok) return "Kategorien fehlen";
  JsonArray cats = catDoc["categories"].as<JsonArray>();
  const size_t total = cats.size();
  if (total == 0) return "Kategorien fehlen";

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
  if (text.isEmpty()) return "Kategorien fehlen";

  app.busyDetail = "auf den c64u ...";
  publishProgress(total, total + 1);
  if (!ftpList(dir, true, false)) return "FTP: keine Verbindung";
  const String name = cfgUniqueName(cfgNewName(cfgSafeName(prefix), cfgTimeStamp()));
  if (!ftpStor(cfgJoin(dir, name), text)) return "Datei nicht schreibbar";
  if (savedName) *savedName = name;
  return "";
}

// POST mit JSON-Inhalt (fuer /v1/configs). Liefert den HTTP-Code.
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

// .cfg vom c64u laden: setzen, im Flash sichern, neu starten. Leer = alles gut.
String cfgLoadFile(const String& path) {
  String text;
  if (!ftpRetr(path, &text)) return "Datei nicht lesbar";

  // .cfg -> {"Kategorie":{"Eintrag":"Wert",...},...}. Der Wert bleibt
  // unveraendert (" 0 dB" hat ein fuehrendes Leerzeichen).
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
  if (items == 0) return "Datei leer";

  app.busyDetail = "senden ...";
  publishProgress(1, 3);
  String body;
  const int code = cfgPostJson("/v1/configs", json, &body);
  // 400 = einzelne Eintraege abgelehnt (z. B. reine Anzeigewerte), der Rest gilt.
  if (code != 200 && code != 400) return "Senden fehlgeschlagen";

  app.busyDetail = "im Flash sichern ...";
  publishProgress(2, 3);
  if (!sendApiRequest("PUT", "/v1/configs:save_to_flash", true).apiOk) return "Speichern fehlgeschlagen";

  app.busyDetail = "Neustart ...";
  publishProgress(3, 3);
  if (!sendApiRequest("PUT", "/v1/machine:reboot", true).apiOk) return "Neustart fehlgeschlagen";
  app.currentKernal = "";          // hat sich womoeglich geaendert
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
  cfgBeginBusy("Config speichern", "lesen ...");
  String name;
  const String err = cfgSaveTo(dir, kernalLabel(app.currentKernal), &name);
  app.screen = ScreenMode::ConfigMenu;
  if (err.isEmpty()) { beep(2600, 40); setModal(String("GESPEICHERT: ") + name, kColOk, millis(), 2600); }
  else               { beep(500, 160); setModal(err, kColErr, millis(), 2600); }
}

void cfgLoadNow(const String& path, bool backup, uint32_t now) {
  if (!requireNetwork(now)) return;
  const ScreenMode back = (app.screen == ScreenMode::Busy) ? app.returnScreen : app.screen;
  cfgBeginBusy("Config laden", cfgBaseName(path));
  if (backup) {
    String name;
    const String err = cfgSaveTo(cfgParent(path), "aktuell", &name);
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
  if (err.isEmpty()) { beep(2600, 40); setModal(String("GELADEN: ") + cfgBaseName(path), kColOk, millis(), 2600); }
  else               { beep(500, 160); setModal(err, kColErr, millis(), 2600); }
}

void cfgOpenAsk(CfgAskKind kind, uint32_t now) {
  gCfgAsk      = kind;
  gCfgAskIndex = (kind == CfgAskKind::Backup) ? 1 : 0;   // Backup: Vorwahl Nein, sonst Ja
  setScreen(ScreenMode::CfgAsk, now);
}

void cfgOpenBrowse(CfgBrowse mode, const String& dir, uint32_t now) {
  if (!requireNetwork(now)) return;
  gCfgMode  = mode;
  gCfgPath  = dir;
  gCfgIndex = 0;
  if (!ftpList(dir, mode == CfgBrowse::Load, mode == CfgBrowse::Save)) {
    beep(500, 160);
    setModal("FTP: Liste fehlgeschlagen", kColErr, now, 2400);
    return;
  }
  setScreen(ScreenMode::CfgBrowse, now);
}

// Fuer die Kartenliste: .cfg-Dateien aus /Flash/config merken.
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

// Sucht in einer Kategorie den Eintrag mit "Joystick" im Namen.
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

// Holt Werteliste und aktuellen Stand des gefundenen Eintrags.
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

// Findet Kategorie und Eintragsnamen einmalig heraus und merkt sie sich.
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

// Setzt die Portbelegung auf einen festen Wert.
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

// Schaltet zwischen "Normal" und "Swapped" hin und her. Steht der c64u auf
// einem WASD-Modus, geht es zurueck auf "Normal".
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

// Schaltet im Setup durch alle Werte, die der c64u anbietet.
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
//  Karten auswerten und ausfuehren
// ============================================================================
bool render(uint32_t now);

// Fuehrt einen Kartenbefehl aus. Die UID wird gebraucht, damit ein PowerOff
// nur von derselben Karte bestaetigt werden kann.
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
      // Eine Karte, die beim Einschalten noch aufliegt, wuerde das Geraet
      // sofort wieder abschalten - deshalb in den ersten Sekunden ignorieren.
      if (millis() < kDeviceOffBootGuardMs) {
        setModal("KARTE ABNEHMEN", rgb565(255, 170, 84), now, 1500);
        return;
      }
      rfidRelease();
      shutdownDevice();
      return;

    case CardCmd::PowerOff: {
      const uint8_t sec = cardPowerOffSeconds(cmd);

      // Zweites Auflegen derselben Karte innerhalb des Fensters bestaetigt.
      if (app.cardPowerOffPending && uid == app.cardPowerOffUid &&
          static_cast<int32_t>(now - app.cardPowerOffUntilMs) < 0) {
        app.cardPowerOffPending = false;
        performPowerOff(now);
        return;
      }

      if (sec == 0) {                       // "CMD:POWEROFF=0" - ohne Nachfrage
        performPowerOff(now);
        return;
      }

      app.cardPowerOffPending = true;
      app.cardPowerOffUid     = uid;
      app.cardPowerOffUntilMs = now + sec * 1000u;
      app.rfidHint            = "Karte nochmal auflegen";
      setModal("POWER OFF? NOCHMAL!", rgb565(255, 190, 84), now, sec * 1000u);
      return;
    }

    case CardCmd::JoySwap:
      if (cmd.hasArg && !cmd.arg.isEmpty()) applyJoystickValue(cmd.arg, now);
      else                                  toggleJoystickSwap(now);
      return;

    case CardCmd::Kernal: {
      // Liste frisch holen - der Kernal kann auch am c64u gewechselt worden sein.
      if (!requireNetwork(now)) return;
      if (!refreshKernalChoices()) {
        setModal("KEINE KERNAL-LISTE", kColErr, now, 2000);
        return;
      }
      const int index = kernalIndexFromName(cmd.arg);
      if (index < 0) {
        setModal("KERNAL FEHLT: " + kernalLabel(cmd.arg), kColErr, now, 2600);
        return;
      }
      setKernal(index, now);
      return;
    }

    case CardCmd::Config: {
      // Ohne Pfad liegt die Datei in /Flash/config, ohne Endung ist .cfg gemeint.
      String path = cmd.arg;
      if (path.indexOf('.') < 0) path += ".cfg";
      if (!path.startsWith("/")) path = cfgJoin(kCfgDefaultDir, path);
      cfgLoadNow(path, false, now);
      return;
    }

    case CardCmd::Direct: {
      // Wiederholt gelesene Karten (Karte bleibt liegen) duerfen nichts
      // umwerfen: "an mit Netz X" und "aus" sind deshalb ohne Wirkung, wenn
      // der Zustand schon stimmt. Nur die Karte ohne Argument schaltet um.
      String a = cmd.arg;
      a.trim();
      String upper = a;
      upper.toUpperCase();
      const bool wantOff = cmd.hasArg && upper == "OFF";
      const bool toggle  = !cmd.hasArg || a.isEmpty();
      if (!toggle && !wantOff && !directNetValid(a)) {
        setModal("KARTE UNGUELTIG", rgb565(255, 120, 96), now, 2000);
        return;
      }
      if (wantOff || (toggle && gDirectMode)) {
        if (!gDirectMode) { setModal("DIREKTMODUS IST AUS", rgb565(120, 220, 255), now, 1600); return; }
        setDirectMode(false, now);
        setModal("DIREKTMODUS AUS", rgb565(255, 190, 84), now, 1800);
        return;
      }
      if (!toggle) {
        if (gDirectMode && gDirectNet == a) {
          setModal("DIREKTMODUS LAEUFT", rgb565(110, 230, 170), now, 1600);
          return;
        }
        setDirectNet(a, now);           // startet einen laufenden AP gleich neu
      }
      if (app.portalActive) stopPortal(now);
      setDirectMode(true, now);
      setModal("DIREKT " + gDirectNet + ".x", rgb565(110, 230, 170), now, 2000);
      return;
    }

    case CardCmd::CpuSpeed: {
      if (!app.cpuPathKnown) refreshCpuValue();
      const int index = cpuIndexFromValue(cmd.arg);
      setCpuSpeed(index, now);
      return;
    }

    default:
      setModal("BEFEHL UNBEKANNT", rgb565(255, 120, 96), now, 2000);
      return;
  }
}

// Uebernimmt einen WLAN-Zugang von einer Karte und baut die Verbindung auf.
void applyWifiCard(const String& ssid, const String& pass, uint32_t now) {
  if (!wifiAddProfile(ssid, pass)) {
    app.rfidHint = "SSID oder Passwort zu lang";
    setModal("KARTE UNGUELTIG", rgb565(255, 120, 96), now, 2200);
    return;
  }

  app.rfidHint = ssid;
  app.home.frameDirty = true;
  setModal("VERBINDE...", rgb565(120, 220, 255), now, kWifiCardConnectMs + 1500);
  render(now);

  // wifiAddProfile sortiert das Netz nach vorn; von dort aus wird gezielt
  // dieses eine Netz versucht und nicht die ganze Liste durchgegangen.
  const int index = wifiProfileIndex(ssid);
  gWifiTry = index >= 0 ? static_cast<size_t>(index) : 0;
  app.lastWiFiAttemptMs = 0;

  setDirectMode(false, now, false);        // WLAN-Karte: Direktmodus endet
  if (app.portalActive) stopPortal(now);   // beendet den AP und verbindet selbst
  else                  beginWiFi(now);

  // Kurz auf das Ergebnis warten, damit die Rueckmeldung etwas taugt. Laenger
  // als kWifiCardConnectMs wird nicht gewartet - der Rest laeuft ueber die
  // regelmaessigen Versuche in serviceWiFi weiter.
  const uint32_t deadline = millis() + kWifiCardConnectMs;
  while (millis() < deadline && WiFi.status() != WL_CONNECTED) delay(100);

  const bool connected = WiFi.status() == WL_CONNECTED;
  app.modalText = "";
  app.rfidHint  = connected ? (ssid + "  " + WiFi.localIP().toString())
                            : (ssid + " nicht erreichbar");
  app.home.frameDirty = true;
  setModal(connected ? "WLAN AKTIV" : "NETZ NICHT DA",
           connected ? rgb565(110, 230, 170) : rgb565(255, 190, 84), millis(), 2400);
  refreshConnectionStatus(millis(), true);
  updateMiniJoyStatusLed();
}

// Verarbeitet eine ausgewaehlte Karte passend zum aktuellen Bildschirm.
void processCard(uint32_t now) {
  const CardKind kind = cardKind();
  if (kind == CardKind::None) {
    rfidRelease();
    app.rfidHint = "Kartentyp nicht unterstuetzt";
    app.home.frameDirty = true;
    return;
  }

  const String uid = cardUidString();

  // ---- Schreiben ----------------------------------------------------------
  if (app.screen == ScreenMode::NfcWrite) {
    String error;
    const bool ok = writeCardText(kind, app.pendingCardText, &error);
    rfidRelease();
    app.rfidHint = ok ? (String(cardKindLabel(kind)) + "  " + uid) : error;
    app.home.frameDirty = true;
    setModal(ok ? "KARTE OK" : "SCHREIBFEHLER",
             ok ? rgb565(110, 230, 170) : rgb565(255, 120, 96), now, ok ? 1800 : 2200);
    return;
  }

  // ---- Lesen --------------------------------------------------------------
  const CardContent content = readCardContent(kind);
  rfidRelease();

  if (!content.ok) {
    app.rfidHint = content.error;
    app.home.frameDirty = true;
    setModal("KARTE LEER?", rgb565(255, 190, 84), now, 2000);
    return;
  }

  const String text = sanitizeCardText(content.text);

  // ---- WLAN-Karte auf der Einrichtungsseite -------------------------------
  if (app.screen == ScreenMode::WifiCard) {
    String ssid;
    String pass;
    if (!parseWifiText(text, &ssid, &pass) || ssid.isEmpty()) {
      app.rfidHint = "das ist keine WLAN-Karte";
      app.home.frameDirty = true;
      setModal("FALSCHE KARTE", rgb565(255, 120, 96), now, 2200);
      return;
    }
    applyWifiCard(ssid, pass, now);
    setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }

  // ---- WLAN-Karte ausserhalb der Einrichtung ------------------------------
  //
  // Karte auflegen genuegt: das Netz wird uebernommen und gleich verbunden.
  if (textLooksLikeWifi(text)) {
    String ssid;
    String pass;
    if (!parseWifiText(text, &ssid, &pass) || ssid.isEmpty()) {
      app.rfidHint = "WLAN-Karte ohne SSID";
      app.home.frameDirty = true;
      setModal("KEIN NETZ", rgb565(255, 120, 96), now, 2200);
      return;
    }

    // Karte mit dem eigenen Direktnetz: dieses Geraet ist selbst der
    // Accesspoint, da gibt es nichts zu verbinden.
    if (gDirectMode && ssid == gDirectSsid) {
      app.rfidHint = ssid;
      app.home.frameDirty = true;
      setModal("DIREKTMODUS LAEUFT", rgb565(110, 230, 170), now, 1800);
      return;
    }

    // Laeuft die Verbindung schon, ist nichts zu tun. Das faengt auch den
    // Fall ab, dass die Karte liegen bleibt.
    if (WiFi.status() == WL_CONNECTED && staSsid() == ssid) {
      app.rfidHint = ssid;
      app.home.frameDirty = true;
      setModal("SCHON VERBUNDEN", rgb565(110, 230, 170), now, 1800);
      return;
    }

    applyWifiCard(ssid, pass, now);
    return;
  }

  // ---- Befehlskarte -------------------------------------------------------
  CardCommand command;
  if (parseCardCommand(text, &command)) {
    runCardCommand(command, uid, now);
    return;
  }

  // ---- Alles andere: Pfadkarte --------------------------------------------
  // Dafuer braeuchte der Stick eine microSD mit den Programmdateien. Die
  // Karte bleibt gueltig, sie gehoert nur an M5Dial oder Core.
  Serial.printf("Karte gelesen (%s): '%s'\n",
                content.isNdef ? "NDEF-Text" : "Altformat", text.c_str());
  app.rfidHint = "Programmkarte - dafuer fehlt die SD";
  app.home.frameDirty = true;
  setModal("BRAUCHT SD-KARTE", rgb565(255, 190, 84), now, 2400);
}

// Auf diesen Bildschirmen wird regulaer auf eine Karte gewartet.
bool onRfidScreen() {
  return app.screen == ScreenMode::NfcRead ||
         app.screen == ScreenMode::NfcWrite ||
         app.screen == ScreenMode::WifiCard;
}

void serviceRfid(uint32_t now) {
  if (!app.rfidReady) return;

  // Abgelaufene PowerOff-Rueckfrage einer Karte verwerfen
  if (app.cardPowerOffPending &&
      static_cast<int32_t>(now - app.cardPowerOffUntilMs) >= 0) {
    app.cardPowerOffPending = false;
  }

  const bool onCardScreen = onRfidScreen();

  if (onCardScreen) {
    if (now - app.lastRfidPollMs < kRfidPollMs) return;
  } else {
    // Hintergrundabfrage nur auf dem Startbild
    if (app.settings.autoNfc == AutoNfcMode::Off) return;
    if (app.screen != ScreenMode::Home) return;
    if (now - app.lastRfidPollMs < autoNfcIntervalMs(app.settings.autoNfc)) return;
  }
  app.lastRfidPollMs = now;

  // Auf den Kartenseiten mit vollem Zeitfenster, im Hintergrund mit der
  // kurzen Probe - sonst haengt die Hauptschleife bei jedem Durchlauf 25 ms.
  if (!(onCardScreen ? cardPresent() : cardPresentQuick())) return;

  // Eine liegen gebliebene Karte wird sonst im Sekundentakt erneut
  // ausgefuehrt. Die Rueckfrage eines PowerOff-Befehls darf dagegen
  // jederzeit durch erneutes Auflegen bestaetigt werden.
  const String uid = cardUidString();
  if (!app.cardPowerOffPending && uid == app.lastCardUid &&
      now - app.lastCardMs < kRfidRepeatMs) {
    rfidRelease();
    return;
  }
  app.lastCardUid = uid;
  app.lastCardMs  = now;

  if (!onCardScreen) app.rfidHint = "Karte erkannt";
  processCard(now);
  rfidHoldCard();
}

// ---------------------------------------------------------------------------
// Erkennung des Lesers
// ---------------------------------------------------------------------------
bool i2cDevicePresent(TwoWire& bus, uint8_t address) {
  bus.beginTransmission(address);
  return bus.endTransmission() == 0;
}

bool initRfid() {
  // Meldet sich unter 0x28 nichts, steckt kein Leser am Grove-Port.
  if (!i2cDevicePresent(Wire1, kRfidAddr)) return false;

  rfid.PCD_Init();
  delay(20);

  // Nur zur Information - der WS1850S meldet hier nicht immer denselben
  // Wert wie ein echter MFRC522, deshalb haengt daran keine Entscheidung.
  const uint8_t version = rfid.PCD_ReadRegister(MFRC522_I2C::VersionReg);
  Serial.printf("RFID2 (I2C 0x%02X) VersionReg = 0x%02X\n", kRfidAddr, version);

  // Das von PCD_Init() gesetzte Zeitfenster merken, damit die schnelle Probe
  // es hinterher exakt wiederherstellen kann.
  const uint16_t reload =
      static_cast<uint16_t>(rfid.PCD_ReadRegister(MFRC522_I2C::TReloadRegH) << 8) |
      rfid.PCD_ReadRegister(MFRC522_I2C::TReloadRegL);
  if (reload > kRfidProbeReload) gRfidTimerReload = reload;
  rfidFieldOff();   // Feld erst bei Bedarf einschalten (siehe rfidFieldOn)
  return true;
}

// ------------------------------------------------------------
// MiniJoyC I2C lesen
// ------------------------------------------------------------
// ------------------------------------------------------------
// MiniJoyC: Bus starten und RGB-LED setzen
//
// Gelesen wird der Joystick weiter unten ohnehin direkt ueber Wire. Fuer
// diese beiden Handgriffe braucht es deshalb keine eigene Bibliothek -
// das spart eine Abhaengigkeit und die Mehrdeutigkeits-Warnungen aus
// deren Quelltext (requestFrom(uint8_t, int)).
// ------------------------------------------------------------
bool miniJoyBegin() {
  Wire.begin(kI2cSdaPin, kI2cSclPin, 100000UL);
  delay(10);
  Wire.beginTransmission(kMiniJoyAddr);
  return Wire.endTransmission() == 0;
}

// Farbe im Format 0xRRGGBB. Der Baustein erwartet hinter dem Register
// drei Bytes in der Reihenfolge Rot, Gruen, Blau.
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
// MiniJoyC RGB-LED
// ------------------------------------------------------------
// Die Status-LED wird ueber die offizielle MiniJoyC-Library angesteuert.
// Genau diese Methode hat bereits im separaten Testprogramm funktioniert
// und ist daher hier die zuverlaessigste Variante.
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

  // Feine Statuslogik der LED:
  // Rot             = kein WLAN
  // Blau            = Target nicht erreichbar
  // Blau blinkend   = Target erreichbar, aber Auth fehlgeschlagen
  // Gruen           = WLAN + Target erreichbar + Auth OK
  //
  // Das Blinken laeuft bewusst nur ueber die LED-Ausgabe und aendert keine
  // anderen Statusdaten. So bleibt die Anzeige ruhig, waehrend die LED den
  // Fehlerzustand trotzdem deutlich sichtbar macht.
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

// Richtungs-Mapping für deinen Einbau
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
// Joystick-Aktionen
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

  // Rueckfrage "c64u wecken?": links NEIN, rechts JA, hoch/runter wechselt, Knopf bestaetigt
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
// UI-Helfer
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

// Rueckfrage "c64u wecken?" im Kasten des Modals. Die gewaehlte Taste ist
// farbig gefuellt (JA gruen, NEIN rot), darunter steht, was PWR ausloest.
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
  canvas.drawString("c64u wecken?", canvas.width() / 2, y + 13);
  const int bw = 84, bh = 28, by = y + 26;
  for (int i = 0; i < 2; ++i) {
    const bool yes = (i == 1);
    const bool sel = (yes == gWolAskYes);
    const int  bx  = canvas.width() / 2 + (yes ? 6 : -6 - bw);
    canvas.fillRoundRect(bx, by, bw, bh, 6, sel ? (yes ? green : red) : rgb565(18, 30, 52));
    canvas.drawRoundRect(bx, by, bw, bh, 6, sel ? TFT_WHITE : rgb565(74, 108, 148));
    if (sel) canvas.drawRoundRect(bx + 1, by + 1, bw - 2, bh - 2, 5, TFT_WHITE);
    canvas.setTextColor(sel ? TFT_BLACK : rgb565(74, 108, 148));
    canvas.drawString(yes ? "JA" : "NEIN", bx + bw / 2, by + bh / 2);
  }
  canvas.setTextColor(gWolAskYes ? green : red);
  canvas.drawString(gWolAskYes ? "PWR = Weckruf senden" : "PWR = nicht wecken", canvas.width() / 2, y + 67);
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
    canvas.drawString((index == kMenuPowerOff && wolTileWakes()) ? "Wecken" : kMenuItems[index],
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
      app.rfidReady ? String(autoNfcLabel(app.settings.autoNfc)) : String("kein NFC"),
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
    // Direktmodus: eigener Accesspoint, dazu die Zahl der angemeldeten Geraete
    drawLabelValue(12, 20, "Direkt",
                   gDirectApUp ? String(static_cast<unsigned>(directStationCount())) + " Geraet(e)"
                               : String("startet..."),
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
// Listenbildschirme (NFC, WLAN, Befehlsauswahl)
//
// Alle Listen sehen gleich aus: Titel oben, vier Zeilen, rechts der Wert,
// dazu Seitenzahl und Blaetterpfeile.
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

// ---- NFC-Untermenue -------------------------------------------------------
String nfcMenuValue(size_t index) {
  if (!app.rfidReady) return "kein NFC";
  switch (index) {
    case kNfcRead:      return "auflegen";
    case kNfcWriteCmd:  return "Befehl";
    case kNfcWriteWifi: return gWifiCount == 0 ? "leer" : "schreiben";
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

// ---- WLAN-Untermenue ------------------------------------------------------
String wifiMenuValue(size_t index) {
  switch (index) {
    case kWifiDirect:       return gDirectMode ? "an" : "aus";
    case kWifiDirectNet:    return gDirectNet;
    case kWifiDirectNum: {
      const int num = directNumFromSsid(gDirectSsid);
      return num < 0 ? String("frei") : num == 0 ? String("-") : String(num);
    }
    case kWifiFromCard:  return app.rfidReady ? "auflegen" : "kein NFC";
    case kWifiPortal:    return app.portalActive ? "an" : "aus";
    case kWifiSavedList: return String(static_cast<unsigned>(gWifiCount));
    case kWifiToCard:    return !app.rfidReady ? "kein NFC"
                              : (gWifiCount == 0 ? "leer" : "schreiben");
    case kWifiDeleteOne: return gWifiCount == 0 ? "leer" : "waehlen";
    case kWifiDeleteAll: return "Reset";
    default:             return "";
  }
}

void drawWifiMenu() {
  const int count    = static_cast<int>(kWifiMenuCount);
  const int selected = std::max(0, std::min(app.wifiMenuIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame("WLAN", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, kWifiMenuItems[index], wifiMenuValue(index), index == selected);
  }
}

// ---- Gespeicherte Netze ---------------------------------------------------
void drawWifiSaved() {
  const int count = static_cast<int>(gWifiCount);
  drawMenuTitle(app.wifiSavedDelete ? "NETZ LOESCHEN" : "GESPEICHERT");

  if (count == 0) {
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(rgb565(255, 190, 84));
    canvas.drawString("kein Netz gespeichert", canvas.width() / 2, 60);
    return;
  }

  const int selected = std::max(0, std::min(app.wifiSavedIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame(app.wifiSavedDelete ? "NETZ LOESCHEN" : "GESPEICHERT", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    const bool online = WiFi.status() == WL_CONNECTED &&
                        staSsid() == gWifiProfiles[index].ssid;
    drawListEntry(row, gWifiProfiles[index].ssid,
                  app.wifiSavedDelete ? "loeschen" : (online ? "aktiv" : "verbinden"),
                  index == selected);
  }
}

// ---- Befehl fuer eine Karte auswaehlen ------------------------------------
void drawCmdPick() {
  const int count    = static_cast<int>(cmdListCount());
  const int selected = std::max(0, std::min(app.cmdIndex, count - 1));
  const int start    = listWindowStart(selected, count);

  drawListFrame("BEFEHLSKARTE", count, selected);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, cardCommandLabel(cmdListAt(index)),
                  cmdListTag(static_cast<size_t>(index)), index == selected);
  }
}

// ---- "Karte auflegen" -----------------------------------------------------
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
  canvas.drawString("KARTE AUFLEGEN", canvas.width() / 2, y + 8);

  canvas.setFont(&fonts::Font2);
  drawWrappedText(x + 8, y + 32, boxW - 16, hint.isEmpty() ? String("warte auf Karte") : hint,
                  2, 13, rgb565(212, 226, 248));

  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("A = zurueck", canvas.width() / 2, 100);
}

// ---- Setup-Portal ---------------------------------------------------------
void drawPortal() {
  drawMenuTitle("SETUP-PORTAL");

  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Netz", 12, 24);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(kPortalSsid, 12, 38);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Passwort", 12, 56);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(kPortalPass, 12, 70);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Browser", 12, 88);
  canvas.setTextColor(rgb565(110, 230, 170));
  canvas.drawString(WiFi.softAPIP().toString(), 12, 102);

  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("A = beenden", canvas.width() - 8, 102);
}

// Direktmodus: alles, was am c64u einzutragen ist, auf einen Blick.
void drawDirect() {
  drawMenuTitle("DIREKTMODUS");

  canvas.setTextDatum(top_left);
  canvas.setFont(&fonts::Font2);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("WLAN am c64u", 12, 24);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(gDirectSsid, 12, 38);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("Passwort", 12, 56);
  canvas.setTextColor(TFT_WHITE);
  canvas.drawString(gDirectPass, 12, 70);

  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString("c64u", 12, 88);
  canvas.setTextColor(app.connection.authOk ? rgb565(110, 230, 170) : rgb565(255, 190, 84));
  canvas.drawString(targetHost(), 12, 102);

  canvas.setTextDatum(top_right);
  canvas.setTextColor(rgb565(156, 190, 228));
  canvas.drawString(String(static_cast<unsigned>(directStationCount())) + " Geraet(e)",
                    canvas.width() - 8, 88);
  canvas.drawString("Power = aus", canvas.width() - 8, 102);
}

// ===========================================================================
//  Firmware-Update aus dem Internet (OTA)
// ===========================================================================
// Die Installationsseite (webflash, build-webflash.sh) legt je Geraet und
// Sprache neben die firmware.bin eine ota.json:
//   {"variant":"stick-de","version":"1.7.0","size":1198928,
//    "sha256":"<64 Hex-Zeichen>","sig":"<Base64>","file":"firmware.bin"}
// "sig" ist eine ECDSA-Signatur (P-256, SHA-256) ueber den Text
// "<variant>|<version>|<sha256>", erstellt mit Martins privatem Schluessel.
// Installiert wird nur, wenn die Signatur zum hier eingebauten oeffentlichen
// Schluessel passt und die heruntergeladene Datei genau diese Pruefsumme hat.
// Damit ist egal, auf welchem Weg die Datei kam. Die HTTPS-Verbindung wird
// deshalb bewusst nicht gegen ein Stammzertifikat geprueft: Let's Encrypt
// wechselt seine Wurzeln, ein fest eingebautes Zertifikat wuerde Updates
// irgendwann unmoeglich machen.
// Geschrieben wird in den zweiten Programmplatz (Partitionen min_spiffs.csv);
// erst nach erfolgreicher Pruefung startet das Geraet von dort. Mit der alten
// Aufteilung (huge_app.csv) gibt es keinen zweiten Platz - dann muss einmal
// per USB bzw. webflash neu installiert werden.
// ===========================================================================
#ifndef C64U_OTA_BASE_URL
#define C64U_OTA_BASE_URL "https://1mhz.de/M5-webflash/firmware/"
#endif
// Zum Testen per Build-Flag ueberschreibbar, z. B. -DC64U_OTA_BASE_URL=\"http://192.168.1.10:8000/\"
constexpr const char* kOtaBaseUrl = C64U_OTA_BASE_URL;
constexpr const char* kOtaVariant = "stick-de";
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
  return gOta.state == OtaState::Available ? String("neu ") + gOta.version : String("v") + kFwVersion;
}

// "1.10.0" ist neuer als "1.9.2": Stelle fuer Stelle als Zahl vergleichen.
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

// Gibt es einen zweiten Programmplatz, in den ein Update passt?
bool otaSlotAvailable() { return esp_ota_get_next_update_partition(nullptr) != nullptr; }

// Signatur aus der ota.json gegen den eingebauten Schluessel pruefen.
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

// https -> verschluesselt, aber ohne Zertifikatspruefung (siehe oben); http nur zum Testen.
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

// ota.json holen und pruefen. Ergebnis steht danach in gOta.
void otaFetch(OtaInfo& out) {
  out = OtaInfo();
  if (gDirectMode || WiFi.status() != WL_CONNECTED) { otaFail(out, "nur im Heimnetz"); return; }

  WiFiClientSecure tls;
  WiFiClient       plain;
  HTTPClient       http;
  if (!otaBegin(http, tls, plain, String(kOtaBaseUrl) + kOtaVariant + "/ota.json")) {
    otaFail(out, "keine Verbindung");
    return;
  }
  const char* wantHeaders[] = {"Content-Type"};
  http.collectHeaders(wantHeaders, 1);
  const int code = http.GET();
  if (code != 200) {
    http.end();
    otaFail(out, code > 0 ? "HTTP " + String(code) : String("kein Internet"));
    return;
  }
  // Eine ota.json ist klein (unter 1 KB). Webseiten (fehlende Datei) gar nicht erst einlesen.
  const String ctype = http.header("Content-Type");
  if (ctype.indexOf("html") >= 0 || http.getSize() > 4096) {
    http.end();
    otaFail(out, "keine Update-Datei");
    return;
  }
  const String body = http.getString();
  http.end();

  DynamicJsonDocument doc(1024);
  // Fehlt die Datei, leitet der Webserver auf eine HTML-Seite um (HTTP 200).
  if (body.startsWith("<") || body.indexOf("<html") >= 0) { otaFail(out, "keine Update-Datei"); return; }
  if (deserializeJson(doc, body) != DeserializationError::Ok) { otaFail(out, "ota.json defekt"); return; }
  const String variant = doc["variant"] | "";
  out.version = String(doc["version"] | "");
  out.sha256  = String(doc["sha256"] | "");
  out.sig     = String(doc["sig"] | "");
  out.file    = String(doc["file"] | "firmware.bin");
  out.size    = doc["size"] | 0;
  out.sha256.toLowerCase();

  if (variant != kOtaVariant) { otaFail(out, "falsches Geraet"); return; }
  if (out.version.isEmpty() || out.size == 0 || out.sha256.length() != 64 || out.sig.isEmpty() ||
      out.file.indexOf('/') >= 0) {
    otaFail(out, "ota.json unvollstaendig");
    return;
  }
  if (!otaSignatureOk(variant + "|" + out.version + "|" + out.sha256, out.sig)) {
    otaFail(out, "Signatur ungueltig");
    return;
  }
  out.state = compareVersions(out.version, kFwVersion) > 0 ? OtaState::Available : OtaState::UpToDate;
}

volatile bool gOtaAutoRunning = false;
volatile bool gOtaAutoDone    = false;
OtaInfo       gOtaAutoResult;
bool          gOtaAutoTried   = false;   // ohne Uhrzeit: einmal pro Einschalten
uint32_t      gOtaAutoRetryMs = 0;

void otaCheck() {
  // Laeuft gerade die Suche im Hintergrund, auf deren Ende warten (nie zwei TLS-Verbindungen).
  while (gOtaAutoRunning) delay(20);
  otaFetch(gOta);
}

// Automatische Suche: hoechstens einmal am Tag, nur im Heimnetz, nur auf dem
// Startbild, in einer eigenen Task (der TLS-Aufbau dauert 1-3 s und soll die
// Anzeige nicht anhalten). Es wird nur gemeldet, nie selbst installiert.
// Der Tag steht in NVS (c64uremote/ota_day, JJJJMMTT); ohne gueltige Uhrzeit
// wird einmal pro Einschalten gesucht.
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
      gOtaAutoRetryMs = now + 3600000UL;   // kein Internet o. ae.: in einer Stunde nochmal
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
  if (now < 45000UL) return;                                   // erst einmal in Ruhe starten
  if (gOtaAutoRetryMs != 0 && static_cast<int32_t>(now - gOtaAutoRetryMs) < 0) return;
  if (app.screen != ScreenMode::Home || now - app.lastInteractionMs < 5000) return;
  if (gOta.state == OtaState::Available) return;              // schon gefunden
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 45000) return;

  const uint32_t today = otaToday();
  if (today != 0) {
    prefs.begin("c64uremote", true);
    const uint32_t last = prefs.getUInt("ota_day", 0);
    prefs.end();
#ifndef C64U_OTA_BASE_URL
    if (last == today) return;     // Testserver-Build: jedes Einschalten pruefen
#else
    (void)last;
    if (gOtaAutoTried) return;
#endif
  } else {
    if (now < 180000UL || gOtaAutoTried) return;               // 3 min auf NTP warten
  }
  gOtaAutoTried   = true;
  gOtaAutoRetryMs = 0;
  gOtaAutoRunning = true;
  Serial.printf("[OTA] auto: suche (heap %u)\n", static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)));
  if (xTaskCreate(otaAutoTask, "otaAuto", 12288, nullptr, 1, nullptr) != pdPASS) gOtaAutoRunning = false;
}

// Laedt die Firmware in den freien Programmplatz. Leer = alles gut.
String otaDownload() {
  WiFiClientSecure tls;
  WiFiClient       plain;
  HTTPClient       http;
  if (!otaBegin(http, tls, plain, String(kOtaBaseUrl) + kOtaVariant + "/" + gOta.file)) return "keine Verbindung";
  const int code = http.GET();
  if (code != 200) {
    http.end();
    return code > 0 ? "HTTP " + String(code) : String("Download fehlgeschlagen");
  }
  const int len = http.getSize();
  if (len > 0 && static_cast<size_t>(len) != gOta.size) { http.end(); return "Groesse passt nicht"; }
  if (!Update.begin(gOta.size, U_FLASH)) { http.end(); return "kein Platz fuer Update"; }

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
      if (!http.connected())                { err = "Verbindung abgebrochen";   break; }
      if (millis() - lastData > 15000)      { err = "Zeitueberschreitung"; break; }
      delay(2);
      continue;
    }
    const size_t want = std::min(sizeof(buf), std::min(avail, gOta.size - done));
    const int n = stream->readBytes(buf, want);
    if (n <= 0) continue;
    lastData = millis();
    mbedtls_md_update(&md, buf, n);
    if (Update.write(buf, n) != static_cast<size_t>(n)) { err = "Schreibfehler"; break; }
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
  if (err.isEmpty() && done != gOta.size)                err = "Download unvollstaendig";
  if (err.isEmpty() && otaHex(hash, 32) != gOta.sha256)  err = "Pruefsumme falsch";
  if (!err.isEmpty()) {
    Update.abort();
    return err;
  }
  if (!Update.end(true)) return "Update fehlgeschlagen";   // setzt den neuen Startplatz
  return "";
}

// Nach dem Bestaetigen: herunterladen, pruefen, umschalten, neu starten.
void otaInstall(uint32_t now) {
  if (gOta.state != OtaState::Available) return;
  if (!otaSlotAvailable()) {
    otaFail("erst per USB neu installieren");
    beep(500, 160);
    return;
  }
  app.returnScreen = app.screen;
  app.screen       = ScreenMode::Busy;
  app.busyTitle    = "Firmware-Update";
  app.busyDetail   = "v" + gOta.version;
  app.busySent     = 0;
  app.busyTotal    = gOta.size;
  drawBusyScreen();

  const String err = otaDownload();
  if (err.isEmpty()) {
    beep(2600, 80);
    app.busyDetail = "fertig - Neustart";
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
    canvas.drawString("keine Kernal-Liste", canvas.width() / 2, 66);
    return;
  }
  const int start = listWindowStart(selected, count);
  for (int row = 0; row < kListRows && start + row < count; ++row) {
    const int index = start + row;
    drawListEntry(row, kernalLabel(app.kernalOptions[index]),
                  app.kernalOptions[index] == app.currentKernal ? "aktiv" : "", index == selected);
  }
}

void drawConfigMenu() {
  drawListFrame("CONFIG", 2, gCfgMenuIndex);
  drawListEntry(0, "Speichern", "", gCfgMenuIndex == 0);
  drawListEntry(1, "Laden", "", gCfgMenuIndex == 1);
}

void drawCfgAsk() {
  drawMenuTitle(gCfgAsk == CfgAskKind::SaveWhere ? "SPEICHERN"
                : gCfgAsk == CfgAskKind::LoadWhere ? "LADEN" : "BACKUP");
  canvas.setTextDatum(top_center);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(kColWarn);
  if (gCfgAsk == CfgAskKind::Backup) {
    canvas.drawString("aktuelle Config vorher sichern?", canvas.width() / 2, 28);
    canvas.setTextColor(kColLabel);
    canvas.drawString("als aktuell-Datum.cfg", canvas.width() / 2, 46);
  } else {
    canvas.drawString(gCfgAsk == CfgAskKind::SaveWhere ? "in /Flash/config speichern?" : "aus /Flash/config laden?", canvas.width() / 2, 34);
  }
  drawListEntry(2, "Ja", "", gCfgAskIndex == 0);
  drawListEntry(3, gCfgAsk == CfgAskKind::Backup ? "Nein" : "Nein, Verzeichnis waehlen", "", gCfgAskIndex == 1);
}

void drawCfgBrowse() {
  const int count    = static_cast<int>(gCfgCount);
  const int selected = std::max(0, std::min(gCfgIndex, count - 1));
  drawListFrame(gCfgPath.c_str(), count, selected);
  if (count == 0) {
    canvas.setTextDatum(middle_center);
    canvas.setFont(&fonts::Font2);
    canvas.setTextColor(kColLabel);
    canvas.drawString("(leer)", canvas.width() / 2, 66);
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
  canvas.drawString(String("installiert: v") + kFwVersion, canvas.width() / 2, 26);

  String   line1;
  String   line2;
  uint16_t color = kColInfo;
  switch (gOta.state) {
    case OtaState::Idle:      line1 = "suche Update ..."; break;
    case OtaState::UpToDate:  line1 = "aktuell"; line2 = "keine neuere Version"; color = kColOk; break;
    case OtaState::Available:
      line1 = "v" + gOta.version + " verfuegbar";
      line2 = String(static_cast<unsigned>(gOta.size / 1024)) + " kB";
      color = kColWarn;
      break;
    case OtaState::Error:     line1 = "Fehler"; line2 = gOta.detail; color = kColErr; break;
  }
  canvas.setFont(&fonts::Font4);
  canvas.setTextColor(color);
  canvas.drawString(line1, canvas.width() / 2, 48);
  canvas.setFont(&fonts::Font2);
  canvas.setTextColor(kColLabel);
  canvas.drawString(line2, canvas.width() / 2, 80);
  if (!otaSlotAvailable()) {
    canvas.setTextColor(kColWarn);
    canvas.drawString("Update erst nach USB-Installation", canvas.width() / 2, 98);
  }
  canvas.setTextColor(kColLabel);
  canvas.drawString(gOta.state == OtaState::Available ? "PWR = installieren" : "PWR = neu suchen", canvas.width() / 2, 116);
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

// Zeiger auf den Auswahlindex des aktuellen Listenbildschirms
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

// Eine Ebene zurueck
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
      setScreenMode(ScreenMode::WifiMenu, now);   // Direktmodus laeuft weiter
      break;
    default:
      setScreenMode(ScreenMode::Menu, now);
      break;
  }
}

// ---- Auswahl im NFC-Menue -------------------------------------------------
void nfcMenuSelect(uint32_t now) {
  if (!app.rfidReady) {
    setModal("KEIN RFID2", rgb565(255, 120, 96), now, 1800);
    return;
  }

  switch (app.nfcMenuIndex) {
    case kNfcRead:
      app.pendingCardText = "";
      app.rfidHint = "warte auf Karte";
      setScreenMode(ScreenMode::NfcRead, now);
      break;

    case kNfcWriteCmd:
      // Die CPU-Stufen kommen vom c64u - einmal nachladen, damit die Liste
      // die tatsaechlich moeglichen Werte anbietet.
      if (!app.cpuPathKnown) refreshCpuValue();
      if (!app.joyPathKnown) resolveJoyPath();
      // Kernal-ROMs und .cfg-Dateien vom c64u fuer die Kartenliste
      if (netReady()) { refreshKernalChoices(); cfgRefreshCardFiles(); }
      app.cmdIndex = 0;
      setScreenMode(ScreenMode::CmdPick, now);
      break;

    case kNfcWriteWifi:
      if (gWifiCount == 0) {
        setModal("KEIN NETZ", rgb565(255, 190, 84), now, 1800);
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
    setModal("BEFEHL UNBEKANNT", rgb565(255, 120, 96), now, 1600);
    return;
  }
  app.pendingCardText = text;
  app.rfidHint = cardCommandLabel(cmd);
  setScreenMode(ScreenMode::NfcWrite, now);
}

// ---- Auswahl im WLAN-Menue ------------------------------------------------
void wifiMenuSelect(uint32_t now) {
  switch (app.wifiMenuIndex) {
    case kWifiDirect:
      if (!gDirectMode) {
        if (app.portalActive) stopPortal(now);
        setDirectMode(true, now);
        setModal("DIREKTMODUS AN", rgb565(110, 230, 170), now, 1600);
      }
      setScreenMode(ScreenMode::WifiDirect, now);
      break;

    case kWifiDirectNet:
      // Zwischen den beiden ueblichen Bereichen wechseln.
      setDirectNet(gDirectNet == kDirectNetDef ? String(kDirectNetAlt) : String(kDirectNetDef), now);
      setModal(String("NETZ ") + gDirectNet + ".x", rgb565(120, 220, 255), now, 1800);
      break;

    case kWifiDirectNum: {
      // 0 (ohne Nummer), 1 ... 9, dann wieder 0
      const int num = directNumFromSsid(gDirectSsid);
      setDirectNum(num < 0 ? 1 : (num + 1) % 10, now);
      setModal(gDirectSsid, rgb565(120, 220, 255), now, 1800);
      break;
    }

    case kWifiFromCard:
      if (!app.rfidReady) {
        setModal("KEIN RFID2", rgb565(255, 120, 96), now, 1800);
        return;
      }
      app.rfidHint = "WLAN-Karte auflegen";
      setScreenMode(ScreenMode::WifiCard, now);
      break;

    case kWifiPortal:
      if (app.portalActive) {
        stopPortal(now);
        setModal("PORTAL AUS", rgb565(255, 190, 84), now, 1400);
        return;
      }
      startPortal(now);
      setScreenMode(ScreenMode::WifiPortal, now);
      break;

    case kWifiSavedList:
      if (gWifiCount == 0) {
        setModal("KEIN NETZ", rgb565(255, 190, 84), now, 1600);
        return;
      }
      app.wifiSavedIndex  = 0;
      app.wifiSavedDelete = false;
      setScreenMode(ScreenMode::WifiSaved, now);
      break;

    case kWifiToCard:
      if (!app.rfidReady) {
        setModal("KEIN RFID2", rgb565(255, 120, 96), now, 1800);
        return;
      }
      if (gWifiCount == 0) {
        setModal("KEIN NETZ", rgb565(255, 190, 84), now, 1600);
        return;
      }
      app.pendingCardText = wifiCardText(gWifiProfiles[0].ssid, gWifiProfiles[0].pass);
      app.rfidHint = gWifiProfiles[0].ssid;
      setScreenMode(ScreenMode::NfcWrite, now);
      break;

    case kWifiDeleteOne:
      if (gWifiCount == 0) {
        setModal("KEIN NETZ", rgb565(255, 190, 84), now, 1600);
        return;
      }
      app.wifiSavedIndex  = 0;
      app.wifiSavedDelete = true;
      setScreenMode(ScreenMode::WifiSaved, now);
      break;

    case kWifiDeleteAll:
      wifiClearProfiles();
      setModal("ALLE GELOESCHT", rgb565(255, 190, 84), now, 1800);
      break;

    default:
      break;
  }
}

// In der Liste der gespeicherten Netze schaltet die Seitentaste zwischen
// "verbinden" und "loeschen" um; hier wird nur ausgefuehrt.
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
    setModal(ssid + " WEG", rgb565(255, 190, 84), now, 1600);
    if (gWifiCount == 0) setScreenMode(ScreenMode::WifiMenu, now);
    return;
  }

  gWifiTry = index;
  app.lastWiFiAttemptMs = 0;
  setDirectMode(false, now, false);     // gezielt ins WLAN: Direktmodus endet
  beginWiFi(now);
  setModal("VERBINDE...", rgb565(120, 220, 255), now, 1800);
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

// Auswaehlen / ausfuehren auf dem aktuellen Bildschirm
void activateCurrent(uint32_t now) {
  if (gWolAskOpen) { wolAskAnswer(now, gWolAskYes); return; }
  // Laeuft gerade die Rueckfrage einer PowerOff-Befehlskarte, bestaetigt der
  // Tastendruck sie - genau wie ein zweites Auflegen derselben Karte.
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
      setModal("DIREKTMODUS AUS", rgb565(255, 190, 84), now, 1800);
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
    case ScreenMode::NfcRead:         drawCardWait("KARTE LESEN", app.rfidHint); break;
    case ScreenMode::NfcWrite:        drawCardWait("KARTE SCHREIBEN", app.rfidHint); break;
    case ScreenMode::WifiMenu:        drawWifiMenu(); break;
    case ScreenMode::WifiSaved:       drawWifiSaved(); break;
    case ScreenMode::WifiCard:        drawCardWait("WLAN-KARTE", app.rfidHint); break;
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

  // Waehrend des Setup-Portals ist der Logo-Cache freigegeben - dann gibt es
  // auf dem Startbild nur eine leere Flaeche statt eines Absturzes.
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
      if (!refreshKernalChoices()) { setModal("KEINE KERNAL-LISTE", kColErr, now, 2000); break; }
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
  // Falls die automatische Erkennung einmal danebengreift, gilt der Plus2.
  // Sonst bleibt das Display dunkel, weil ein falsches Panel angesteuert wird.
  cfg.fallback_board = m5::board_t::board_M5StickCPlus2;
  M5.begin(cfg);

  Serial.begin(115200);
  Serial.printf("C64uRemote StickC Plus2 v%s (%s)\n", kFwVersion, kFwDate);
  M5.Display.setRotation(3);

  canvas.setColorDepth(16);
  canvas.createSprite(M5.Display.width(), M5.Display.height());
  canvas.setSwapBytes(true);

  // Reicht der Speicher nicht, laeuft das Geraet ohne Logo-Effekte weiter.
  // Frueher blieb es hier haengen - ein dunkler Bildschirm ohne jeden Hinweis.
  const bool logoReady = ensureLogoCache();

  setFallbackCpuChoices();
  loadDisplaySettings();
  loadNetConfig();
  applyBrightness();

  // MiniJoyC am HAT-Port initialisieren.
  // Wichtig: der Bus laeuft mit 100 kHz. Genau so hat auch das separate
  // Testprogramm fuer die RGB-LED zuverlaessig funktioniert.
  miniJoyReady = miniJoyBegin();

  uint8_t dummy = 0;
  if (miniJoyReady && joyReadRegister(kRegJoyX, &dummy)) {
    app.joy.present = true;
    setModal("MINIJOYC OK", rgb565(110, 230, 170), millis(), 1000);
  } else {
    app.joy.present = false;
    setModal("MINIJOYC ?", rgb565(255, 170, 84), millis(), 1200);
  }

  // LED-Status direkt nach der Initialisierung uebernehmen.
  updateMiniJoyStatusLed();

  // Unit RFID2 am Grove-Port. Eigener I2C-Bus, damit der MiniJoyC am
  // HAT-Port unberuehrt bleibt.
  Wire1.begin(kRfidSdaPin, kRfidSclPin, 100000UL);
  app.rfidReady = initRfid();
  Serial.printf("RFID2 %s\n", app.rfidReady ? "gefunden" : "nicht gefunden");

  // Bei mehreren gespeicherten Netzen zuerst das mit dem besten Empfang.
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
    setModal("WENIG SPEICHER", rgb565(255, 170, 84), millis(), 2400);
  } else if (gDirectMode) {
    setModal("DIREKTMODUS", rgb565(120, 220, 255), millis(), 2000);
  } else if (!app.configReady) {
    setModal(hasWiFiConfig() ? "HOST FEHLT" : "WLAN EINRICHTEN",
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

  // PowerOff-Bestätigung nach Timeout verwerfen
  if (app.pendingPowerOff && (now - app.pendingPowerOffAtMs > kPowerOffConfirmMs)) {
    app.pendingPowerOff = false;
  }

  if (app.screen == ScreenMode::Home) {
    updateHomeDemo(now);
  }

  // Interne Tasten
  //   A (gross, vorn) : eine Ebene zurueck; auf dem Startbild Reset
  //                     (zweimal kurz = Reboot)
  //   B (seitlich)    : naechster Eintrag; auf dem Startbild Ultimate-Menue
  //   Power (kurz)    : auswaehlen / ausfuehren
  if (M5.BtnA.wasPressed() && gWolAskOpen) {
    wolAskAnswer(now, false);              // A = NEIN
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
    wolAskSelect(!gWolAskYes, now);        // B wechselt NEIN/JA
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

  // Verzögerter Soft-Reset nach Einzelklick auf BtnA
  if (app.pendingSoftReset && now - app.pendingSoftResetAtMs > kDoublePressMs) {
    app.pendingSoftReset = false;
    performReset(now);
  }

  // CPU-Wert nachladen, sobald WLAN steht
  if (netReady() && app.connection.targetReachable && app.currentCpuValue == "Unknown" && app.screen == ScreenMode::Home) {
    refreshCpuValue();
  }

  // Bildschirm aktualisieren
  if (nextFrameMs == 0 || static_cast<int32_t>(now - nextFrameMs) >= 0) {
    render(now);
    nextFrameMs = now + kFrameMs;
  }

  delay(5);
}
