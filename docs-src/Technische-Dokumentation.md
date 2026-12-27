% C64uRemote für M5StickC Plus2
% Technische Dokumentation
% Version 1.0

# Überblick

Diese Fassung von C64uRemote läuft auf einem **M5StickC Plus2** und steuert
einen **Commodore 64 Ultimate** über dessen ReST-API. Gegenüber der ersten
StickC-Version sind drei Bausteine dazugekommen, alle aus der M5Stack-Core-
Fassung portiert:

- **NFC über ein Unit RFID2** am Grove-Port – WLAN-Karten und Befehlskarten
  lesen, beide auch schreiben
- **WLAN-Verwaltung zur Laufzeit** – bis zu vier Netze im NVS statt fester
  Werte aus `build_env.h`
- **Setup-Portal** – eigener Accesspoint mit kleiner Weboberfläche

Nicht portiert wurde alles, was eine microSD-Karte braucht: Dateibrowser,
Upload an den C64, Dump und Restore von Karten. Der Stick hat keinen
Kartenschacht.

Das Kartenformat ist bewusst identisch zu M5Dial und M5Stack Core. Eine Karte,
die an einem der Geräte entsteht, funktioniert an allen.

# Hardware

## Zielplattform

| | |
|---|---|
| SoC | ESP32-PICO-V3-02, 240 MHz, Dual Core |
| Flash | 8 MB (im Gehäuse) |
| PSRAM | 2 MB (im Gehäuse) |
| Display | ST7789, 135 × 240, im Betrieb quer genutzt (240 × 135) |
| Backlight | GPIO 27, per PWM |
| Stromhaltepin | GPIO 4 – muss HIGH sein, sonst schaltet sich das Gerät im Akkubetrieb ab |
| Bedienung | Taste A (GPIO 37), Taste B (GPIO 39), Power-Taste über den PMU |

Der ESP32-PICO-V3-02 ist wichtig zu kennen: Er unterscheidet sich vom
PICO-D4 des alten M5StickC durch das **integrierte PSRAM** und ein anderes
Gehäusekennzeichen im eFuse (`pkg_ver == 6`). Genau daran erkennt M5GFX den
Plus2 – siehe *Programmierumgebung*.

## Zwei getrennte I²C-Busse

Das ist die zentrale Verdrahtungsentscheidung dieser Fassung:

| Bus | Pins | Teilnehmer | Adresse |
|---|---|---|---|
| `Wire` | SDA = G0, SCL = G26 | Hat MiniJoyC (HAT-Port) | 0x54 |
| `Wire1` | SDA = G32, SCL = G33 | Unit RFID2 / WS1850S (Grove-Port) | 0x28 |

Beide Geräte laufen dadurch parallel, ohne sich in die Quere zu kommen. Der
MFRC522-Treiber bekommt seine Businstanz im Konstruktor mit:

```cpp
MFRC522_I2C rfid(kRfidAddr, -1, &Wire1);
```

`Wire1.begin(32, 33, 100000UL)` muss vor `initRfid()` laufen – `PCD_Init()`
startet den Bus **nicht** selbst.

Der MiniJoyC wird ohne Bibliothek angesprochen: `miniJoyBegin()` startet den
Bus und pingt die Adresse an, `miniJoySetLedColor()` schreibt drei Bytes auf
Register 0x40, gelesen wird über `joyReadRegister()`. Das spart eine
Abhängigkeit und die Mehrdeutigkeits-Warnungen aus deren Quelltext.

## Erkennung beim Start

```
Wire.begin(0, 26, 100000)      -> MiniJoyC anpingen  -> miniJoyReady
Wire1.begin(32, 33, 100000)    -> initRfid()         -> app.rfidReady
```

`initRfid()` prüft zuerst mit einer leeren I²C-Transaktion, ob unter 0x28
überhaupt etwas antwortet, und ruft erst dann `PCD_Init()`. Das
Versionsregister wird nur noch protokolliert und **nicht** ausgewertet: der
WS1850S meldet dort nicht immer denselben Wert wie ein echter MFRC522.

# Programmierumgebung

## PlatformIO

```bash
cp src/build_env.h.example src/build_env.h   # ausfüllen
pio run -t upload
pio device monitor
```

In VS Code genügt es, den Projektordner zu öffnen; die PlatformIO-IDE legt
`.vscode/c_cpp_properties.json` selbst an. `.vscode/extensions.json` und
`.vscode/settings.json` liegen im Projekt und schlagen beim Öffnen die
PlatformIO-Erweiterung vor.

## Board-Einstellungen – die Falle mit dem dunklen Display

Für den StickC Plus2 gibt es (Stand espressif32 6.9) **keinen eigenen
Board-Eintrag**. Man nimmt deshalb den des M5StickC – aber nicht unverändert.

Das Board-Manifest `m5stick-c.json` setzt `-DARDUINO_M5Stick_C`. M5GFX benutzt
diese Kennung in `init_impl()` als Vorgabe:

```cpp
#elif defined ( ARDUINO_M5STICK_C ) || defined ( ARDUINO_M5Stick_C )
      nvs_board = board_t::board_M5StickC;          // = 3
```

und reicht sie an `autodetect()` weiter. Dort steht für den PICO-V3-02:

```cpp
else if (pkg_ver == 6)      // PICOV3_02 (StickCPlus2 / ATOM PSRAM)
{
  if (board == 0 || board == board_t::board_M5StickCPlus2)
```

Mit dem Wert 3 ist die Bedingung falsch. Der Zweig wird übersprungen, es wird
**überhaupt kein Panel initialisiert** und der Stromhaltepin G4 bleibt
ungesetzt. Ergebnis: der Bildschirm bleibt dunkel, ohne Fehlermeldung. Die
Kennung ist also keine Vorauswahl, sondern eine Festlegung.

Die `platformio.ini` korrigiert das an drei Stellen:

```ini
board_build.extra_flags =                 ; -DARDUINO_M5Stick_C entfernen

build_flags =
    -DM5GFX_BOARD=board_t::board_M5StickCPlus2
    -DBOARD_HAS_PSRAM

build_unflags =
    -DARDUINO_M5Stick_C
```

`M5GFX_BOARD` wird vor der ganzen `#elif`-Kette abgefragt und hat damit
Vorrang. Zusätzlich setzt `setup()`:

