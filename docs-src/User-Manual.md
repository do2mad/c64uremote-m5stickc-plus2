% C64uRemote for the M5StickC Plus2
% User Manual
% Version 1.0

# Welcome

C64uRemote turns an **M5StickC Plus2** into a pocket-sized remote control for
the **Commodore 64 Ultimate (c64u)** and the **Ultimate64 Elite-II**. Over
Wi-Fi it drives the machine: reset, reboot, power off, open the Ultimate menu
and change the CPU speed.

The optional **Unit RFID2** on the Grove port adds the thing that makes the
little stick genuinely practical: you set up its **Wi-Fi with an NFC card**. A
card written on the M5Dial or the M5Stack Core goes onto the reader, and the
stick takes over network and password — it never has to go back to a computer.
The same **command cards** as on the other devices work here too, and the stick
can write cards itself.

What it cannot do is start games from a card — it has no memory card. See the
*NFC cards* chapter.

This project builds on the original idea by Karl Prosser (@klumsy) and was
extended for the M5StickC Plus2 by Martin Oswald (@mad, 1MHz.de).

# What you need

**Required:**

- An M5StickC Plus2
- A Commodore 64 Ultimate or Ultimate64 Elite-II on the same Wi-Fi

**Optional, for NFC cards:**

- A **Unit RFID2** (WS1850S) on the Grove port (HY2.0-4P)
- NFC cards: NTAG215 recommended, NTAG213/216 and MIFARE Classic also work

**Optional, for input:**

- A **Hat MiniJoyC** on the HAT port

Both add-ons are detected at power-up. If one is missing, everything else keeps
working. RFID2 and MiniJoyC sit on separate connectors and do not interfere, so
you can use both at once.

# First setup

## Installing the firmware – without a development environment

The ready-made firmware can be installed straight from the browser, with no VS
Code or PlatformIO: open **https://1mhz.de/M5-webflash/** in **Chrome** or **Edge** on a computer
(Safari and Firefox cannot do USB), connect the Stick with a USB **data** cable,
pick device and language and click *Install*. The same page also
installs every later update – from version 1.7.0 on this also works directly on
the device (chapter *Firmware update from the internet*).

The firmware from the page contains no credentials. Set up WiFi and the c64u
address on the device afterwards as described below. If the connection fails,
the hints on the page will help.

Before the stick can find your C64, the Wi-Fi credentials and the address of
the C64 have to be stored once. There are two ways to do that, and neither
needs **reflashing**:

1. Present a **Wi-Fi card** (requires the RFID2)
2. Start the **setup portal** and fill in a form in your browser

Both are covered in the *Setting up Wi-Fi* chapter. The data goes into internal
storage and survives every restart.

If you prefer to supply the credentials at build time, put them into
`build_env.h` (see the technical documentation). They then act as the initial
values for the very first start and are overridden by anything you set on the
device later.

On the first start with no network stored the stick reports **WLAN
EINRICHTEN** (set up Wi-Fi). If the network is known but the C64 address is
missing, it reports **HOST FEHLT** (host missing).

## The MiniJoyC status LED

With a MiniJoyC attached, its RGB LED shows the overall state without opening
any menu:

| LED | Meaning |
|---|---|
| **green** | connected, C64 answers, password accepted |
| **blue** | Wi-Fi up, but the C64 does not answer |
| **blue, blinking** | C64 reachable, but the password is wrong |
| **red** | no Wi-Fi connection |

Brightness and on/off are in *Settings*.

# Operation

The M5StickC Plus2 has three buttons: the **large button on the front** (A),
the **small button on the side** (B) and the **power button** on the left.

| Button | On the home screen | In lists and menus |
|---|---|---|
| **A** (large, front) | Reset. Twice in quick succession = reboot | One level back |
| **B** (side) | Open the Ultimate menu | Next entry |
| **Power** (short) | Open the menu | Select / execute |

Holding the power button switches the stick itself off — that is a hardware
function and has nothing to do with the C64.

