# AtomSpectra → ESP32-S3 → Web UI

> **Unofficial project.** Not affiliated with, endorsed, sponsored or approved by KB Radar.
> Atom Spectra is a designation of its owner; used here only to identify compatibility.
>
> **Неофициальный проект.** Не связан с компанией КБ Радар и не одобрен, не спонсирован ею.
> Atom Spectra — обозначение его владельца; используется только для указания совместимости.

> **Not a measuring instrument.** This software and devices built with it are not a verified (legally calibrated) measuring instrument. Readings are for information only and are not grounds for official compliance conclusions.

[🇷🇺 Русская версия](README.md) · **🇬🇧 English**

A WiFi gateway for the **KB Radar "Atom Spectra"** gamma spectrometer, built on the ESP32-S3 with USB OTG Host.

It connects to the spectrometer over **USB** (not BLE!), receives the 8192-channel spectrum
in real time, and displays it in your browser — with axes, a logarithmic scale,
energy calibration in keV, and export to the **BecqMoni**, **InterSpec**, **N42.42**
and **LSRM** formats.

![ESP32-S3](https://img.shields.io/badge/ESP32--S3-N16R8-blue) ![ESP-IDF](https://img.shields.io/badge/ESP--IDF-v5.4-green) ![USB](https://img.shields.io/badge/USB-OTG%20Host-orange) ![Channels](https://img.shields.io/badge/Spectrum-8192%20ch-purple)

## What it solves

The desktop **AtomSpectra** application is excellent, but it requires the spectrometer to be
plugged directly into a computer over USB. This gateway turns an ESP32-S3 into a **WiFi bridge**:

- the spectrometer connects to the ESP over USB — a tiny board sits right next to the instrument;
- the spectrum is available **in any browser** over WiFi — no cables to a PC;
- **BecqMoni XML** downloads in one click — opens directly in [BecqMoni](https://github.com/Am6er/BecqMoni);
- **InterSpec CSV** — for [InterSpec](https://sandialabs.github.io/InterSpec/) by Sandia;
- **N42.42** (`RadInstrumentData`) and **LSRM `.spe`** — industrial N42 and the SpectraVibe format for gamma analysis;
- a **TCP bridge** (port 8234) — BecqMoni / AtomSpectra on a PC can connect over WiFi instead of a COM port;
- spectra are **stored on flash** (up to ~400) — accumulate them and export later.

No cloud. No accounts. Everything runs on your local network.

## ⚠ Before you start

The gateway connects to the spectrometer over USB and sends it standard control
commands (`-inf`, `-sta`, `-rst`). With the "clear spectrum on start" option
enabled, the board will send the instrument `-rst` — **the spectrum accumulated
in the instrument will be erased**.

- Save important accumulated spectra with the AtomSpectra desktop software **before**
  connecting the instrument to the gateway.
- Flashing/OTA of the ESP32 board itself does not affect the instrument, but an
  interrupted flash may require re-flashing over USB.

## Disclaimer

The firmware is provided "as is", without any warranty. The author is not liable for
any direct or indirect damage: reset of accumulated data or instrument settings, data
loss, or the instrument or board becoming inoperable. By using the firmware you accept
these terms and act at your own risk.

## Architecture

```
                          USB-C OTG cable
┌──────────────────┐    (host → device)    ┌──────────────────┐
│  KB Radar        │ ◄──────────────────── │  ESP32-S3        │
│  Atom Spectra    │   shproto @ 600 kBd   │  (USB OTG Host)  │
│  (gamma          │   8192 ch × 32 bit    │                  │
│   spectrometer,  │   + stat + calibr.    │  WiFi 2.4 GHz    │
│   FTDI FT232R)   │                       │  ┌────────────┐  │
└──────────────────┘                       │  │ Web UI     │  │──► Browser
                                           │  │ REST API   │  │──► BecqMoni (TCP:8234)
                                           │  │ LittleFS   │  │──► InterSpec (CSV)
                                           │  │ 12.9 MB    │  │
                                           │  └────────────┘  │
                                           └──────────────────┘
```

## What you see in the Web UI

![Board Web UI — "Spectrum" tab: live 8192-channel spectrum, instrument control, export](images/web-ui-spectrum.png)

> 🔴 **Live demo of this Web UI** (no board required):
> **<https://vibeengineering-llc.github.io/atomspectra-waterfall-esp32/demo/>**

The Web UI opens in a browser at `http://<board-IP>/`:

**Spectrum (canvas 1200×400)**
- Live 8192-channel spectrum, refreshed once per second
- **Axes** with grid, tick labels, and a frame
- **Log / Lin** — toggle logarithmic / linear Y scale
- **CPS / Counts** — instantaneous count rate or accumulated pulses
- **Ch / keV** — channels or energy (requires calibration from the instrument)
- **Cursor** — hover over the spectrum → channel, energy, counts, CPS

**Instrument control**
- ▶ Start / ■ Stop / ↻ Reset — start/stop/reset acquisition on the instrument
- Arbitrary text command (`-inf`, `-nos 5`, etc.)
- Reboot the instrument (CMD 0xF3) and reset WiFi

**Big display**
- Acquisition time (hours:minutes:seconds)
- CPS (counts per second)
- Total counts

**Spectra**
- **Save** the current spectrum to flash
- **Load** a saved one — overlaid on the live spectrum for comparison (overlay)
- **Export XML** — download a BecqMoni-compatible file
- **Export CSV** — download an InterSpec-compatible file
- **Export N42** — download ANSI N42.42 (`RadInstrumentData`)
- **Export SPE** — download LSRM `.spe` (SpectraVibe format)
- Delete saved spectra

**"Monitoring" tab** — count-rate (CPS) logging with averaging over a chosen interval:
current CPS, session mean CPS with statistical uncertainty, last interval, a "raw counts +
simple moving average (SMA)" chart, a samples table and CSV export:

![Board Web UI — "Monitoring" tab: CPS-per-interval chart (raw + SMA) and samples table](images/web-ui-monitor.png)

**"Saved" tab** — spectra stored in flash: a list with date, counts and duration; view a
selected one, overlay it on the live spectrum ("Overlay on Spectrum"), export XML/CSV and
delete:

![Board Web UI — "Saved" tab: saved-spectrum view and the list of records](images/web-ui-saved.png)

The same list has an **"Automatic backups"** group — snapshots the board takes on its
own (see below). They are viewed and exported like manual ones; "Overlay on Spectrum"
is hidden for them, because the overlay addresses a spectrum by index and a snapshot
has none.

### Spectrum backups

The board can save the spectrum to flash on a period of its own and keep only a few
latest snapshots. This is meant for long unattended runs: you leave for a month, the
power drops, acquisition continues from the last autosave after power returns — and the
snapshots stay on flash.

Configured on the **"System" → "Spectrum backups"** panel:

| Setting | Value |
|---|---|
| Snapshots to keep | 0…20; **0 = off** (default) |
| Take one every | 1…168 hours |

How it behaves:

- The first snapshot is taken **after one full period**, not at power-on.
- A snapshot is only taken when the analyzer is connected and the spectrum is not
  empty; otherwise the period is skipped — no empty files pile up on flash.
- Once there are more snapshots than the configured number, the oldest one is removed.
  **Rotation touches automatic snapshots only** — spectra saved with the "Save" button
  are never deleted by it.
- Every boot of the board gets its own **session number**, and it is part of the
  snapshot name (`S3/2` = second snapshot of the third session). After a power loss new
  snapshots therefore do not mix with the old ones, with nothing to switch by hand. The
  current number is shown on the "System" tab.
- **What a snapshot holds after a power loss.** The board autosaves the current spectrum
  once a minute and restores it on the next boot, so acquisition continues instead of
  restarting from zero (up to a minute is lost). A snapshot of the new session therefore
  also contains what was accumulated before the outage. If that splicing is unwanted,
  enable "Clear spectrum on start" on the same tab — then every session begins with a
  clean spectrum. Verified on hardware: after a reboot the live spectrum's acquisition
  time (711 s) exceeded the board uptime (458 s).
- Export filename is `S<session>_<seq>.csv`, prefixed with the common file prefix
  (`boot.exportPrefix`) when one is set.

Space: one snapshot is 33 KB, twenty are 660 KB on a 12.9 MB partition. A snapshot is
skipped when less than 1 MB of free space is left.

**"System" tab** — heap/flash, WiFi (SSID, IP, RSSI), uptime, last reset reason,
TCP bridge state:

![Board Web UI — "System" tab](images/web-ui-system.png)

**"Service" tab** — arbitrary instrument commands, exchange log (devlog),
settings backup and restore:

![Board Web UI — "Service" tab](images/web-ui-service.png)

## Export

### BecqMoni XML (`/api/export.xml`)

The full 8192-channel spectrum in the `ResultDataFile` format (FormatVersion 120920):
- `EnergyCalibration` — polynomial coefficients from the instrument
- `ValidPulseCount` / `TotalPulseCount` / `MeasurementTime` / `LiveTime`
- 8192 `<DataPoint>` elements
- Compatible with BecqMoni: File → Open → select the downloaded `.xml`

### InterSpec CSV (`/api/export.csv`)

Headers with calibration coefficients, serial number, and timing:
- `calibcoeff` — calibration polynomial
- `livetime` / `realtime` — real and live time (live time accounts for detector dead time)
- 8192 lines of `channel, count` (1-based)
- Compatible with InterSpec: File → Open → select the `.csv`

### ANSI N42.42 (`/api/export.n42`)

Spectrum in the industrial `RadInstrumentData` XML format (ANSI/IEEE N42.42 standard):
- `EnergyCalibration` with the polynomial coefficients from the device
- `RealTimeDuration` / `LiveTimeDuration` (ISO-8601, `PT…S`)
- `ChannelData` — 8192 values
- Imports into InterSpec, Cambio and other N42-aware software

### LSRM `.spe` (`/api/export.spe`)

Spectrum in the LSRM text format (used by [SpectraVibe](https://github.com/VibeEngineering-LLC/spectravibe-toolkit)):
- `$SPEC_ID:` / `$MEAS_TIM:` (live realtime) / `$DATA:` / `$ENER_FIT:` sections
- 8192 channels, one value per line
- Convenient for gamma analysis in tools that read the LSRM format

## What you need

**Hardware:**
- **ESP32-S3-DevKitC-1 N16R8** (16 MB Flash, 8 MB PSRAM) — it must be the S3 with USB OTG ([Espressif board guide](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32s3/esp32-s3-devkitc-1/index.html))
- **USB-C OTG cable** — from the ESP32-S3 (host) to the spectrometer (device)
- A **KB Radar "Atom Spectra"** spectrometer (with a USB port, FTDI FT232R inside)
- A USB cable for flashing the ESP (via the UART port, not OTG)

**Software:**
- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/) **v5.4** (the tested version; builds in CI) **or** Docker (`espressif/idf:v5.4`)
- CH343 driver (if the board uses a CH343 USB-UART: [WCH driver](https://www.wch-ic.com/downloads/CH343SER_ZIP.html))

> Detailed install from scratch — see [`INSTALL.en.md`](INSTALL.en.md).
> Known issues and limitations — see [`KNOWN_ISSUES.en.md`](KNOWN_ISSUES.en.md).

## Quick start (5 minutes)

```bash
# 1. Clone
git clone https://github.com/VibeEngineering-LLC/atomspectra-waterfall-esp32.git
cd atomspectra-waterfall-esp32

# 2. Build (option A: local ESP-IDF)
idf.py set-target esp32s3
idf.py build

# 2. Build (option B: Docker, no ESP-IDF install)
docker run --rm -v "$(pwd):/project" -w /project espressif/idf:v5.4 \
  bash -c ". /opt/esp/idf/export.sh && idf.py build"

# 3. Flash (substitute your own COM port)
idf.py -p COM14 flash

# 4. Connect to WiFi
#    The board raises an AP "AtomSpectra-Setup" → captive portal → enter SSID and password

# 5. Open in a browser
#    http://<board-IP>/

# 6. Connect the spectrometer with a USB-C OTG cable to the ESP32-S3 USB port
#    The spectrum appears automatically
```

## Network modes: Indoor and Outdoor

The board runs in two modes. The **Indoor / Outdoor** toggle is visible right in the
header of the start page.

**🏠 Indoor (STA)** — as described above: the board is a client of your home WiFi, the
spectrum is served at `http://<board-IP>/`, time comes from SNTP over the internet, and
waterfall segments are uploaded to the receiver automatically.

**🌲 Outdoor (field AP)** — the board **becomes a Wi-Fi access point itself**; no router
and no internet needed. This is the mode for field measurements when all you have is a
phone (and, optionally, a power bank to run the board):

- **SSID** `AtomSpectra-Outdoor`, **password** `atomspectra` (WPA2-PSK), **address** `192.168.4.1`;
- the phone joins this network and gets the **full** board Web UI: live spectrum, waterfall,
  export (N42/XML/SPE/CSV), instrument control (`-sta`/`-sto`/`-rst`), calibration, saved spectra;
- meanwhile waterfall data accumulates on the board's own flash (LittleFS partition) —
  pulled later at home, in Indoor mode, by the receiver;
- everything works offline: no SNTP, no outbound upload, no cloud.

**What happens on connect (captive landing).**
As soon as the phone joins `AtomSpectra-Outdoor`, the OS runs its usual connectivity check
(Android `generate_204`, iOS/macOS `hotspot-detect`, Windows `ncsi`). The board answers it
with a **lightweight sign-in page**, so the phone shows the familiar **"Sign in to network"**
notification (like a café or airport). That page shows the device **address in large type**
— `192.168.4.1` and `atomspectra.local` — and **opens the device page itself within ~1 s**;
an "Open device →" button is there too.

- The sign-in page is **deliberately lightweight** (no external fonts or scripts) so it
  always renders in the phone's stripped-down "captive browser", where the heavy main UI
  sometimes fails to load.
- If the auto-redirect doesn't fire (iOS's built-in captive browser can block navigation),
  the **address stays on screen**: open Safari/Chrome and type `192.168.4.1` by hand.

**How to enter Outdoor:**

1. **Toggle** Indoor → Outdoor in the start-page header. The board reboots and raises the
   access point; this is a **"sticky"** mode — it persists across reboots until you toggle back;
2. **Automatically (fallback)** — if the home network is unreachable for ≥ 5 min, the board
   raises the field AP **one-shot**: the next reboot tries the home network again. Handy when
   you carried the board out of router range without touching settings;
3. **On a fresh (unconfigured) board** — a **"Field mode (Outdoor)"** button in the setup portal.

Return to Indoor with the same header toggle (or, for the fallback case, simply reboot within
range of the home network). Return from the fallback AP waits for HTTP activity on the board's
web server to go quiet (10 minutes) — a phone merely connected to the AP (e.g. its saved Wi-Fi
network reconnecting on its own) does not block the return.

**"Fall back to the field access point when Wi-Fi is lost" setting** (System → Board start →
Network, `/api/boot-config`) — **off by default** (a missing NVS key, e.g.
after an upgrade, also means off). Off, the board keeps reconnecting forever with a growing
backoff (capped at 60 s) and never enters Field AP during operation. The safety net still
applies either way: if Wi-Fi hasn't come up for 5 straight minutes since power-on/reboot, the
board still raises the field AP — otherwise it would be unreachable after a router or password
change. Turned on, the board enters Field AP after those same 5 minutes without the router and
returns on its own once the router is visible again and no one has used the board's web server
for 10 minutes. Takes effect immediately, no reboot needed. See the table below for the full
picture.

### Wi-Fi: what the board does when the router disappears

| Situation | Setting OFF (default) | Setting ON |
|---|---|---|
| Router gone < 5 min (router reboot) | Reconnects on schedule, nothing else changes | Same |
| Router gone > 5 min | Does **not** enter Field AP, keeps reconnecting forever (backoff up to 60 s) | Enters `AtomSpectra-Outdoor`, returns on its own once the router is visible again **and** no one has used the board's web page for 10 minutes |
| Full power outage (router and board lose power together) | If Wi-Fi hasn't come up for 5 straight minutes after power returns — **safety net**: the board raises Field AP anyway (otherwise it would be unreachable) | Same |
| Router or Wi-Fi password changed | Recovery: power the board off and on → after 5 minutes the safety net raises `AtomSpectra-Outdoor` (default password `atomspectra`, address `192.168.4.1`) → connect and reconfigure Wi-Fi | Same |

**Recommendation:** where the router reboots often or the board sits at the edge of coverage,
leave the setting **OFF** (the default) — the board won't spin up an access point for every
short outage. A saved `AtomSpectra-Outdoor` network on the phone (it reconnects on its own
whenever it sees the AP) does **not** block the return, as long as the board's web page isn't
actually open — only real UI/API use blocks it (see above).

**Full field workflow:** at home in Indoor, set up waterfall recording → switch to Outdoor →
take the board + phone (+ power bank) into the field → join `AtomSpectra-Outdoor` → the
sign-in page pops with the address → work with the spectrum and waterfall → back home, switch
to Indoor → the receiver pulls the accumulated waterfall segments off the board's flash.

### Time in field mode

Outdoor has no internet → SNTP does not work. The board's time comes **from the phone
browser** automatically on opening any page (and once an hour). Manual correction — a
`datetime-local` field in the **System** section. When SNTP is active (at home), manual /
browser setting is ignored — the time source does not fight itself.

Exports (N42/XML/spe/CSV) taken before time has arrived (clock = 1970) are marked
"TIME NOT SYNCHRONIZED" and do not corrupt normal recordings.

### Field access point password

The default password `atomspectra` is **public and documented**. The instrument
(including `-rst`, which clears the spectrum) is controlled through the open AP — for
crowded places **change the password** in the **System** section (AP password field +
confirmation; applied after reboot). With the default password the Web UI shows a warning.

### BT/BLE

The board works over **USB only** (to the spectrometer) **and WiFi**. Bluetooth/BLE is
not used and **not built** (`CONFIG_BT_ENABLED=n`): the ESP32-S3 BLE radio is not
initialized in any mode and consumes no RAM or power.

## Spectrum after a power loss

The analyzer (USB-powered from the board) resets its own internal histogram and clock on
any power loss. The board detects that reset and **folds** the spectrum accumulated up to
that point into a **base**, then shows the analyzer's fresh (zeroed) histogram on top of it
— in the Web UI, acquisition looks continuous.

- **What is lost:** only whatever accumulated **between the last autosave and the power
  cut** — autosave runs about every ~60 seconds, so **up to ~60 seconds** of acquisition
  can be lost (worst case: the cut happens right after an autosave). Everything saved
  before that is restored into the base on the next boot.
- **`/api/status`**: `base_counts`/`base_time` — how much is stored in the base, `dev_resets`
  — how many times the board has caught the analyzer resetting during this session,
  `reset_unconfirmed` — how many Resets the analyzer did not perform (`firmware-v1.2.29+`): if
  it keeps sending its old data for about 10 s after a Reset (11–13 s by calculation), the board shows that data instead
  of keeping the screen empty, and the main page log says so.
- **The Reset button** (in the Web UI **and** in BecqMoni/AtomSpectra over the TCP bridge,
  see below) is the only way to actually zero the reading — a power loss by itself never
  touches the base; if anything, it preserves whatever had already been accumulated.

## Web API

| Endpoint | Method | What it does |
|---|---|---|
| `/` | GET | Web UI |
| `/api/csrf-token` | GET | Issue a CSRF token (required in the `X-CSRF-Token` header on all POSTs) |
| `/api/status` | GET | Device status (JSON); `dose_mode` / `dose_rate` / `dose_w` - live dose rate over a 10 s window (µSv/h; `null` - no data, or mode `none` or `off`) |
| `/api/spectrum.json` | GET | Live spectrum + statistics + calibration |
| `/api/spectrum` | GET | Raw binary spectrum (32768 bytes) |
| `/api/spectrum.json?channels=N` with `Accept-Encoding: gzip` | GET | **Since 1.2.38, off by default:** with `gzip_level` 1 or 6 (`POST /api/boot-config`, System page → Board start) the version 2 response (`?channels=N`) may come compressed (`Content-Encoding: gzip`, `Vary: Accept-Encoding`). Asynchronous: the request is queued for the `spec_gz` task (queue depth 2, deadline 1500 ms), which builds the body, compresses and sends it; on failure (queue full, no PSRAM, spectrogram recording in progress, deadline, body under 1 KB, compression error) the response is sent uncompressed. `/api/spectrum.json` without `channels` (version 1) and `/api/spectrum` (bins) are not compressed. Counters `gz_*` (`gz_level`, `gz_async_ok`, `gz_fallback`, `gz_async_timeout`, `gz_queue_full`, `gz_send_err`, `gz_nomem`, `gz_stack_hwm`, etc.) are in `/api/system` |
| `/api/spectrum/meta.json?w=N` | GET | Spectrum metadata without bins; with an integer `w` - the N-second SMA (`sma`, `sma_w`, `sma_n`) and the live dose rate of the same window: `dose_rate` (µSv/h or `null`), `dose_mode` (`curve` - from `dose_curve.csv`, `scalar` - from `dose_k`, `none` - neither a curve nor `k`, `off` - the "Compute live dose rate" switch is off), `dose_w` - actual window coverage, s |
| `/api/boot-config` | GET / POST | Board start settings (JSON); `dose_live` - the "Compute live dose rate" switch (default `true`; `false` - `dose_mode` = `off`, `dose_rate` = `null`, the board takes no spectrum snapshots for the calculation; mode `off` takes effect at once, while the dose-ring memory is freed when the monitor records its next sample - if the instrument is silent or disconnected, it stays allocated until the next sample) |
| `/api/export.xml` | GET | BecqMoni XML (live spectrum) |
| `/api/export.csv` | GET | InterSpec CSV (live spectrum) |
| `/api/export.n42` | GET | ANSI N42.42 (live spectrum) |
| `/api/export.spe` | GET | LSRM `.spe` (live spectrum) |
| `/api/command` | POST | Send a text command to the instrument |
| `/api/devlog` | GET | Recent instrument text replies (ring buffer, `?since=N` param) |
| `/api/reset` | POST | Reset the spectrum counters |
| `/api/save` | POST | Save the spectrum to flash |
| `/api/list` | GET | List saved spectra (JSON) |
| `/api/saved/<N>/export.xml` | GET | Export a saved spectrum (XML) |
| `/api/saved/<N>/export.csv` | GET | Export a saved spectrum (CSV) |
| `/api/saved/<N>/spectrum.json` | GET | Saved spectrum (JSON) |
| `/api/saved/<N>/delete` | POST | Delete a saved spectrum |
| `/api/backup/<name>/export.xml` | GET | Export an auto snapshot (XML); name like `bk_3_2` |
| `/api/backup/<name>/export.csv` | GET | Export an auto snapshot (CSV) |
| `/api/backup/<name>/spectrum.json` | GET | Auto snapshot (JSON) |
| `/api/backup/<name>` | POST | Delete an auto snapshot |
| `/api/device` | GET | Instrument info (settings, calibration, serial) |
| `/api/system` | GET | ESP32 health: `free_heap`/`min_free_heap`, `psram_total`/`psram_free`/`psram_largest` (`#MON-3`, `firmware-v1.2.16+` — the combined heap mixes internal and SPIRAM, so it can't tell whether the next large buffer will fit); `int_free`/`int_largest`/`int_min` — internal RAM that Wi-Fi takes frame buffers from (`firmware-v1.2.29+`, includes the 32 KB DMA reserve; `int_min` is the sum of per-heap minimums, not a single-moment minimum); `int_dflt_free`/`int_dflt_largest` — internal RAM available to plain `malloc()`; `heap_walk_us` — time spent computing `*_largest` (a heap walk), uptime, RSSI, `flash_total`/`flash_used` |
| `/api/calibration` | POST | Set calibration coefficients manually |
| `/api/reboot-device` | POST | Reboot the spectrometer (CMD 0xF3) |
| `/api/reboot-esp` | POST | Reboot the ESP32 |
| `/api/wifi/reset` | POST | Reset WiFi, reboot into setup mode |
| `/api/time` | POST | Set board time (auto from browser / manual) — field mode |
| `/api/net-mode` | POST | Switch Indoor/Outdoor, reboot |
| `/api/ap-pass` | POST | Change field AP password, reboot |
| `/waterfall` · `/api/waterfall/*` · `/ws/waterfall` | GET/POST/WS | **Waterfall** (spectrogram): record, snapshot, stream — see [`WATERFALL.en.md`](WATERFALL.en.md) |

> **All POST endpoints require the `X-CSRF-Token` header** with the value obtained
> from `GET /api/csrf-token`. The Web UI does this automatically. The CSRF token is generated
> at board startup and protects against request forgery from a third-party page in the browser.

### REST mode: notes for clients

For developers of programs that poll the board over HTTP. The description is based on the 1.2.37 firmware source code;
whatever was not measured on a live instrument is marked as such.

**Fields of `GET /api/spectrum.json`**

| Field | Type, unit | Meaning |
|---|---|---|
| `bins` | array of 8192 integers, counts | Counts in each channel; the base is added to the instrument's own accumulation (see "Spectrum after a power loss"). The length is repeated in `channels` |
| `total` | integer, counts | Sum of counts of the same spectrum (including the base) |
| `time` | integer, s | Acquisition time including the base; whole seconds |
| `live` | number with one decimal, s | Live time: `time` minus the dead-time estimate `(RISE+FALL+1)/F` per pulse (parameters from the instrument's `-inf`); equal to `time` until the parameters are received |
| `dead` | 0 or 1, **flag** | Not the dead time. `1` - USB is open and FTDI frames keep arriving (the last one less than 4 s ago), 6 s or more have passed since the port was opened, but no instrument packet has been received since then; the flag is not set during the first 6 s after the port is opened |
| `cpu` | integer, % | CPU load of the instrument, from the status packet |
| `cps` | integer, counts/s | The value reported by the instrument; its averaging interval is not stated in the board code or in `PROTOCOL.md`. The count rate can also be estimated by the client: the difference of `total` over the difference of `time` between requests |
| `lost` | integer, pulses | Number of lost pulses from the instrument's status packet |
| `calib`, `calib_set` | array of numbers; boolean | `calib` - coefficients c₀…c_k of the polynomial `E(ch) = c₀ + c₁·ch + …` (energy in keV, `ch` is the channel number); present only when the calibration is considered valid (`calib_valid`). `calib_set: false` - no calibration is set: it is not valid (`calib_valid` is false), or the coefficients are not finite numbers, or all of them are zero |
| `hist_ok` | integer, pcs | Count of complete histograms (8192 channels) published by the board since its boot. It does not necessarily grow by exactly 1 per instrument histogram: a histogram whose commit the board postponed because the reset was ambiguous is skipped entirely (it is in neither `hist_ok` nor `hist_drop`), and the instrument's next histogram is published instead; so `hist_ok + hist_drop` is not the number of received histograms. Reset to zero only by rebooting the **board**; `-rst` and `POST /api/reset` do not reset it |
| `hist_drop` | integer, pcs | Number of histograms dropped since the board's boot: incomplete ones (a gap between fragments) and ones received during a spectrum reset |

The other fields (`bridge_drop`, `usb_rx_err`, `rx_ring_drops`, `autosave_age_sec`, `autosave_fail_streak`, `t1`-`t3`, `serial`,
`reset_unconfirmed`) are diagnostic and are not described here.

**Cache and polling rate.** The response body is built from one snapshot and cached for 2 s (the cache is dropped earlier when
the calibration changes). Polling more often than once per 2 s does not yield new data; `time` also advances in whole seconds.

**Response headers of `GET /api/spectrum.json`**

- `X-Spectrum-Render-Count` - cache generation number (integer); the same for `spectrum.json`, `/api/spectrum` and `meta.json` of one generation.
- `X-Hist-Age-Ms` (since 1.2.37) - integer, ms: time since the board received the last histogram packet, **at the moment of the
  response** (not of the cached body's build); `-1` - nothing has been received since the board's boot. A histogram arrives in
  fragments and every received fragment updates the stamp, so it can be refreshed before `hist_ok` grows. The header reports only
  the fact of reception; whether an acquisition is running is for the client to decide (for example, from an age threshold and the
  growth of `time`). Whether the instrument keeps sending histograms after `-sto` has not been checked on the instrument.
- `X-Spectrometer-Dead` (`1`/`0`, same as `dead`) - only in the 404 response (`/api/spectrum` and `meta.json` return it too).

**Responses.** `404` with the text `No spectrum data yet` means "no data": since the board's boot, or since the spectrum was reset,
no new histogram has been published yet. A reset (`POST /api/reset`) does not clear the body cache: for up to 2 s after it,
`spectrum.json` may still answer `200` with the spectrum built before the reset (the `X-Hist-Age-Ms` header is computed at the
moment of the response and says nothing about the age of the body); the client sees `404` only after the cache expires and until a
new histogram is published. The reply of the instrument to a command does not come in the `POST /api/command` response:
the body is `{"ok":true}` or `{"ok":false}` with status 200 (`true` - the command was written to USB without an error; there is no
confirmation from the instrument). Look for the instrument's text reply in `GET /api/devlog?since=N`:
`{"up_ms":…,"lines":[{"seq":…,"t":…,"text":"…"}],"next":M}`; `t` and `up_ms` are board milliseconds; the log keeps the last 8 lines,
so poll it with `since=<previous next>`. `POST /api/reset` answers `{"ok":true,"sent":true|false}` (`sent:false` - `-rst` was not
delivered to the instrument, the board tries to resend it on the next connection). Both POSTs require `X-CSRF-Token`.

**Who owns the instrument**

- **REST.** The board owns the instrument: it keeps the acquisition going (the watchdog repeats `-sta` if the gateway started the
  acquisition and no histograms have arrived for 20 s), maintains the base, reads the calibration before `-sta` when needed and
  saves the spectrum to flash. A REST client only reads data and sends commands.
- **TCP bridge :8234** is a branch of the instrument's raw stream: the board keeps building its own spectrum in parallel. There is
  one client (a second one connects and is closed), no authentication. Any bytes received from the client switch the acquisition
  intent to "unknown", and the acquisition watchdog stops repeating `-sta`. The commands `-rst` and `-sta … -r` from the client,
  once delivered to the instrument, erase the board's spectrum and base. The board code contains no coordination between the
  commands of a TCP client, the Web UI and a REST client, so controlling the instrument from several channels at once is not recommended.

## Security and trust model

The gateway is designed for a **trusted local network** (home Wi-Fi) and has **no user
authentication** — anyone on the same network can open the Web UI, read the spectrum,
and control the instrument. This is a deliberate choice for a home device with no cloud
and no accounts; do not expose the board directly to the internet.

What is protected:
- A **CSRF token** on all mutating POSTs (`/api/command`, `/api/reset`, `/api/save`,
  `/api/reboot-*`, `/api/wifi/reset`, `/api/calibration`, spectrum deletion). A third-party
  tab in the operator's browser cannot read the token (same-origin policy), so it cannot
  blindly send, for example, a Wi-Fi reset or a reboot.
- The **TCP bridge** (port 8234) — one client at a time.

What is absent (by design): TLS, login/password, access control. If you need external
access, set it up over a trusted channel (VPN / reverse proxy with authentication),
not via port forwarding.

**External connections:** the board makes SNTP requests to `pool.ntp.org` to synchronise
the system clock (used in spectrum timestamps and file names). No other outgoing internet
connections are made — spectra and data stay on the local network.

## TCP bridge (port 8234)

A transparent serial-over-WiFi bridge. BecqMoni or AtomSpectra on a PC connect to
`<board-IP>:8234` instead of a COM port — and work as usual.

- One client at a time
- The Web UI works in parallel with the TCP bridge
- `TCP_NODELAY` for minimal latency
- The bridge forwards the analyzer's raw stream transparently: a PC client only sees the analyzer's own acquisition since its last reset, WITHOUT the Web UI's base (AWF-3) — after a power cut the counter in BecqMoni/AtomSpectra starts over even though the web UI already shows a continuous spectrum.
- The **Reset** button in BecqMoni/AtomSpectra sends `-rst` over the bridge — the board catches that command the same way it catches its own Web UI Reset button, and **clears the base too**: the web UI reading zeroes out in sync with the PC app, no "ghost" of the old spectrum is left behind.
- Since 1.2.39 the bridge also recognises `-rst` in a frame without a trailing NUL byte (the five-byte frame `03 2D 72 73 74`): such a reset clears the web UI base as well.
- Since 1.2.39 the board advertises the mDNS service `_atomspectra._tcp` on the bridge port (8234). TXT records: `sn` - the instrument serial number (absent while unknown; refreshed every 5 s), `fw` - firmware version, `rest` - REST port (80), `proto` - TXT format version (`1`). Boards on one network are told apart by `sn`; before the instrument first answers, `sn` may hold the serial number saved from the previous session.

## Waterfall (spectrogram)

![Board Web UI — "Waterfall" tab: spectrogram (time ↓, energy →) with a spectrum slice](images/web-ui-waterfall.png)

Besides the live spectrum, the gateway can accumulate a **waterfall** — a sequence of
spectra at equal intervals (each row = the accumulation delta over one period, 8192
channels, `uint16`). Recording happens **on the board itself**: hit "Start" and the
board keeps writing `.aswf` segments to flash on its own, surviving a closed tab, a
reboot, or a power loss (#REC-11-A1). Finished segments can be viewed right in the
browser (`http://<board-IP>/waterfall`), **streamed to a PC** over WebSocket in real
time, **pulled over HTTP** and stitched into one file (`wf_pull_client.py` /
`wf_recorder_app.py`, #REC-12 — for multi-hour/multi-day recordings without a
standing connection), or **exported with the "⬇ Export .n42" button** right from the
Web UI to the industry-standard **ANSI N42.42** (InterSpec / PeakEasy / Cambio). The
interval between rows is **5 s…60 min**. The spectrogram colour is any of
**14 palettes** (Inferno by default; the choice is saved in the browser).

> 🔴 **Live demo on real data:**
> **<https://vibeengineering-llc.github.io/atomspectra-waterfall-esp32/demo/>**
> — the very same spectrogram from the firmware's Web UI, rendered from a real `.aswf`
> capture of an "Atom Spectra" instrument (480 rows × 8192 channels, real calibration).
> No board required: hover the image and a per-row spectrum slice with a keV energy
> axis appears below.

`scripts/` holds the PC-side tools: N42 export (`waterfall_n42.py`), an offline 2D
waterfall viewer (`waterfall_viewer.html`), `.aswf` capture (`waterfall_client.py`), and a
desktop recorder with on-the-fly segment stitching (`wf_recorder_app.py` /
`wf_pull_client.py`, #REC-12) for multi-hour/multi-day recording without holding a live
WS connection.

> **Prebuilt Windows exe of the recorder (no Python install needed):**
> [`wf-recorder-v0.1.0`](https://github.com/VibeEngineering-LLC/atomspectra-waterfall-esp32/releases/tag/wf-recorder-v0.1.0)
> — self-contained `wf_recorder.exe` (~12 MB), double-click to launch. Validated by an
> 11-hour soak test (60 segments, 660 rows, 0 losses; report
> [`docs/rec12_report.md`](docs/rec12_report.md)).

![Offline viewer waterfall_viewer.html — waterfall heatmap from a .n42 file](images/waterfall-viewer.png)

> **Advanced viewer.** For a full native application (3D waterfall render, 2D map, a
> slice/section/sample panel) see the separate repository
> **[waterfall-viewer](https://github.com/VibeEngineering-LLC/waterfall-viewer)** — more
> capable than the single-file HTML viewer in `scripts/`.

📖 Formats (ASWW / ASWF / N42), the full waterfall Web API, calibration, and how to use
the scripts — [`WATERFALL.en.md`](WATERFALL.en.md).

## Protocol

Atom Spectra communicates over the binary **shproto** protocol via USB serial (600000 baud):

| Parameter | Value |
|---|---|
| Start byte | `0xFE` |
| Escape byte | `0xFD` (next byte = `~byte & 0xFF`) |
| Finish byte | `0xA5` |
| CRC | CRC-16 Modbus (init `0xFFFF`, poly `0xA001`) |
| Commands | `0x01` histogram, `0x03` text, `0x04` statistics, `0xF3` reboot |

**Calibration**: the instrument returns 5 polynomial coefficients in response to the `-inf`
command (10 lines of hex-encoded doubles + CRC32). Polynomial: `E(ch) = c₀ + c₁·ch + c₂·ch² + c₃·ch³ + c₄·ch⁴`.

📖 Full reference of all device commands and packet formats — [`PROTOCOL.en.md`](PROTOCOL.en.md).

## Project layout

```
atomspectra-waterfall-esp32/
├── components/shproto/       shproto protocol (CRC-16 Modbus, escaping)
│   ├── shproto.c
│   └── include/shproto.h
├── main/
│   ├── atomspectra.h          project header, data types
│   ├── main.c                 entry point, SNTP
│   ├── boot_config.c          board start-up behavior (NVS flags, #FW-2/#FW-3)
│   ├── usb_host_cdc.c         USB Host CDC-ACM + FTDI vendor init
│   ├── wifi_manager.c         STA + AP captive portal
│   ├── web_server.c           HTTP API + BecqMoni XML + InterSpec CSV
│   ├── web_util.c             shared Web server HTTP helpers
│   ├── tcp_bridge.c           transparent serial-over-WiFi bridge
│   ├── spectrum.c             spectrum processing + LittleFS storage
│   ├── spectrogram.c          waterfall: PSRAM ring + flash recording
│   ├── web_waterfall.c        waterfall: HTTP/WS API (ASWW/ASWF)
│   └── wf_offload.c           waterfall: auto-offload segments via HTTP POST (#REC-11-A2)
├── web/
│   ├── index.html             main Web UI (spectrum, buttons, export)
│   ├── waterfall.html         waterfall Web UI (heatmap)
│   └── setup.html             captive portal (WiFi setup)
├── scripts/                   PC tools: N42 export, viewer, capture, recorder
│   ├── waterfall_n42.py       waterfall → ANSI N42.42
│   ├── waterfall_viewer.html  offline 2D .n42/.aswf viewer
│   ├── waterfall_client.py    capture WS stream to .aswf
│   ├── wf_pull_client.py      segment pull + on-the-fly stitching into .aswf (#REC-12)
│   └── wf_recorder_app.py     desktop GUI on top of wf_pull_client.py (+ wf_recorder.bat)
├── partitions.csv             partition table (3 MB app + 12.9 MB LittleFS)
├── sdkconfig.defaults         ESP32-S3 USB OTG config
├── CMakeLists.txt
├── INSTALL.en.md              detailed install guide
├── KNOWN_ISSUES.en.md         known issues and limitations
├── LICENSE                    MIT
└── README.en.md               this file
```

## ⚠ Disclaimer

**All experiments with spectrometers and connected equipment are performed entirely at
your own risk.** The project is provided "as is", without any warranty of any kind. The
authors and contributors are **not liable** for any damage, direct or indirect: damage to
the spectrometer, the detector, the PMT, the ESP32 board, your computer or any other
equipment, nor for any loss of data or of the instrument's settings.

In particular:
- The instrument's configuration commands (`-ris`, `-fall`, `-nos`, `-max`, `-hyst`,
  `-U`, `-V`, `-step`, etc.) change the **internal signal-processing configuration and the
  hardware HV/gain parameters** (`POT` / `POT2`). Wrong values can corrupt the detector's
  factory tuning or **damage the instrument**. These parameters are specific to each
  individual unit — **do not write them blind** and do not copy values from another unit.
  See [`KNOWN_ISSUES.en.md`](KNOWN_ISSUES.en.md) (BUG-AS-08).
- The detector's high voltage (HV) can be hazardous to the instrument if set incorrectly.
- Restoring corrupted detector tuning is done by the **instrument's manufacturer
  (KB Radar)**, not by this gateway. If the factory detector profile is lost, contact the
  manufacturer — do not try to restore the parameters yourself.

By using this project you acknowledge that you understand these risks and accept full
responsibility for your actions with the equipment.

## License

MIT — see [`LICENSE`](LICENSE).

## Credits

- **KB Radar** ([kbradar.org](https://kbradar.org/)) — maker of the Atom Spectra spectrometer.
- **Am6er/BecqMoni** ([github](https://github.com/Am6er/BecqMoni)) — reference UI implementation for AtomSpectra, the XML format.
- **InterSpec** ([Sandia Labs](https://sandialabs.github.io/InterSpec/)) — gamma spectrum analysis.
- **Espressif** — ESP-IDF and the USB Host stack.