```cpp
cfg.fallback_board = m5::board_t::board_M5StickCPlus2;
```

Zur Kontrolle: im seriellen Monitor muss `[Autodetect] M5StickCPlus2` stehen.

M5GFX legt ein einmal erkanntes Board im NVS ab und liest es beim nächsten
Start **vor** allen Compile-Zeit-Kennungen wieder ein. Steht dort ein falscher
Wert, hilft nur `pio run -t erase` – dabei gehen auch die gespeicherten
WLAN-Zugänge verloren.

## PSRAM

Der PICO-V3-02 hat 2 MB PSRAM im Gehäuse, aber der Arduino-Core ruft
`psramInit()` nur auf, wenn `BOARD_HAS_PSRAM` definiert ist. Ohne diese Kennung
liefert `ps_malloc()` schlicht `NULL`:

```c
void *ps_malloc(size_t size){
    if(!spiramDetected){ return NULL; }
    ...
}
```

Deshalb steht `-DBOARD_HAS_PSRAM` in den `build_flags`. Der Code verlässt sich
trotzdem nicht darauf:

```cpp
uint16_t* allocFrameBuffer(size_t bytes) {
  uint16_t* buffer = nullptr;
  if (psramFound()) buffer = static_cast<uint16_t*>(ps_malloc(bytes));
  if (buffer == nullptr) buffer = static_cast<uint16_t*>(malloc(bytes));
  return buffer;
}
```

## Speicherhaushalt

| Puffer | Größe | Lage |
|---|---|---|
| `M5Canvas` (Vollbild-Sprite) | 240 × 135 × 2 = 64,8 kB | intern |
| `plainLogoPixels` | 64,8 kB | PSRAM, sonst intern |
| `boxedLogoPixels` | 64,8 kB | PSRAM, sonst intern |

Solange das **Setup-Portal** läuft, werden die beiden Logo-Caches freigegeben:
Accesspoint und Webserver brauchen den internen Heap. Drei Stellen gehören
dabei zusammen und müssen gemeinsam betrachtet werden, wenn dort jemand etwas
ändert:

- `startPortal()` ruft `releaseLogoCache()`
- `stopPortal()` ruft `ensureLogoCache()`
- `render()` hat einen Nullzeiger-Zweig für das Startbild ohne Cache

Schlägt die Belegung fehl, läuft das Gerät ohne Logo-Effekte weiter und meldet
*WENIG SPEICHER*. Eine frühere Fassung blieb an dieser Stelle in einer
Endlosschleife hängen – ein dunkler Bildschirm ohne jeden Hinweis.

## Konfiguration (build_env.h)

```cpp
#define C64U_WIFI_SSID       "MeinWLAN"
#define C64U_WIFI_PASSWORD   "MeinWlanPasswort"
#define C64U_TARGET_HOST     "192.168.0.64"
#define C64U_TARGET_PASSWORD ""
```

Diese Werte sind **nur noch Startwerte**. `loadNetConfig()` liest zuerst den
NVS; nur wenn dort noch nie etwas gespeichert wurde (Schlüssel `wcount` fehlt),
wird der Eintrag aus `build_env.h` als erstes Profil übernommen. Die Felder
dürfen deshalb auch leer bleiben.

# WLAN-Subsystem

## Laufzeitkonfiguration statt Compile-Zeit

```cpp
struct WifiProfile { String ssid; String pass; };
WifiProfile gWifiProfiles[kWifiProfileMax];   // kWifiProfileMax = 4
size_t      gWifiCount = 0;
size_t      gWifiTry   = 0;
String      gTargetHost, gTargetPass;
```

`wifiAddProfile()` sortiert ein Netz nach vorn (zuletzt benutzt zuerst); ist
die Liste voll, fällt der letzte Eintrag heraus. `beginWiFi()` nimmt
`gWifiProfiles[gWifiTry]` und schaltet danach weiter, sodass `serviceWiFi()`
alle 10 s ein anderes Netz probiert, bis eines antwortet.

Beim Start ruft `setup()` einmal `wifiPickBestProfile()`: ein blockierender
Scan, der das bekannte Netz mit dem stärksten Signal nach vorn holt. Das lohnt
sich nur bei mehr als einem gespeicherten Netz und wird sonst übersprungen.

## NVS-Layout

Zwei Namensräume, damit ein *Factory Reset* der Anzeige-Einstellungen die
Zugangsdaten nicht mitnimmt:

**`c64uremote`** – Einstellungen

| Schlüssel | Inhalt |
|---|---|
| `anim_on`, `fx_mode`, `anim_spd`, `fx_time`, `st_time`, `bright` | Anzeige |
| `joy_ovl`, `joy_led`, `joy_led_br`, `joy_thr` | MiniJoyC |
| `auto_nfc` | Abstand der Hintergrundabfrage |
| `card_cnf` | Abfragezeit der PowerOff-Befehlskarte in Sekunden |

**`c64unet`** – Netz

| Schlüssel | Inhalt |
|---|---|
| `host`, `hostpw` | Adresse und Passwort des c64u |
| `wcount` | Anzahl gespeicherter Netze (0–4) |
| `s0`…`s3` | SSIDs |
| `p0`…`p3` | Passwörter |
| `dmode` | Direktmodus an/aus |
| `dssid`, `dpass` | SSID und Passwort des Direktnetzes |
| `dnet` | Adressbereich des Direktnetzes, z. B. `192.168.4` |

`wcount` dient zugleich als Merker „hier wurde schon einmal gespeichert".

## Kartenformat

WLAN-Karten benutzen das Schema aus dem WLAN-QR-Code:

```
WIFI:S:MeinNetz;T:WPA;P:geheim;;
```

`parseWifiText()` wertet die Felder `S:` und `P:` aus, `T:` wird ignoriert (der
Typ ergibt sich aus dem Passwort). Sonderzeichen sind mit Backslash geschützt;
der Parser arbeitet zeichenweise mit Escape-Zustand, sodass `;` und `:` im
Passwort funktionieren. `wifiCardText()` ist das Gegenstück zum Schreiben.