## With a MiniJoyC

With a MiniJoyC attached it gets more comfortable:

| Input | On the home screen | In lists and menus |
|---|---|---|
| **Left** | – | One level back |
| **Right** | Open the menu | Select / execute |
| **Up** | Reset | Previous entry |
| **Down** | Power off (asks first) | Next entry |
| **Press stick** | Ultimate menu | Ultimate menu |

If the MiniJoyC is unplugged while running, the stick reports *MINIJOYC
OFFLINE* and carries on with the buttons.

# The home screen

The home screen shows the 1MHz logo — either calm or with changing effects
(*Water*, *RotoZoom*, *SineWave*, *Ripple*, *Raster*). Which effects run and
for how long is set in *Settings*.

Unless *Auto-NFC* is *Off*, the stick polls the card reader in the background
here. A card is picked up straight away, without going into any menu first —
the most convenient way in daily use.

# The menu

A press of the power button (or joystick right) opens the menu:

| Entry | What it does |
|---|---|
| **PowerOff** | switch the C64 off — asks once |
| **CPU Speed** | pick a clock speed, the list comes from the c64u |
| **Kernal** | switch the C64 Kernal ROM (e.g. JiffyDOS, DolphinDOS) |
| **Config** | save or load the c64u configuration |
| **NFC / RFID** | read and write cards |
| **WLAN** | set up and manage networks |
| **Joystick Swap** | swap the joystick ports on the C64 (Normal ↔ Swapped) |
| **Status** | Wi-Fi, reachability, password, CPU, address |
| **Settings** | all settings |

**PowerOff** shows *POWER OFF? NOCHMAL!* — a second press within two seconds
really switches off, anything else cancels.

# Changing the CPU speed

*CPU Speed* shows the current value at the top and below it the list of steps
your c64u actually offers. The stick queries them when the screen opens; if it
is not connected at that moment, it shows a fallback list.

Select and execute — the new value is shown briefly and taken over at the top.

# Swapping the joystick ports

Some games expect the joystick in port 1, others in port 2. Instead of moving the
cable, the mapping can be swapped inside the C64.

Choose **Joystick Swap** from the menu — every press toggles between *Normal* and
*Swapped*, and *JOY Swapped* or *JOY Normal* appears briefly.

*Settings → c64u Joystick* shows the current state and steps through every value
your C64 offers: besides *Normal* and *Swapped* there may be *WASD P1* and
*WASD P2*, depending on the firmware — the keyboard then drives that port.

This is the mapping **inside the C64**, not the MiniJoyC on the stick. The
Ultimate firmware has no dedicated remote command for it; the stick sets the
*Joystick Swapper* item in the C64 configuration, exactly like the clock speed.
The state therefore survives until it is changed again.

# Switching the Kernal

The **Kernal** menu lists every Kernal ROM on your c64u – the Stick reads the list
straight from the device. The active Kernal is shown at the top.

Pick one with **B**, **PWR** sets it. The Stick sets it, **saves it to the c64u's
flash** and restarts the C64. The new Kernal therefore stays active after power-off.
If it is already active, only *KERNAL IS ACTIVE* appears.

Copy new Kernal ROMs to the c64u as usual (folder `/Flash/roms`) and they show up in
the Stick as well.

# Saving and loading the configuration

**Config** saves the complete c64u configuration to a file or loads a saved one
back – for example one configuration per game or demo.

The files live **on the c64u** in its own format (`.cfg`), like *Save to file* in
the c64u menu. You can therefore also load and rename them in the c64u menu, and the
Stick loads files you saved on the c64u.

Requirement: on the c64u, the **FTP File Service** under *Network Settings* is
enabled (factory default). The Stick reads and writes the files through it.

## Saving

In the questions, choose with **B**, **PWR** confirms, **A** goes back.

1. Choose **Config → Save**.
2. Question *save in /Flash/config?* – **Yes** (default) saves there right away.
3. **No, choose directory** shows the folders of the c64u. **PWR** opens a folder,
   *.. back* goes up one level, **[ save here ]** stores the file in the open folder.

The file name is made of the active Kernal plus date and time, e.g.
`C64DolphinDos26_261227-1405.cfg` (year, month, day – hour, minute). If the name
would be longer than 31 characters, only the date is used. If the name already
exists, `-2` is appended. The Stick gets the time from the internet.

## Loading

1. Choose **Config → Load**.
2. Question *load from /Flash/config?* – **Yes** shows the files there, **No** lets
   you look in another folder.
3. Pick a file.
4. Question *back up current config first?* – default **No**. With **Yes** the
   current configuration is written to `current_<date>.cfg` in the same folder first.

The Stick then sets all values, **saves them to the c64u's flash** and restarts the
C64. The loaded configuration therefore stays after power-off.

## Good to know

- The **Network**, **Ethernet** and **WiFi** sections are always left out when
  saving and loading, so a configuration can never change the c64u in a way that
  locks the Stick out.
- A file may contain only part of the settings, e.g. just the Kernal – then only
  that part changes.
- A card does it without asking, see *Command cards*.

# Setting up Wi-Fi

The stick remembers **up to four networks**. At power-up it scans briefly and
connects to the known network with the best signal. If that fails, it works
through the remaining ones while running.

## Way 1: present an NFC card

This is the quickest route, and the actual reason for putting an RFID2 on the
stick.

A Wi-Fi card is most easily created on the **M5Dial** or the **M5Stack Core**
(there: *WLAN → Auf NFC-Karte*). Hold that card against the stick — done.

Two options:

- **On the home screen**, if *Auto-NFC* is on: simply present the card.
- Via *NFC / RFID → Karte lesen* or *WLAN → Von NFC-Karte*.

The stick takes over network and password, stores both and connects
immediately. It waits up to eight seconds for the result and reports *WLAN
AKTIV* together with its IP address, or *NETZ NICHT DA*. If it is already
connected to exactly that network it reports *SCHON VERBUNDEN* and leaves
everything alone — so a card left lying on the reader does no harm.

## Way 2: the setup portal

Without a card it works through a private access point:

*WLAN → Setup-Portal*

The stick then shows:

| | |
|---|---|
| **Network** | `C64uRemote-Setup` |
| **Password** | `c64ultimate` |
| **Browser** | `192.168.4.1` |

Join that network with a phone or laptop, open the address in a browser and
fill in the form: Wi-Fi name, Wi-Fi password, the address of the c64u and — if
set — its password. After *Speichern* (save) the stick shuts the access point
down and connects to the new network. The browser connection breaking off in
the process is normal.

A password field left empty keeps the previous value — so you can change the
C64 address without retyping the Wi-Fi password.

If the portal is not used for five minutes it closes by itself. A press of
**A** closes it immediately.

## Managing networks

| Entry | What it does |
|---|---|
| **Direct mode** | Own WiFi without a router, the c64u connects directly (see chapter *Direct mode*) |
| **Direct net** | Address range of the direct network: `192.168.4.x` or `192.168.2.x` |
| **Gespeichert** | list of all networks. Selecting one connects to it |
| **Auf NFC-Karte** | writes the most recently used credentials to a card |
| **Netz loeschen** | drop a single network from the list |
| **Alle loeschen** | clear the whole list |

In the list, *aktiv* marks the network the stick is currently connected to. When
a fifth network is added, the least recently used one drops out.

# Direct mode: no router, e.g. at meetings

At a meeting there is often no WiFi – or one you would rather not put the
c64u on. For this case the Stick opens a small WiFi network of its own and the
c64u connects to it directly. No router is needed.

| | |
|---|---|
| **Network name (SSID)** | `C64uRemote-Direct` |
| **Password** | `c64ultimate` |
| **Stick** | `192.168.4.1` |
| **c64u** | `192.168.4.64` |