`textLooksLikeWifi()` prüft nur das Präfix `WIFI:` – daran erkennt die
Hintergrundabfrage eine WLAN-Karte, ohne sie vollständig zu zerlegen.

## Setup-Portal

| | |
|---|---|
| SSID | `C64uRemote-Setup` |
| Passwort | `c64ultimate` |
| Adresse | `192.168.4.1` |
| Zeitlimit | 5 min ohne Benutzung |
| Nachlauf nach dem Speichern | 2,5 s, damit die Antwortseite noch ankommt |

Ein `DNSServer` beantwortet alle Namen mit der eigenen Adresse, `onNotFound`
leitet auf die Startseite um – zusammen ergibt das ein Captive Portal, das auf
den meisten Geräten von selbst aufgeht.

Leer gelassene Passwortfelder lassen den bisherigen Wert stehen. Ist die SSID
bereits gespeichert, wird deren Passwort übernommen.

## Direktmodus

Für Treffen ohne Router spannt der Stick ein eigenes WLAN auf
(`WIFI_AP`, ohne Station-Teil – aus demselben Grund wie beim Setup-Portal: eine
suchende STA wechselt den Kanal und wirft angemeldete Geräte hinaus).

| | |
|---|---|
| SSID / Passwort | `C64uRemote-Direct` / `c64ultimate` (Vorgaben, änderbar) |
| Kanal, max. Clients | 6, 8 |
| Adresse Stick | `<netz>.1` |
| DHCP-Bereich | `<netz>.64` … `<netz>.74` |
| Ziel c64u | `<netz>.64` |
| `<netz>` | `192.168.4` (Vorgabe) oder `192.168.2`, per `direct_net` beliebig |

**Reihenfolge beim Start:** erst `WiFi.softAP()`, dann
`WiFi.softAPConfig(ip, ip, 255.255.255.0, <netz>.64)`. Der vierte Parameter setzt
den Anfang des DHCP-Bereichs (Arduino-Core 2.0.17 vergibt ab dort elf
Adressen). Andersherum kann je nach Core-Version die Vorgabe `192.168.4.1`
stehen bleiben – beim Setup-Portal fällt das nicht auf, weil es genau diese
Adresse benutzt.

**Zieladresse:** `targetHost()` liefert im Direktmodus `gDirectHost` statt der
gespeicherten Heimadresse, die dadurch unangetastet bleibt. Ist das Gerät als
normaler Client mit einem Netz verbunden, dessen SSID der des Direktnetzes
entspricht, gilt ebenfalls `<netz>.64` – so kann ein zweiter Fernbediener
mitlaufen, ohne dass seine Einstellungen geändert werden.

**c64u finden:** Die erste DHCP-Vergabe ist `.64`. War ein anderes Gerät
schneller, sucht `directNextCandidate()` weiter: Kandidaten sind `.64` und alle
Adressen aus `esp_wifi_ap_get_sta_list()` + `esp_netif_get_sta_list()`. Nach
jedem gescheiterten Statustest wird der nächste versucht. Als c64u gilt, wer
auf `/v1/version` mit JSON antwortet (oder mit 401/403, wenn ein Passwort
fehlt). Hat eine Adresse schon einmal geantwortet, wird erst nach dem zweiten
Fehlschlag in Folge gewechselt – der c64u weist gelegentlich von sich aus ab
(siehe *Abgewiesene Verbindungen*).

**Statustest:** Ist niemand angemeldet, entfällt der Test ganz. Kommt ein Gerät
hinzu (`WiFi.softAPgetStationNum()` steigt) und ist der c64u noch nicht
bestätigt, wird sofort geprüft, wieder beginnend bei `.64`. Weil der c64u
dann oft noch mit DHCP beschäftigt ist, folgen bis zu sechs Nachprüfungen im
Abstand von 3 s (`directRecheckDue()`), auf jeder Seite, bis er antwortet. Im
Direktnetz gilt für den Verbindungsaufbau außerdem eine Frist von 1 s.

**DHCP zurücksetzen:** Der DHCP-Server des ESP32 vergibt Adressen über einen
Zeiger, der nur vorwärts läuft. Gibt der c64u beim Abmelden seine Adresse frei
oder fragt er beim Wiederkommen nach der alten, verliert der Server den Eintrag
und vergibt die nächste (`.65`, `.66` …). Deshalb startet `directRestartDhcp()`
den Server neu, sobald sich das letzte Gerät abgemeldet hat – danach beginnt er
wieder bei `.64`. Mit weiteren angemeldeten Geräten unterbleibt das, weil der
Server dabei alle Zuteilungen vergisst und sonst eine Adresse doppelt vergeben
könnte; dann findet die Suche den c64u unter seiner neuen Adresse.

**Umschalten:** `setDirectMode()` speichert, verwirft den Verbindungsstatus und
startet AP bzw. WLAN neu. Ein gezielt gewähltes Netz (Liste, Suche,
WLAN-Karte) beendet den Direktmodus. Das Setup-Portal verdrängt den Direkt-AP
vorübergehend; nach dem Portal startet `beginWiFi()` ihn wieder.

NVS (Namensraum `c64unet`): `dmode` (bool), `dssid`, `dpass`, `dnet`.
Unbrauchbare Werte (SSID leer oder > 32 Zeichen, Passwort < 8 oder > 63,
Adressbereich nicht drei Zahlen 0…255) werden beim Laden durch die Vorgaben
ersetzt.

### Netznummer (seit v1.5.0)

Mehrere Geräte im Direktmodus an einem Tisch brauchen verschiedene Netznamen.
Die Nummer steckt allein im Netznamen `gDirectSsid` (NVS `dssid`):
`directNumFromSsid()` liefert 0 für `C64uRemote-Direct`, 1–9 für
`C64uRemote-Direct-1` … `-9` und −1 für einen frei gesetzten Namen.
`directChannel()` wählt daraus den Funkkanal für `WiFi.softAP()`: ohne Nummer
wie bisher `kDirectChannel` (6), sonst reihum 1, 6, 11. Der Menüpunkt
*Direkt-Nr.* (`kWifiDirectNum`) schaltet über `setDirectNum()` 0 → 1 … 9 → 0,
speichert und startet einen laufenden Accesspoint neu.

# NFC-Subsystem

## Abfragestrategie

`serviceRfid()` kennt zwei Betriebsarten:

**Auf den Kartenbildschirmen** (`NfcRead`, `NfcWrite`, `WifiCard`) wird alle
250 ms mit `cardPresent()` gefragt – volles Zeitfenster des Lesers.

**Auf dem Startbild** läuft die Hintergrundabfrage im Abstand aus *Auto-NFC*
(1,5 s / 0,7 s / 0,3 s) und benutzt `cardPresentQuick()`.

Der Unterschied ist wichtig für die Bedienbarkeit: Liegt keine Karte auf,
wartet der MFRC522 nach dem REQA-Kommando, bis sein interner Timer abläuft.
`PCD_Init()` stellt dafür 0x03E8 = 1000 Schritte zu je 25 µs ein – **25 ms**,
in denen die Hauptschleife steht. Eine Karte antwortet weit schneller (Frame
Delay Time bei 106 kBit/s rund 86 µs), deshalb setzt `cardPresentQuick()` das
Zeitfenster für die reine Probe auf 80 Schritte (2 ms) herunter und
unmittelbar danach – noch vor der Kartenauswahl – wieder auf den
Ausgangswert. Authentifizierung, Lesen und Schreiben laufen dadurch
unverändert mit vollem Zeitfenster.

Eine liegen gebliebene Karte wird durch eine Sperre von 2,5 s
(`kRfidRepeatMs`) nicht ständig erneut ausgeführt. Ausgenommen ist die
Rückfrage einer PowerOff-Karte: die darf jederzeit durch erneutes Auflegen
bestätigt werden.

## Kartentypen

| Familie | Zugriff |
|---|---|
| NTAG213/215/216, MIFARE Ultralight | 4 Byte je Seite, NDEF-TLV ab Seite 4, kein Schlüssel |
| MIFARE Classic 1K/4K/Mini | 16 Byte je Block, NDEF-TLV ab Block 4, Sektor-Trailer werden übersprungen |

Bei Classic-Karten wird zuerst mit dem NDEF-Schlüssel `D3F7D3F7D3F7`
authentifiziert, ersatzweise mit dem Werksschlüssel `FFFFFFFFFFFF`. Der zuletzt
erfolgreiche Schlüssel wird pro Karte gemerkt, sonst kostet jeder Block einen
unnötigen Fehlversuch samt Neuauswahl.

**Sektor-Trailer und MAD werden nie beschrieben.** Eine Karte kann durch dieses
Programm also nicht unbrauchbar werden; eine unformatierte Classic-Karte ist
danach unter Umständen nur an diesem Gerät lesbar.

Nach einem fehlgeschlagenen Auth liegt die Karte im HALT-Zustand und antwortet
nur noch auf WUPA. `reselectCard()` weckt sie deshalb gezielt mit
`PICC_WakeupA()` und wählt sie neu aus – ein einfaches `PICC_IsNewCardPresent()`
(REQA) würde sie nicht mehr finden.

## Datenformat

Geschrieben wird immer ein einzelner NDEF-Textrecord, UTF-8, Sprachcode `en`:

```
TLV     : 03 <len> ... FE
Record  : D1 01 <plen> 54 | 02 'e' 'n' | <text>
          D1 = MB|ME|SR|TNF=1 (Well Known), 54 = 'T'
```

Der Puffer wird auf ein Vielfaches von 16 aufgefüllt, damit immer ganze Blöcke
geschrieben werden. Nach dem Schreiben liest `writeCardText()` die Karte zur
Kontrolle wieder ein und vergleicht den Text.

Beim Lesen wird zusätzlich das alte Rohformat mit der Kennung `C64UPATH`
erkannt, damit bereits beschriebene Karten weiter funktionieren.

Der Parser ist absichtlich tolerant: Manche Schreiber tragen eine falsche
Payload-Länge ein – der TeensyROM schreibt dort konstant 0x10, obwohl die
TLV-Länge stimmt. Beim letzten Record (ME-Flag) hat deshalb die TLV-Länge
Vorrang.

## Kommandokarten

```
CMD:RESET
CMD:REBOOT
CMD:MENU
CMD:POWEROFF=0      sofort ausschalten
CMD:POWEROFF=8      nachfragen, 8 s Zeit für die Bestätigung
CMD:POWEROFF        nachfragen mit der Geräteeinstellung "NFC-Cmd PowOff"
CMD:M5OFF           den Stick selbst ausschalten (auch CMD:DIALOFF)
CMD:CPU=10          CPU auf 10 MHz stellen
CMD:JOY             Joystickports umschalten (Normal <-> Swapped)
CMD:JOY=SWAPPED     Ports fest setzen; auch NORMAL, WASD1, WASD2
```

`parseCardCommand()` ist unempfindlich gegen Groß-/Kleinschreibung und
Leerzeichen. Ohne Argument gilt bei `POWEROFF` die Geräteeinstellung
*NFC-Cmd PowOff* (3/5/8/15 s), `0` bedeutet „ohne Nachfrage".

Die Rückfrage läuft über `app.cardPowerOffPending` samt UID und Ablaufzeit.
Bestätigt wird durch erneutes Auflegen **derselben** Karte oder durch einen
Tastendruck (`activateCurrent()` fängt das vor allem anderen ab).

## Was der Stick nicht kann

`processCard()` erkennt Pfadkarten, führt sie aber nicht aus:

```
app.rfidHint = "Programmkarte - dafuer fehlt die SD";
setModal("BRAUCHT SD-KARTE", ...);
```

Für einen Programmstart müsste die Datei von einer lokalen microSD gelesen und
per Streaming-Upload an den C64 geschickt werden. Beides gibt es nur in der
Core- und der Dial-Fassung.

# Wake on LAN

Ab c64u-Firmware 1.2 (Einstellung *Wake on LAN* unter *Power Settings*). Der Code
steht als Block direkt vor `markTargetMissing()`.

## MAC-Adresse

`wolLearnMac()` holt beim Übergang auf „verbunden + Auth ok“ einmal `/v1/info`
und liest `wifi_mac`. Geändert gespeichert wird sie in der NVS (Namespace
`c64unet`, Schlüssel `cmac`).
Geweckt wird nur über WLAN, an die MAC – nicht an die IP.

## Magic Packet