## Once on the c64u

The c64u can only remember **one** WiFi network. In the Ultimate menu, enter
the direct network's name and password in the network/WiFi settings and leave
address assignment on **DHCP**. Back home, enter your home network on the c64u
again.

## On the Stick

Under **Menu → WiFi**, select *Direct mode*. The Stick leaves its normal WiFi,
starts the direct network and shows a page with everything the c64u needs:
network name, password, the c64u's address and the connection state
(*waiting for the c64u*, *c64u connected*).

As soon as the c64u joins, it gets the address `192.168.4.64` and the Stick
checks right away whether it answers. After that everything works as usual.
The c64u's stored home address is left untouched.

If another device (a phone, say) joins first, it gets `.64` and the c64u the
next address. That is not a problem: the Stick then tries the connected devices
one after another until the c64u answers. The address it found is shown on the
direct mode page and in the status display.

Direct mode stays set after switching off – the Stick starts straight into the
direct network next time.

**Switching off:** On the direct mode page, press **Power briefly** (with MiniJoyC: **right**). **A** only goes back to the WiFi menu; direct mode keeps running. The Stick then reconnects to the stored WiFi.
The same happens when you pick a network under *Saved* or present a WiFi card.

## Address range

*Direct net* switches between `192.168.4.x` and `192.168.2.x`. The Stick
always has `.1`, the c64u `.64`. If direct mode is running, the network
restarts right away; the c64u reconnects by itself.

## Several devices at one table

If two remotes open a direct network at the same time, they need different
network names – otherwise a c64u may join the wrong device. That is what
*Direct no.* in the WiFi menu is for: every press steps from *-* (no number,
`C64uRemote-Direct`) through `C64uRemote-Direct-1` to `-9` and back again. Each
number also uses its own radio channel (1, 6 or 11) so the networks do not
disturb each other.

On the c64u you enter exactly this network name – the direct mode page shows
it. If direct mode is running, the network restarts with the new name right
away.

## Switching by card

*NFC / RFID → CMD card* offers three command cards for direct mode: first the network
currently set, then the other one (`192.168.4.x` or `192.168.2.x`), last
*Direct mode off*. The card then carries `CMD:DIRECT=192.168.4`,
`CMD:DIRECT=192.168.2` or `CMD:DIRECT=OFF`. Presenting it switches right away;
if direct mode is already running with that network, nothing happens – so the
card may stay where it is.

## More devices on the direct network

- **A phone or notebook** can join the direct network as well. The c64u's web
  interface is then at `http://192.168.4.64`.
- **A second M5 remote** joins like any other WiFi, most easily with a WiFi
  card `WIFI:S:C64uRemote-Direct;T:WPA;P:c64ultimate;;`. When it recognises
  the direct network, it addresses the c64u at `.64` automatically – its home
  address stays stored. Only **one** device switches direct mode on.

## Good to know

- The direct network draws a little more power than normal WiFi operation,
  because the radio has to stay on all the time.
- The range is fine for a table, less so across a hall.

# NFC cards

Everything about cards lives under *NFC / RFID*:

| Entry | What it does |
|---|---|
| **Karte lesen** | present a card, its content is executed |
| **CMD-Karte** | pick a command and write it to a card |
| **WLAN auf Karte** | write the most recently used Wi-Fi credentials to a card |

Without a reader all three show *kein NFC* and a press reports *KEIN RFID2*.

## Reading a card

The stick works out for itself what is on the card:

- **Wi-Fi card** → take over the network and connect
- **Command card** → run the command right away
- **Game card** → the notice *BRAUCHT SD-KARTE* (needs an SD card)

The most comfortable way is to switch *Auto-NFC* on and present the card on the
home screen.

## Command cards

Instead of a game, a card can carry a command for the C64. Such a card is
surprisingly handy in daily use: one card for "reset", one for "Ultimate menu",
one for "off".

Available commands:

| Command | Effect |
|---|---|
| **Reset** | reset the C64 |
| **Reboot** | cold start |
| **Ultimate Menu** | open the Ultimate menu |
| **PowerOff direkt** | switch off immediately, no prompt |
| **PowerOff with prompt** | switch off, but only after confirmation |
| **CPU x MHz** | set a clock speed |
| **Swap Joystick** | toggle the joystick ports (Normal ↔ Swapped) |
| **Joystick Normal / Swapped / WASD P1 / WASD P2** | set the port mapping to a fixed value |
| **Kernal …** | Switches the Kernal permanently and restarts the C64 |
| **Config …** | Loads a configuration from the c64u permanently and restarts |

## Creating a command card

1. Choose *NFC / RFID → CMD-Karte*.
2. Pick the command from the list. The stick fetches the joystick mappings and
   the CPU steps from the c64u beforehand; *JOY* or *CPU* is shown on the
   right. After them come the Kernal ROMs (*KRN*) and the files from
   `/Flash/config` (*CFG*).
3. Present a card. *KARTE OK* means: written and read back for verification.

A card can be rewritten as often as you like. The content stays a plain NDEF
text record — any NFC app on a phone can read and display such a card.

## PowerOff with a prompt

A card that switches the C64 off immediately can be unpleasant if it ends up on
the reader by accident. Hence the variant with a prompt:

- Present the card → *POWER OFF? NOCHMAL!*
- Within the time window **present the same card again** or press a button →
  the C64 goes off
- Do nothing → nothing happens

The length of the window is set in *Settings → NFC-Cmd PowOff* (3, 5, 8 or 15
seconds, 8 s by default). The time is written into the card when it is created.


## Switching the Stick off by card

A card holding `CMD:M5OFF` switches the **Stick itself** off – without a
prompt, because presenting the card is already a deliberate act. On battery it
goes off completely; with USB attached it only goes into deep sleep and starts
again with the power or reset button. So that a card still lying on the reader
at power-up does not switch the device off again right away, it is ignored for
the first eight seconds after start (*REMOVE CARD*). The same card also switches
an M5Dial off.

## What is on the card

For anyone who would rather write cards with a phone app: the text is plainly
readable.

```
CMD:RESET
CMD:REBOOT
CMD:MENU
CMD:POWEROFF=0      switch off immediately
CMD:POWEROFF=8      ask first, 8 s to confirm
CMD:M5OFF           switch the Stick itself off
CMD:CPU=10          set the CPU to 10 MHz
CMD:JOY             toggle the joystick ports
CMD:JOY=SWAPPED     set the ports fixed; also NORMAL, WASD1, WASD2
CMD:DIRECT=192.168.4  switch direct mode on with this network
CMD:DIRECT=OFF      direct mode off, back to the stored WiFi
CMD:KERNAL=JiffyDOS_C64.bin   switch the Kernal (permanent, reboot)
CMD:CFG=JiffyDos601.cfg      load a configuration (permanent, reboot)
```

Case and spaces do not matter. The M5Dial and M5Stack Core use the same format —
one card works on every device.

Wi-Fi cards use the scheme from the Wi-Fi QR code:

```
WIFI:S:MyNetwork;T:WPA;P:secret;;
```

## Why there are no game cards

A game card holds the **path of a program file**. To turn that into a running
game, the device has to fetch the file from its own microSD card and send it to
the C64. The M5StickC Plus2 has no card slot — so it reports *BRAUCHT
SD-KARTE* for such a card.

The card itself is left completely untouched and stays valid; it belongs on the
M5Dial or the M5Stack Core. The other way round: command and Wi-Fi cards behave
identically on all four devices.

# Waking the c64u (Wake on LAN)

From c64u firmware **1.2** on, the c64u can be woken over WiFi – the Stick sends
a wake-up call for it. Set it up once:

1. On the c64u, enable **Wake on LAN** under **Power Settings** in the menu.
2. Connect the Stick to the c64u once while it is switched on. The Stick then keeps
   the c64u's WiFi address (MAC) – nothing else is needed.