`wolSendMagic(rounds)`: 6 × `FF`, dann 16 × die MAC (102 Byte), per UDP an den
Broadcast des eigenen Netzes und an `255.255.255.255`, jeweils Port 9 und 7. Im
Direktmodus ist das eigene Netz das des Accesspoints (`softAPBroadcastIP()`).
Der erste Weckruf geht in drei Runden (20 ms Abstand), danach wiederholt
`wolService()` ihn alle 700 ms (`kWolRepeatEveryMs`) 30 s lang
(`kWolRepeatForMs`) als einzelne Runde ohne `delay()`, bis der c64u antwortet.
Grund: Ein schlafender c64u antwortet nicht einmal auf ARP und hört nur in
Abständen ins WLAN; ein einzelnes Bündel ging in Tests oft verloren. Parallel
wird nach 4, 8, 13, 20, 30 und 45 s angeklopft (`kWolRecheckMs`).

## Zustände und Bedienung

| Funktion | Bedeutung |
|---|---|
| `wolOnTargetMissing()` | setzt `gWolMissing` bei jedem Fehlschlag; im Direktmodus auch, wenn keine Station angemeldet ist |
| `wolCanAsk()` | `configReady()` und MAC bekannt – WLAN muss noch nicht stehen |
| `wolAvailable()` | zusätzlich `netReady()`; Voraussetzung zum Senden und für die automatische Rückfrage |
| `wolTileWakes()` | `wolCanAsk() && (gWolMissing \|\| !targetReachable)` – POWER weckt statt auszuschalten, auch direkt nach dem Start |
| `requestPowerOff()` | ohne erreichbaren c64u nur die Meldung *c64u NICHT ERREICHBAR* |

Rückfrage (`wolAskOpenNow/wolAskSelect/wolAskAnswer`): Vorauswahl JA, nur ein
Tastendruck nach dem Öffnen zählt, schließt nach 20 s (`kWolAskMs`, = NEIN).
Automatisch öffnet sie sich einmal pro Ausfall, 5 s nachdem der c64u fehlt
(`kWolAskDelayMs`), nur auf dem Hauptbildschirm. Im Direktmodus zusätzlich erst,
wenn eine Station 15 s angemeldet ist und kein c64u antwortet (`wolDirectReady()`).
Bedienung am Stick: Menüpunkt Wecken bzw. Joystick runter; B/Joystick wählt, PWR bestätigt, A = NEIN.

JA ohne WLAN setzt `gWolWakePending`; `wolService()` sendet, sobald `netReady()`
gilt, und verwirft die Vormerkung nach 60 s (`kWolPendingMaxMs`) oder wenn der
c64u von selbst antwortet.

# Kernal wechseln

`refreshKernalChoices()` liest `GET /v1/configs/C64 and Cartridge Settings/Kernal ROM`
und uebernimmt `presets` (hoechstens 24) als Auswahl, `current` als aktiven Kernal.
`setKernal()` setzt den Wert per `PUT …?value=`, sichert mit
`PUT /v1/configs:save_to_flash` und startet mit `PUT /v1/machine:reboot` neu.
Die Kartenkennung wird in `kernalIndexFromName()` erst genau, dann ohne
Gross-/Kleinschreibung, dann ohne Endung gesucht.

# Konfiguration speichern und laden

Format ist das `.cfg` des c64u (Abschnitt `[Kategorie]`, darunter `Eintrag=Wert`,
Werte unveraendert, auch fuehrende Leerzeichen). Die ReST-API kann keine Dateien
schreiben, deshalb laeuft der Dateizugriff ueber den FTP-Dienst des c64u
(Port 21, `anonymous`, Passwort = Netzwerkpasswort, `PASV`, `TYPE I`; nur `LIST`,
`RETR`, `STOR`). Funktionen: `ftpLogin`, `ftpPasv`, `ftpList`, `ftpRetr`, `ftpStor`.

- **Speichern** (`cfgSaveTo`): `GET /v1/configs` liefert die Kategorien, je Kategorie
  `GET /v1/configs/<Kategorie>`; daraus entsteht der Text, der per `STOR` abgelegt wird.
  Name `<Kernal>_<JJMMTT-hhmm>.cfg` (`cfgNewName`, max. 31 Zeichen, sonst nur der
  Zeitstempel, ohne Zeit `config`), Zeit per NTP (`configTzTime`, MEZ/MESZ),
  Doppelte erhalten `-2`, `-3` … (`cfgUniqueName`).
- **Laden** (`cfgLoadFile`): `RETR` (max. 32 KB), Umwandlung in JSON, `POST /v1/configs`
  (200 oder 400 = einzelne Eintraege abgelehnt), `save_to_flash`, `machine:reboot`.
- `Network Settings`, `Ethernet Settings` und `WiFi settings` werden in beiden
  Richtungen ausgelassen (`cfgSkipCategory`).
- Bildschirme `ConfigMenu`, `CfgAsk` (Ja/Nein, Vorwahl Ja; beim Backup Nein),
  `CfgBrowse` (Verzeichnisse, `[ hier speichern ]` bzw. `.cfg`-Dateien).
  Backup vor dem Laden: `aktuell_<Zeitstempel>.cfg` im Ordner der geladenen Datei.

# Firmware-Update aus dem Internet (OTA)

- **Partitionen:** `min_spiffs.csv` (zwei App-Plaetze zu 0x1E0000). NVS (0x9000) und
  otadata (0xe000) liegen wie bisher, Einstellungen ueberstehen den Wechsel; der
  Wechsel selbst braucht einmal USB/webflash.
- **Beschreibung:** `https://1mhz.de/M5-webflash/firmware/<variante>/ota.json`,
  Variante `stick-de` bzw. `stick-en` (`kOtaVariant`), Basis per Build-Flag
  `C64U_OTA_BASE_URL` aenderbar (http nur zum Testen):

```json
{ "variant": "stick-de", "version": "1.7.0", "size": 1371504,
  "sha256": "…", "sig": "<base64 DER>", "file": "firmware.bin" }
```