The wake-up goes over WiFi, to the MAC address, not to the IP address.

## Waking

If the c64u is off or cannot be reached, POWER wakes instead of switching off.
The menu item **PowerOff** then reads **Wake**. Selecting it – or pushing the joystick down – opens the request. This also applies right after switching the Stick on, as long as the
c64u has not answered yet.

The request reads **"Wake c64u?"** with NO and YES (YES preselected).
**B** or the **joystick** selects NO/YES, **PWR** or the **joystick button** confirms, **A** answers NO. The selected button is filled in colour (YES green, NO red); below it the box says what **PWR** will do.

After **YES**, *WAKE-UP SENT* appears. The Stick repeats the wake-up call every
0.7 seconds for 30 seconds until the c64u answers – a sleeping c64u only listens
to the WiFi at intervals. **One YES is enough**; it may take a few seconds until
the c64u starts up.

If the Stick's WiFi is not up yet (right after switching on), *WAKE-UP FOLLOWS WHEN
WIFI IS UP* appears. The call then goes out by itself as soon as the connection
is there.

If the c64u drops out during operation, the request opens **once by itself**
after a few seconds. If it stays unanswered for 20 seconds, it closes again –
that counts as NO. Nothing is ever woken without confirmation.

## In direct mode

Waking also works in direct mode; the call then goes into the Stick's own WiFi.
If no c64u is logged in, POWER reads WAKE right away. The request only opens by
itself there when a device is logged in (the sleeping c64u) and no c64u answers
for 15 seconds. Whether waking works depends on whether the sleeping c64u stays
logged in to the direct network.

## Good to know

- If the Stick cannot wake at all – the c64u's MAC is not known yet or no WiFi is
  set up –, POWER reports *c64u NOT REACHABLE*.
- While the c64u is running, POWER stays the normal power-off with confirmation.

# Firmware update from the internet

From version 1.7.0 on, the Stick fetches new firmware itself – no computer needed.

1. Choose **Settings → Firmware update**. The installed version is shown at the top.
2. The Stick asks 1mhz.de. It shows *up to date* or the new version and its size.
3. **PWR** to install it. A bar shows the progress, then the Stick restarts.
   Settings and WiFi data are kept.

The update works on the home network only, not in direct mode (no internet there).

**Automatic check:** with *Settings → Update check* set to *On* (factory default), the
Stick looks by itself **once a day** – in the background, shortly after it has
connected and is on the home screen. If there is a new version, *UPDATE v…* appears
briefly, the **Settings** menu entry turns blue and *Firmware update* shows *new …*. It never installs by itself, only after
you confirm it in the menu.

**Security:** every firmware is digitally signed. The Stick checks the signature and
the checksum and installs only firmware that comes from the project and was built for
exactly this device and language. If the download breaks off, the current firmware
stays untouched.

**Needed once:** the update requires a new layout of the Stick's memory. Coming from
a version before 1.7.0, install 1.7.0 **once** through the webflash page (see
*Flashing the firmware*). When asked whether to erase the device, choose *not to
erase* and your settings are kept. All later updates then go through the menu.

# Settings at a glance

Every setting is saved immediately and survives a restart.

## NFC

| Entry | Choices |
|---|---|
| **Auto-NFC** | background polling interval on the home screen: *Off*, *1.5s*, *0.7s*, *0.3s* |
| **NFC-Cmd PowOff** | default prompt time for a PowerOff command card: 3, 5, 8, 15 s |

A shorter interval reacts faster but draws slightly more power. *Off* disables
background polling entirely; cards then only work through *NFC / RFID → Karte
lesen*.

## Display

| Entry | Choices |
|---|---|
| **Animations** | turn home screen effects on or off |
| **Effect** | *Auto* or one fixed effect |
| **Anim Speed** | *Slow*, *Normal*, *Fast* |
| **Effect Time** | how long an effect runs |
| **Static Time** | how long the calm logo sits in between |
| **Brightness** | display brightness |