- **Signatur:** ECDSA P-256 / SHA-256 ueber `"<variant>|<version>|<sha256>"`, Pruefung
  mit mbedtls gegen den eingebauten oeffentlichen Schluessel `kOtaPubKey`. Variante
  und Version sind mitsigniert, damit weder ein fremdes Geraeteabbild noch ein
  umetikettierter Downgrade durchgeht. Der private Schluessel liegt nur auf dem
  Rechner des Maintainers (`~/.config/c64uremote/ota-signing-key.pem`).
- **Transport:** HTTPS mit `setInsecure()` – bewusst, Vertrauensanker ist die Signatur
  (die Zertifikatskette von Let's Encrypt wechselt). Strikte Weiterleitungen, 15 s Timeout.
- **Ablauf:** `otaCheck()` (nur Heimnetz) → `otaDownload()` streamt in 2-KB-Bloecken in
  den freien Platz (`Update`), rechnet SHA-256 mit und bricht bei Abweichung mit
  `Update.abort()` ab → `Update.end(true)` setzt den Startplatz → Neustart.
- **Automatische Suche** (`otaAutoService`, Einstellung *Update-Suche*, NVS `ota_auto`):
  hoechstens einmal am Tag (NVS `ota_day` = JJJJMMTT, Zeit per NTP), fruehestens 45 s
  nach dem Start, nur Heimnetz, nur auf dem Startbild nach 5 s ohne Eingabe und nur mit
  mindestens 45 KB freiem Block. Die Abfrage laeuft in einer eigenen Task
  (`otaAutoTask`, 12 KB Stack), damit die Anzeige weiterlaeuft; `otaCheck()` wartet auf
  sie. Ohne Internet neuer Versuch nach einer Stunde, ohne NTP einmal pro Einschalten.
  Es wird nur gemeldet (*UPDATE v…*), nie selbst installiert.
- **Bauen:** `build-webflash.sh` schreibt je Variante eine signierte `ota.json` neben
  die `firmware.bin` und prueft die Signatur gegen. Fehlt der Schluessel, entsteht
  keine `ota.json` (Warnung).

# Softwarearchitektur

## Zustandsmodell

`ScreenMode` steuert Darstellung und Eingabe:

| Zustand | Inhalt |
|---|---|
| `Home` | Logo / Effekte, Hintergrundabfrage des Lesers |
| `Menu` | Hauptmenü |
| `CpuMenu` | Taktstufen |
| `Status` | Verbindungsübersicht |
| `DisplaySettings` | Setup-Liste |
| `NfcMenu` | Untermenü NFC / RFID |
| `NfcRead` | Karte auflegen → Inhalt ausführen |
| `CmdPick` | Befehl für eine Karte auswählen |
| `NfcWrite` | Karte auflegen → Text schreiben |
| `WifiMenu` | Untermenü WLAN |
| `WifiCard` | Karte auflegen → Zugangsdaten lesen |
| `WifiSaved` | gespeicherte Netze, wahlweise im Löschmodus |
| `WifiPortal` | Setup-Accesspoint läuft |

## Navigation

Damit ein neuer Bildschirm nicht jedes Mal drei weitere `switch`-Zweige nach
sich zieht, laufen alle Eingaben über drei Funktionen:

```cpp
void moveSelection(int delta);     // blättern
void activateCurrent(uint32_t);    // auswählen / ausführen
void goBack(uint32_t);             // eine Ebene zurück
```

`listSelection()` liefert dazu Zeiger und Länge der Liste des aktuellen
Bildschirms. Tasten und MiniJoyC rufen nur noch diese drei Funktionen auf; die
Sonderfälle des Startbilds (Doppelklick = Reboot, Joystick hoch = Reset) stehen
direkt in der Tastenauswertung.

`activateCurrent()` fängt vor allem anderen eine offene PowerOff-Rückfrage ab.

## Rendering

Gezeichnet wird immer in ein `M5Canvas` und danach in einem Stück auf das
Display geschoben – dadurch flimmerfrei. Die Bildrate liegt bei rund 30 fps
(`kFrameMs = 33`).

Auf dem Startbild wird nur neu gezeichnet, wenn sich etwas geändert hat
(`app.home.frameDirty`) oder ein Effekt läuft. Die Effekte lesen aus
`plainLogoPixels`, dem vorgerenderten Logo; `boxedLogoPixels` enthält dieselbe
Grafik mit freigestelltem Innenbereich.

# ReST-Anbindung an den C64 Ultimate

Basis ist `http://<host>`, Zeitlimit 2,5 s. Ist ein Passwort hinterlegt, geht
es als Kopfzeile `X-Password` mit.

| Zweck | Methode und Pfad |
|---|---|
| Erreichbarkeit / Version | `GET /v1/version` |
| Reset | `PUT /v1/machine:reset` |
| Reboot | `PUT /v1/machine:reboot` |
| Ausschalten | `PUT /v1/machine:poweroff` |
| Ultimate-Menü | `PUT /v1/machine:menu_button` |
| Konfigurationsbaum | `GET /v1/configs` |
| CPU-Wert lesen | `GET /v1/configs/<Kategorie>/<Eintrag>` |
| CPU-Wert setzen | `PUT /v1/configs/<Kategorie>/<Eintrag>?value=<Wert>` |
| Joystickports lesen/setzen | dieselben `/v1/configs`-Pfade |

Den Pfad zur CPU-Einstellung sucht `resolveCpuPath()` einmalig im
Konfigurationsbaum – die Ultimate-Firmware benennt ihn je nach Version
unterschiedlich. Gelingt das nicht, greift eine fest eingebaute Ersatzliste der
üblichen Taktstufen.

Fuer die Joystickports gibt es keinen `machine:`-Befehl. Sie sind ebenfalls ein
Konfigurationseintrag, im Test *Joystick Swapper* in *U64 Specific Settings* mit
den Werten `Normal`, `Swapped`, `WASD Port 2`, `WASD Port 1`. `resolveJoyPath()`
sucht ihn nach demselben Muster (zuerst *U64 Specific Settings*, sonst alle
Kategorien nach einem Eintragsnamen mit „Joystick"). `joyTokenFromValue()` und
`joyValueFromToken()` rechnen zwischen Geraetewert und Kartenkuerzel um
(`WASD Port 1` <-> `WASD1`). Achtung beim Lesen des Quelltexts: alles andere
mit `joy` im Namen gehoert zum MiniJoyC am HAT-Port.

`refreshConnectionStatus()` fragt höchstens alle 15 s nach, zuerst ohne und
dann mit Passwort. Daraus ergeben sich die vier Zustände der Status-LED.

## Abgewiesene Verbindungen

Der HTTP-Server der Ultimate-Firmware nimmt jeweils nur eine Verbindung an und
weist weitere mit einem TCP-RST ab; `HTTPClient` meldet das als *connection
refused*. Beobachtet wurde das auch ohne ein zweites Gerät im Netz – es tritt
also sporadisch auf und ist kein Funk- oder Adressproblem.

Der eigentliche Aufruf steckt in `sendApiRequestOnce()`. `sendApiRequest()` ist
ein Mantel darum: Kommt keine Verbindung zustande
(`HTTPC_ERROR_CONNECTION_REFUSED`), folgen nach `kApiRetryDelayMs` bis zu zwei
weitere Versuche (`kApiConnectAttempts` = 3). Wiederholt wird **ausschließlich**
in diesem Fall – dann ist beim c64u nichts angekommen und ein Befehl kann sich
nicht doppeln. Lesefehler und HTTP-Fehlerstatus (4xx, 5xx) werden unverändert
durchgereicht.

Zusätzlich spart `refreshConnectionStatus()` eine Anfrage: Ohne hinterlegtes
Passwort wäre die zweite Abfrage byte-gleich mit der ersten, weil der Header
`X-Password` nur gesetzt wird, wenn überhaupt eines da ist. Das halbiert die
Grundlast auf dem c64u.

## Eigener HTTP-Weg (seit v1.4.0)

Alle Anfragen an den c64u – `sendApiRequestOnce()` – laufen nicht mehr über
`HTTPClient`/`WiFiClient`, sondern über kleine Funktionen auf lwIP-Sockets:

* `rawOpen()` baut die Verbindung nicht blockierend auf und schaut per
  `select()` ohne Wartezeit alle 2 ms nach; Frist `kHttpConnectTimeoutMs`
  (1,5 s), im Direktmodus `kHttpConnectDirectMs` (1 s).
* `rawSendAll()` schickt Anfrage in Stücken mit `MSG_DONTWAIT`.
* `rawReadResponse()` liest die Antwort, bis der c64u die Verbindung schließt
  (oder kurz nach dem letzten per `Content-Length` angekündigten Byte), und
  wertet Statuszeile, `Content-Length` und `chunked` aus. Schließt der c64u ohne
  Antwort, lautet der Fehler *connection lost*, bleibt die Antwort aus,
  *read Timeout*.

`rawHttpRequest()` fasst das für GET/PUT zusammen; jede Anfrage trägt
`Connection: close`. Hintergrund: Mit `HTTPClient` gingen im Heimnetz zeitweise
die meisten Abfragen verloren, während eine ohne Warten abgefragte Verbindung
zuverlässig durchkam.

`staSsid()` und `staRssi()` liefern Netzname und Signalstärke aus einem
Zwischenspeicher, der höchstens einmal pro Sekunde über
`esp_wifi_sta_get_ap_info()` erneuert wird. `WiFi.SSID()` fragt bei jedem Aufruf
den Treiber, und `targetHost()` braucht den Netznamen ständig (Erkennung des
Direktnetzes als Client). `directStationCount()` erfragt die Zahl der Stationen
im Direktmodus höchstens alle 500 ms.

### NFC-Funkfeld

Der MFRC522-Treiber lässt das 13,56-MHz-Feld nach `PCD_Init()` dauerhaft an.
`rfidFieldOn()` und `rfidFieldOff()` schalten es nur für die Kartenprobe
(`cardPresent()`, `cardPresentQuick()`, danach 5 ms Anlaufzeit für die Karte)
und für die Bearbeitung einer erkannten Karte ein; bei einer leeren Probe geht
es wieder aus. Vor jeder Netzwerkanfrage (`rawOpen()`) wird es
ebenfalls abgeschaltet – laut M5Stack teilen sich beim M5Dial RFID und WLAN die
Antenne, und das WLAN ist blockiert, solange das Feld an ist. Damit eine
liegen gebliebene Karte nicht bei jedem Einschalten des Feldes erneut
ausgeführt bzw. beschrieben wird, merkt sich `rfidHoldCard()` nach
`processCard()` ihre UID. `rfidHeldCardGone()` schaltet bei jeder Abfrage das
Feld kurz ein, liest die UID und schaltet sofort wieder ab; dieselbe Karte wird
ignoriert, erst zwei Fehlanzeigen in Folge oder eine andere Karte geben den Weg
frei. Beim M5Dial, dessen NFC-Antenne direkt neben
der WLAN-Antenne liegt, störte das dauerhaft eingeschaltete Feld den
WLAN-Empfang; hier spart das Abschalten vor allem Strom.

## Wiederverbinden mit mehreren Netzen

`beginWiFi()` schaltet nach jedem Versuch auf das nächste gespeicherte Profil
weiter. Ohne Gegenmaßnahme heißt das: Sind zwei Netze hinterlegt und nur eines
ist erreichbar, trifft es nach einem Aussetzer jedes zweite Mal das tote Netz
und kostet einen kompletten Wiederholungstakt (`kWiFiRetryMs`, 10 s).

`serviceWiFi()` merkt sich deshalb beim Verbinden über
`wifiProfileIndex(staSsid())` das Profil, mit dem es geklappt hat, und legt es
als nächsten Versuch fest; `gWifiNoted` sorgt dafür, dass das nur einmal je
Verbindung passiert. Nach einem Aussetzer geht der erste Versuch damit wieder an
das funktionierende Netz, das tote kommt nur dran, wenn das gute wirklich weg ist.

# Bedienlogik

## Tasten

| Taste | Startbild | Listen |
|---|---|---|
| A | Reset, zweimal innerhalb 300 ms = Reboot | `goBack()` |
| B | Ultimate-Menü | `moveSelection(+1)` |
| Power (kurz) | Menü öffnen | `activateCurrent()` |

Der Einzelklick auf A wird bewusst verzögert ausgeführt: Erst wenn nach 300 ms
kein zweiter Druck kommt, läuft der Reset. Anders ließen sich Reset und Reboot
nicht auf dieselbe Taste legen.

## Blockierende Aufrufe

Zwei Stellen halten die Hauptschleife bewusst an:

- **HTTP-Anfragen** bis zu 2,5 s
- **Warten auf die WLAN-Verbindung** nach einer WLAN-Karte bis zu 8 s
  (`kWifiCardConnectMs`), mit vorher gezeichneter Meldung *VERBINDE…*

In beiden Fällen ist eine kurze Blockade der ehrlichere Weg: Der Nutzer soll
das Ergebnis sehen, nicht ein Menü, das sich weiterbedienen lässt, während im
Hintergrund noch nichts feststeht.

## PowerOff-Absicherung

Ausschalten ist an drei Stellen abgesichert:

1. Menüpunkt und Joystick-Runter fragen immer nach – zweiter Druck innerhalb
   von 2 s (`kPowerOffConfirmMs`)
2. Befehlskarten mit Abfrage: erneutes Auflegen oder Tastendruck innerhalb von
   3–15 s
3. `CMD:POWEROFF=0` schaltet ohne Nachfrage – wer das anlegt, will es so

# Persistenz

| Was | Wo |
|---|---|
| Anzeige- und Bedieneinstellungen | NVS `c64uremote` |
| WLAN-Profile, Host, Host-Passwort | NVS `c64unet` |
| Erkanntes Board | NVS, von M5GFX selbst verwaltet |

*Factory Reset* im Setup betrifft nur `c64uremote`. Die Netzdaten löscht man
über *WLAN → Alle löschen*, alles zusammen mit `pio run -t erase`.

# Projektstruktur

```
M5StickC_Plus2_C64uRemote/
├── platformio.ini            Board, Bibliotheken, Partition, Upload
├── README.md
├── LICENSE                   MIT - Karl Prosser, Martin Oswald
├── .vscode/                  empfohlene Erweiterungen, Editor-Einstellungen
├── docs-src/                 Markdown-Quellen der Handbücher
├── doc/                      fertige Handbücher (PDF)
├── src/                      deutsche Fassung
│   ├── main.cpp              gesamte Firmware
│   ├── build_env.h           Zugangsdaten (nicht versionieren)
│   ├── build_env.h.example   Vorlage
│   └── 1MHz_logo_rgb565.h    Logo als RGB565-Feld
└── src-en/
    └── main.cpp              englische Fassung, Code identisch
```

Abhängigkeiten: M5Unified, M5GFX, ArduinoJson und der I²C-Treiber
`kkloesener/MFRC522_I2C`. Für den MiniJoyC gibt es bewusst keine Bibliothek –
die vier benötigten Zugriffe stehen direkt im Quelltext.

# Fehlerdiagnose

**Bildschirm bleibt dunkel.**
`platformio.ini` gegen das Kapitel *Board-Einstellungen* prüfen. Im seriellen
Monitor muss `[Autodetect] M5StickCPlus2` stehen. Hilft das nicht:
`pio run -t erase`, dann neu flashen.

**Meldung *WENIG SPEICHER*.**
Die Logo-Caches passten nicht in den Speicher. Prüfen, ob
`-DBOARD_HAS_PSRAM` gesetzt ist; im Monitor steht sonst `logo cache alloc
failed` samt freiem Heap.

**Unter *NFC / RFID* steht überall *kein NFC*.**
Der Leser wurde beim Start nicht gefunden. Grove-Stecker prüfen; im Monitor
steht `RFID2 nicht gefunden`. Der Leser wird nur einmal beim Start gesucht –
nach dem Anstecken also neu starten.

**Karten werden gelesen, aber nicht geschrieben.**
Bei MIFARE Classic sind die Datenblöcke unter Umständen mit einem fremden
Schlüssel gesichert. Das Programm probiert nur den NDEF- und den
Werksschlüssel; ein Wörterbuchangriff steckt bewusst nur in der Core-Fassung.

**Das Setup-Portal geht nicht auf.**
Manche Telefone verwerfen ein WLAN ohne Internetzugang selbsttätig. Dann in den
WLAN-Einstellungen „trotzdem verbunden bleiben" wählen und `192.168.4.1`
von Hand im Browser eingeben.

# Quellen

- Originalprojekt: Karl Prosser (@klumsy),
  <https://github.com/ReadyOS-C64/C64uRemote>
- Ultimate-Firmware und ReST-API: <https://1541u-documentation.readthedocs.io>
- M5Unified / M5GFX: <https://github.com/m5stack/M5Unified>
- MFRC522-I²C-Treiber: <https://github.com/kkloesener/MFRC522_I2C>
- Diese Fassung: Martin Oswald (@mad), <https://1MHz.de>

# Lizenz

C64uRemote steht unter der **MIT-Lizenz**. Der vollständige Lizenztext liegt als
Datei `LICENSE` im Projektstamm.

Ursprung ist das Projekt **C64uRemote von Karl Prosser (@klumsy)**,
<https://github.com/ReadyOS-C64/C64uRemote>, das er unter der MIT-Lizenz
veröffentlicht hat. Diese Fassung ist eine daraus abgeleitete Erweiterung und
steht unter denselben Bedingungen:

* Copyright (c) 2026 Karl Prosser – Originalprojekt
* Copyright (c) 2026 Martin Oswald (@mad, <https://1MHz.de>) – Portierung und Erweiterungen

Die MIT-Lizenz erlaubt es, die Software zu benutzen, zu verändern und
weiterzugeben, auch kommerziell. Einzige Bedingung: **Copyright-Vermerk und
Lizenztext müssen erhalten bleiben** und jeder Kopie beiliegen. Eine
Gewährleistung oder Haftung ist ausgeschlossen.

Die eingebundenen Bibliotheken haben ihre eigenen Lizenzen: M5Unified und M5GFX
(MIT, © M5Stack), ArduinoJson (MIT, © Benoit Blanchon) sowie MFRC522_I2C
(<https://github.com/kkloesener/MFRC522_I2C>). Sie werden beim Bauen von
PlatformIO geladen.

# Entstehung

Portierung, Erweiterungen und Handbücher sind mit Unterstützung von Claude
(Anthropic) entstanden. Konzept, Idee, Hardware-Entscheidungen und sämtliche
Tests auf den echten Geräten: Martin Oswald (@mad).