## MiniJoyC

| Entry | Choices |
|---|---|
| **Joy Overlay** | small readout of the joystick values on/off |
| **Joy LED** | status LED on/off |
| **Joy LED Bright** | LED brightness |
| **Joy Threshold** | how far the stick must move for a direction to count (40–100) |

## Other

| Entry | Choices |
|---|---|
| **c64u Joystick** | port mapping in the C64: *Normal*, *Swapped*, and depending on firmware *WASD P1* / *WASD P2* |
| **Firmware update** | Looks for new firmware on the internet and installs it (see the *Firmware update from the internet* chapter) |
| **Update check** | *On* = look once a day in the background and report (factory default), *Off* = manual only |
| **Factory Reset** | all settings back to their defaults |

*Factory Reset* only touches the settings. Stored Wi-Fi credentials survive —
those are cleared under *WLAN → Alle loeschen*.

# Frequently asked questions

**Now and then *Not reached* or *Not verified* shows up and clears again.**
The HTTP server in the c64u occasionally refuses a connection ("connection
refused") although network and address are fine – this happens even with only a
single device on the network. Since v1.2.1 the firmware retries a refused call
by itself after a short pause, so you will usually not notice. If it stays that
way, restarting the c64u helps.

**The c64u keeps dropping out although the Stick has good reception.**
Since v1.4.0 this should no longer happen: the connection to the c64u was
reworked thoroughly (see CHANGELOG), and the c64u runs just as reliably on WiFi
as on a LAN cable. For
meetings without a router there is direct mode; there the c64u talks to the
Stick directly.
If the c64u cannot be reached at all after many network changes although its
menu shows a connection: unplug its power briefly. Switching it off and on with
the button was not enough in that case.

**The screen stays dark.**
That is almost always the board setting at build time, not the hardware. See
the technical documentation, chapter *Build environment*.

**The stick does not find the C64.**
Check *Status*. *Disconnected* means no Wi-Fi. *Not reached* means the address
is wrong or the C64 is off. *Auth failed* means the c64u password is wrong.

**After presenting a Wi-Fi card it says *NETZ NICHT DA*.**
The credentials are stored anyway. The stick keeps trying in the background;
often the network is simply slower than the eight second wait.

**A card is not recognised.**
Move the card a little — the RFID2 antenna sits centred under the case. If
*NFC / RFID* shows *kein NFC* everywhere, the reader was not found at startup:
check the plug and restart the stick.

**The same card keeps triggering over and over.**
It does not: a card left on the reader is only accepted again after two and a
half seconds. Only the prompt of a PowerOff card may be confirmed straight
away.

**Can I create cards on the stick and use them on the M5Dial?**
Yes. Command and Wi-Fi cards are interchangeable between all four devices.

# License

C64uRemote is released under the **MIT License**. The full text is in the file
`LICENSE` in the project root.

It originates from **C64uRemote by Karl Prosser (@klumsy)**,
<https://github.com/ReadyOS-C64/C64uRemote>, which he published under the MIT
License. This version is a derivative work and is released under the same terms:

* Copyright (c) 2026 Karl Prosser – original project
* Copyright (c) 2026 Martin Oswald (@mad, <https://1MHz.de>) – port and extensions

The MIT License allows you to use, modify and redistribute the software,
including commercially. The only condition: **the copyright notice and the
license text must be kept** and included with every copy. There is no warranty
and no liability.

The libraries used carry their own licenses: M5Unified and M5GFX (MIT,
© M5Stack), ArduinoJson (MIT, © Benoit Blanchon) and MFRC522_I2C
(<https://github.com/kkloesener/MFRC522_I2C>). PlatformIO fetches them at build
time.

# How this was made

The port, the extensions and these manuals were written with the help of
Claude (Anthropic). Concept, idea, hardware decisions and every test on real
devices: Martin Oswald (@mad).
