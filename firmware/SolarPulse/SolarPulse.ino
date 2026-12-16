/*
 * ============================================================
 *  SolarPulse v4 - ESP32 solar, battery and load controller
 *  JK BMS (BLE, JK02_32S, hw v11) -> Firebase RTDB + local API
 *
 *  ------------------------------------------------------------
 *  v3 -> v4: THE THREE DEFECTS THIS RELEASE FIXES
 *  ------------------------------------------------------------
 *
 *  1. BMS DROPPED THE LINK EVERY NIGHT AROUND MIDNIGHT.
 *
 *     Root cause: parseCellInfo() runs inside the NimBLE notify
 *     callback, i.e. on the BLE host task. v3 called
 *     integrateEnergy() -> rolloverCheck() from there, and at
 *     00:00 rolloverCheck() did a blocking TLS push to Firebase
 *     (1-10 s), a full LittleFS rewrite of daily.csv, a history
 *     directory prune and eleven NVS writes -- all on the BLE
 *     host task. The host could not service the link for several
 *     seconds, the supervision timer expired and the BMS dropped
 *     the connection. TLS also needs several kB of stack that the
 *     NimBLE callback does not have, which is the second way this
 *     showed up.
 *
 *     Fix: the notify callback now ONLY parses bytes into a
 *     struct. Energy integration moved to the control tick, all
 *     network I/O to netTask, all flash I/O to the control task.
 *     Nothing blocking is reachable from a BLE callback.
 *
 *  2. A SILENT BMS WAS NEVER RECOVERED.
 *
 *     Root cause: v3 only reconnected when NimBLE reported a
 *     disconnect. If the ACL link stayed up but the BMS stopped
 *     notifying, bleConnected was still true, bleConnectTask()
 *     returned immediately, and the wake-frame resend was gated
 *     on !bms.lastFrameMs so it only ever fired before the FIRST
 *     frame of a session. The result was a live-but-dead link
 *     that needed a power cycle -- exactly the reported symptom.
 *
 *     Fix: bleTask() supervises DATA, not just the socket. No
 *     frame for BMS_FRAME_TIMEOUT_MS is treated as link failure
 *     and forces a full teardown and reconnect, with exponential
 *     backoff and a periodic keep-alive request.
 *
 *  3. MONTHLY / YEARLY TOTALS WERE WRONG.
 *
 *     Root cause A: pushDaily(closing) named the day being closed
 *     as "now minus one hour". That is only correct if the
 *     rollover is noticed within an hour of midnight. After a
 *     reboot, a WiFi outage or a BLE outage the rollover fires
 *     whenever the code next runs -- so yesterday's totals were
 *     written under TODAY's date and then double counted.
 *     Root cause B: a rollover during a WiFi outage lost the
 *     /daily write completely; there was no retry.
 *
 *     Fix: the day being closed is named from dayStamp, never
 *     from the clock. daily.csv is the source of truth and a
 *     durable "last day synced" marker in NVS lets netTask push
 *     any day that has not reached Firebase yet, however late.
 *
 *  ------------------------------------------------------------
 *  ALSO IN v4
 *  ------------------------------------------------------------
 *   - 3 s dashboard latency: netTask keeps one TLS session open
 *     and reuses it instead of handshaking on every push.
 *   - Passive buzzer: night and protection melodies use LEDC.
 *     The load relay opens at LOAD_CUT_SOC.
 *   - Relays are single pole / LIVE only; the neutral relays are
 *     gone and the interlock is now safety critical.
 *   - Task watchdog on all three tasks.
 *
 *  ------------------------------------------------------------
 *  TASK LAYOUT   (all app tasks on core 1; core 0 runs the radios)
 *  ------------------------------------------------------------
 *   loopTask  prio 1   control: energy, relays, buzzer, travel,
 *                      flash logging, day rollover. Never blocks.
 *   bleTask   prio 3   BMS link only. May block on connect().
 *   netTask   prio 1   WiFi, NTP, Firebase. May block on TLS.
 *
 *  Shared state is guarded by dataMux. The BLE callback is the
 *  only writer of the raw frame; everything else reads a snapshot.
 *
 *  ------------------------------------------------------------
 *  KEPT FROM v2/v3 (do not "fix" -- these are load bearing)
 *   - UUID 0xFFE1 is the only characteristic used; it both
 *     accepts the wake commands and delivers notifications.
 *   - Connect with an explicit BLE_ADDR_PUBLIC address type.
 *   - The two 20-byte wake frames are a fixed key captured from
 *     the real app. Zero padding is silently ignored by the BMS.
 *   - BLE starts before WiFi; no setMTU().
 *   - WiFi modem sleep stays ENABLED. Disabling it starves BLE
 *     of airtime and the BMS stops delivering frames.
 *   - The web server starts only after the BMS link is up.
 *
 *  ------------------------------------------------------------
 *  PATCH 7: CLOUD PATH REPAIR, NETWORK SELF-HEALING, ROBUSTNESS
 *  ------------------------------------------------------------
 *   - Offline queue rebuilt (QueueStore.h): segments + head file +
 *     journal, sequence number per record, poison quarantine to
 *     /queue.bad, downsampling instead of blind drops, every
 *     multi-step file operation on netTask in 4 kB steps.
 *   - Wi-Fi owned by NetSupervisor.h: zombie-link detection by
 *     gateway probe, a soft-reconnect / station-restart / gated
 *     reboot ladder, upstream faults never trigger a repair.
 *   - RebootGate.h: an automatic reboot only on Pack with both
 *     coils de-energised, nothing sounding, >= 60 min apart, < 3/day.
 *   - Web API: Basic auth mandatory, control endpoints POST-only
 *     with a custom header, rate limits, no flash I/O or big
 *     buffers on the async_tcp task, /api/netlog event ring.
 *  No relay, CEB, load, travel, buzzer, OLED, energy or prediction
 *  behaviour changed. See REPORT.md.
 *
 *  ------------------------------------------------------------
 *  PATCH 8: STANDALONE
 *  ------------------------------------------------------------
 *   - No PC, no relay, no local web server, no mDNS. The board writes
 *     Firebase itself over ONE reused TLS session in netTask:
 *     live > web light command > backlog > day totals > forecast.
 *   - Remote light control in TRAVEL MODE ONLY (HouseCmd.h): the
 *     signed-in owner writes /commands/house; the device validates
 *     session, expiry and battery state, and the override ends at the
 *     next scheduled lights event. Low-battery cut still beats it.
 *   - Restart-resume: counters to NVS every minute (changed keys only),
 *     web override, session and last command id in NVS, queue on flash.
 *   - The per-minute /h CSV copy (read only by the old web API) is off.
 *  Wording in the Patch 7 notes above that mentions the web API or
 *  the relay describes history, not this build.
 *
 *  Board    : ESP32 Dev Module
 *  Partition: Huge APP (3MB No OTA/1MB SPIFFS)
 *  Core     : esp32 by Espressif 3.3.12 (ESP-IDF 5.5) -- see BUILD.md
 *  Libraries: NimBLE-Arduino 2.6.0, U8g2 2.36.19
 *             (Patch 8 no longer needs ESP Async WebServer / Async TCP)
 *
 *  Protocol offsets follow syssi/esphome-jk-bms (JK02_32S). [1]
 * ============================================================
 */

#include <Arduino.h>
#include <atomic>
#include <WiFi.h>
#include <WiFiClient.h>
#include <esp_wifi.h>
#include <esp_sntp.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <NimBLEDevice.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <esp_task_wdt.h>
#include <driver/gpio.h>
#include <esp_system.h>        // esp_reset_reason()
// Core dump to flash is ENABLED in arduino-esp32 3.3.x and the
// huge_app partition table already carries a 64 kB coredump
// partition, so a panic is being written to flash whether or not
// anyone reads it. Reading it is what patch 5 adds.
#include <esp_core_dump.h>
#if __has_include("esp_coexist.h")
  #include "esp_coexist.h"      // WiFi/BLE radio arbitration, see setup()
#endif
// OLED. Included unconditionally and guarded at the CALL sites, not
// with #if around the #include: the Arduino IDE inserts its generated
// prototypes after the LAST #include line, and if that line sat inside
// a conditional block the prototypes would vanish when it is disabled.
#include <Wire.h>
// U8g2 in FULL BUFFER mode ("_F_"). The partial-buffer variants
// cannot hold a whole frame, so an animation drawn across the full
// height would tear; the full buffer costs 1 kB of RAM and is the
// only mode in which the arrow lane can be redrawn atomically.
#include <U8g2lib.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <unistd.h>
#include <sys/stat.h>
#include <lwip/sockets.h>
#include <esp_arduino_version.h>
#include "config.h"
#include "NetSupervisor.h"
#include "RebootGate.h"
#include "QueueStore.h"
#include "SpTypes.h"
#include "HouseCmd.h"

// Pinned build: see BUILD.md. The 2.x core lacks WiFi.STA, ledcAttach()
// and the esp_task_wdt_config_t API this file uses.
static_assert(ESP_ARDUINO_VERSION_MAJOR >= 3,
              "SolarPulse needs the esp32 Arduino core 3.x (built and pinned on 3.3.12, see BUILD.md)");
// Patch 8: standalone. The device itself is the only Firebase writer;
// there is no local web server, no mDNS and no PC relay any more.
static_assert(sizeof(FIREBASE_HOST) > 8, "config.h: FIREBASE_HOST is required (the device writes Firebase itself)");

// Patch 8 timings (override in config.h if ever needed).
#ifndef CLOUD_START_GRACE_MS        // no TLS before the BMS link is up, or this long
#define CLOUD_START_GRACE_MS 90000UL
#endif
#ifndef HOUSE_COMMAND_POLL_MS       // travel mode only: how often /commands/house is read
#define HOUSE_COMMAND_POLL_MS 3000UL
#endif
#ifndef HOUSE_COMMAND_MAX_AGE_S     // a web command older than this is refused
#define HOUSE_COMMAND_MAX_AGE_S 60
#endif
#ifndef UPLOAD_FAST_MS              // backlog upload pace while more than a batch waits
#define UPLOAD_FAST_MS 2000UL
#endif
#ifndef COUNTER_SAVE_MS             // restart-resume: counters to NVS (changed values only)
#define COUNTER_SAVE_MS 60000UL
#endif
static_assert(QUEUE_BATCH >= 1 && QUEUE_BATCH <= sp::QB_MAX_LINES, "QUEUE_BATCH must be 1..32");

enum NetworkCheck : uint8_t { NET_UNKNOWN, NET_UP, NET_DOWN };
enum class WifiLinkState : uint8_t { Starting, Reconnecting, Dhcp, Up, Verifying, Zombie };

// ============================================================
//  SECTION 1 - SHARED DATA MODEL
// ============================================================

// struct BmsData and struct Note live in config.h: the Arduino IDE
// inserts auto-generated prototypes right after the last #include,
// so any type named in a function signature must be visible by then.
static BmsData          bmsShared;                 // guarded by dataMux
static SemaphoreHandle_t dataMux = nullptr;
static SemaphoreHandle_t fsLock  = nullptr;

#define DATA_LOCK()   do { if (dataMux) xSemaphoreTake(dataMux, portMAX_DELAY); } while (0)
#define DATA_UNLOCK() do { if (dataMux) xSemaphoreGive(dataMux); } while (0)
#define FS_LOCK()     do { if (fsLock)  xSemaphoreTake(fsLock,  portMAX_DELAY); } while (0)
#define FS_UNLOCK()   do { if (fsLock)  xSemaphoreGive(fsLock);  } while (0)
// Patch 7: bounded waits. loopTask uses LOOP_FS_WAIT_MS and defers the
// work when the lock is busy; async handlers use API_FS_WAIT_MS and
// answer 503. Only netTask may wait longer. Pair with FS_UNLOCK().
static inline bool fsTryLock(uint32_t ms) {
  return !fsLock || xSemaphoreTake(fsLock, pdMS_TO_TICKS(ms)) == pdTRUE;
}

// Atomic snapshot for readers. Copying 90-odd bytes under the mutex
// is far cheaper than every consumer racing individual fields.
static BmsData bmsGet() {
  BmsData copy;
  DATA_LOCK();
  copy = bmsShared;
  DATA_UNLOCK();
  return copy;
}

// ---- energy accounting (written only by the control task) ----
static float   todayChgWh = 0, todayDisWh = 0, todayPeakW = 0;
static float   todayPvWh  = 0;            // retained for the stored schema
static double  lifeChgWh  = 0, lifeDisWh  = 0;
static int32_t dayStamp   = 0;            // YYYYMMDD of the day in progress
static int32_t daySynced  = 0;            // last YYYYMMDD confirmed in Firebase
static uint8_t todayMinSoc = 100;
static bool    ntpSynced  = false;

static float   pvW = 0;                   // instantaneous array power, W
static float   loadW = 0;                 // instantaneous house draw, W

// harvest = what actually went into storage, measured by the BMS.
// See config.h section 6.
// PART I. Was a choice between an ADC integration and the BMS
// figure. There is no ADC any more, so it is simply the BMS figure.
// todayPvWh survives only so the stored NVS schema is unchanged.
static inline float harvestWhToday() {
  return todayChgWh;
}

// ---- link + control state ----
static volatile BleState bleState = BLE_OFF;
static volatile uint32_t bleReconnects = 0;

static Source   srcActual   = SRC_NONE;   // what is closed right now
static Source   srcTarget   = SRC_NONE;   // what the changeover is heading to
static Source   manualSrc   = SRC_NONE;   // web override, SRC_NONE = automatic
static uint32_t manualSince = 0;
static uint32_t srcSince    = 0;
static uint32_t deadUntil   = 0;
static bool     inChangeover = false;
static const char* srcReason = "boot";

// ---- measured PV history (v7: replaces the online forecast) ----
// Declared here rather than beside the predictor because
// buildLiveJson() reports it and is defined much earlier; only
// functions get auto-generated prototypes, variables do not.
//
// Indexed BY DATE, not by position: a reboot or a missed day
// cannot shift the alignment and silently attribute one day's
// generation to another.
static PvDay    pvHist[PV_HIST_DAYS];

// ---- real-time PV evidence (control task only) ----
// Cumulative minutes today with net pack power >= PV_GOOD_W inside
// the counting window. Monotonic within a day, so the verdict it
// feeds cannot oscillate. Persisted with the other counters so a
// midday reboot does not throw the day's evidence away.
static int      pvGoodMin      = 0;
static uint32_t pvAccumMs      = 0;       // sub-minute remainder

// ---- online forecast cache (netTask only, read anywhere) ----
// The SECOND opinion, subordinate to the PV history above. See
// config.h 8d/8k. Indexed by date for the same reason pvHist is.
static WxDay    wxCache[WEATHER_DAYS];
static int32_t  wxFetchedStamp = 0;       // date of the last good fetch
static uint32_t wxNextTry      = 0;       // millis() of the next attempt
static uint32_t wxFails        = 0;
static bool     wxEverOk       = false;
static int32_t  wxLastMorning  = 0;       // date of the last morning refresh

// ---- learned forecast bias (section 11d, DISPLAY ONLY) ----
// One entry per WxCond. Never read by section 12.
static WxBias   wxBias[8];

// ---- battery ETA smoothing (section 11e, DISPLAY ONLY) ----
// A rolling mean of the ALREADY FILTERED pvFilt / loadFilt, so the
// remaining-time figure moves at reading speed. No new measurement.
static float    etaRingL[ETA_AVG_MINUTES] = {0};
static float    etaRingC[ETA_AVG_MINUTES] = {0};
static uint8_t  etaRingN = 0, etaRingHead = 0;
static float    etaAccL = 0, etaAccC = 0;
static uint16_t etaAccN = 0;
static uint32_t etaAccMs = 0;

// ---- v7 measurement stabilisation (control task only) ----
//
// Nothing in the source state machine reads a raw sample any more.
// See config.h section 8j for why: parseCellInfo() writes soc
// straight from a frame byte, and one bad byte used to be enough
// to move a mains relay.
static int      socStableVal = -1;        // validated SoC, -1 = unknown
static int      socPending   = -1;        // candidate failing validation
static uint8_t  socPendCount = 0;
static int      socTrendRing[SOC_TREND_SPAN] = {0};
static uint8_t  socTrendN    = 0;
static uint8_t  socTrendHead = 0;
static uint32_t socTrendMs   = 0;
static int      socTrend     = 0;         // -1 falling, 0 flat, +1 rising

static float    pvFilt   = 0;             // low-pass array watts
static float    loadFilt = 0;             // low-pass house draw
static float    packVFilt = 0;            // low-pass pack volts (8p)
static bool     packVOk  = false;         // has a plausible sample landed
static bool     filtInit = false;

// ---- CEB source state machine ----
static bool     cebOn      = false;       // authoritative CEB request
static uint32_t cebSince   = 0;           // millis() when CEB engaged
static uint16_t cebRelMin  = 0;           // today's release deadline, minutes

// Persistence gates. Every engage/release condition passes through
// one of these, so no transition can come from a single sample.
// pCritical retired with the deep-discharge backstop (part B.5).
static Persist  pEngage, pRelease, pLostBms, pUrgent;
// Voltage floor (8p) and the solar-day classifier (8q). Both use the
// same debounce discipline as everything else in section 12.
static Persist  pVoltLow, pVoltOk, pPoorDay, pGoodDay;
static bool     cebVoltArmed = false;     // Schmitt state of the V floor
static bool     poorSolarDay = false;     // latched day classification
static bool     cebSolarHold = false;     // release delayed by 8q
static bool     cebLowArmed = false;      // Schmitt state of the CEB floor
static SrcPhase srcPhase   = SRCP_WAIT;   // startup stabilisation
static bool     srcEverSet = false;       // has a source ever been commanded
static uint32_t srcLastRej = 0;           // rejected-transition log throttle

// ---- boot diagnostics + source persistence (config.h 8o) ----
static esp_reset_reason_t bootReason = ESP_RST_UNKNOWN;
static bool     clockTrusted = false;     // RTC survived the reset
static bool     srcRestored  = false;     // NVS state re-applied at boot
static char     srcRestoreMsg[128] = "";  // printed once Serial is up
static SrcReason srcLastReason = SR_NONE;
static uint32_t relayOps = 0;             // lifetime transfer count
static bool     sysFault = false;         // panic / brownout / watchdog boot
static ResetRec resetLog[RESET_LOG_N];

// ---- last panic, decoded from the core dump at boot ----
static char     panicTask[16] = "";
static uint32_t panicPc = 0;
static uint32_t panicBt[8] = {0};
static uint8_t  panicBtN = 0;

// Task handles, declared here rather than beside diagTick() because
// buildLiveJson() publishes their stack watermarks and is defined
// much earlier in the file.
static TaskHandle_t hBle = nullptr, hNet = nullptr;
// Stack high-water marks in bytes (lowest free stack ever), ble/net/loop.
// Refreshed by diagTick(); read by /api/health.
static uint16_t stkHwm[3] = {0, 0, 0};
// This boot's reason as the reset ring records it: an esp_reset_reason()
// value, or RESET_NET_RECOVERY / RESET_HEAP_GUARD for a gated reboot.
#define RESET_NET_RECOVERY 100
#define RESET_HEAP_GUARD   101
static uint8_t bootReasonEx = 0;

// Heap / stack trend. Reporting only; nothing here can move a relay.
static uint32_t heapMinEver = 0xFFFFFFFF;
static uint32_t heapLastLog = 0;
static uint32_t loopLastMs  = 0;

// Transfer-burst diagnostic (config.h 8o).
static uint32_t xferTimes[XFER_BURST_N] = {0};
static uint8_t  xferHead = 0;
static bool     xferBurst = false;

// WiFi/BLE coexistence gate. bleTask sets it while it is walking the
// GATT table; netTask declines to start a TLS handshake meanwhile.
// A flag, not a delay -- neither task ever blocks on the other.
static volatile bool bleBusy = false;

// The reverse direction (Patch 7): netTask sets a deadline while a Wi-Fi
// join is in flight and bleTask does not start a (re)connect before it.
// A deadline rather than a flag, so a join that never reports back
// cannot hold BLE off for longer than NET_JOIN_TIMEOUT_MS.
static std::atomic<uint32_t> wifiJoinUntil{0};
static inline bool wifiJoinActive(uint32_t now) {
  const uint32_t u = wifiJoinUntil.load();
  return u && (int32_t)(u - now) > 0;
}


static std::atomic<bool> travelMode{false};
static portMUX_TYPE pirMux = portMUX_INITIALIZER_UNLOCKED;
static bool     pirActive   = false;      // protected by pirMux
static uint32_t pirMotionMs = 0;          // protected by pirMux
static bool     lightOn     = false;      // switched load circuit state
static LightMode lightMode  = LIGHT_AUTO; // AUTO (Patch 8: the local web override is gone)
static LightMode lightModeBeforeTravel = LIGHT_AUTO;  // restored on exit
static uint32_t travelSecToday = 0;       // travel-mode runtime today
static uint32_t lightSecToday = 0;        // lights runtime today, seconds
// PART D. The one automatic load trip. Latched with hysteresis so a
// SoC sitting on the boundary cannot flick the lights.
static bool     loadCut     = false;      // true = load shed at LOAD_CUT_SOC
static bool     emergAlarm  = false;      // latched at SOC_EMERGENCY while discharging
// Night alarm (config.h 8r). DISPLAY AND BUZZER ONLY -- no part of
// section 12 reads any of these.
static std::atomic<bool> nightAlarm{false};      // latched 23:00 low-pack warning
static std::atomic<bool> nightAcked{false};      // cleared from the dashboard
static int32_t  nightArmDay = 0;          // date the alarm last armed
static BuzzTone buzzMode    = BUZZ_SILENT;
static uint32_t utilitySecToday = 0;

// ---- plumbing ----
static Preferences prefs;
static bool     fsOk = false;
static int32_t  clockAdj = 0;

// ---- Patch 8: remote light control in travel mode (HouseCmd.h) ----
// loopTask owns all of these (travelTask writes, buildLiveJson reads);
// netTask only drops a parsed command into houseCmdQ.
static QueueHandle_t houseCmdQ = nullptr;
static char     travelSession[17] = "";   // NVS "hses"; new one on every switch edge
static char     houseCmdId[21]    = "";   // NVS "hcid"; last command processed
static char     houseCmdStatus[24] = "idle";  // NVS "hcst"
static uint8_t  travelOverride    = 0;    // 0 schedule, 1 on, 2 off; NVS "hov"
static int64_t  travelOverrideUntil = 0;  // epoch s; NVS "hou"
static std::atomic<bool> livePushSoon{false};   // netTask: push /live early
static uint32_t bootCount = 0;            // NVS "boots", shown in /live

// ============================================================
//  SECTION 2 - SMALL HELPERS
// ============================================================
static uint16_t u16(const uint8_t* d, int i) { return d[i] | (d[i + 1] << 8); }
static uint32_t u32(const uint8_t* d, int i) {
  return (uint32_t)d[i] | ((uint32_t)d[i+1] << 8) | ((uint32_t)d[i+2] << 16) | ((uint32_t)d[i+3] << 24);
}
static int16_t s16(const uint8_t* d, int i) { return (int16_t)u16(d, i); }
static int32_t s32(const uint8_t* d, int i) { return (int32_t)u32(d, i); }

static uint8_t sumCrc(const uint8_t* d, uint16_t n) {
  uint8_t c = 0;
  for (uint16_t i = 0; i < n; i++) c += d[i];
  return c;
}

time_t nowEpoch() { time_t t; time(&t); return t; }
bool   timeReady() { return nowEpoch() > 1700000000L; }

// Patch 7 (daily totals): the time zone used to be set only by
// configTime() in onWifiUp(). Until Wi-Fi joined, every localtime()
// was UTC, so a reboot between 00:00 and 05:30 local saw the date go
// BACK one day and closed the day in progress early with near-zero
// counters; the real row was then skipped as a duplicate at midnight.
// Set the same TZ string configTime() builds (esp32-hal-time.c
// setTimeZone(-TZ_OFFSET_SEC, 0)) before anything reads the clock.
// configTime() later sets the identical string, so nothing else moves.
static void tzApplyEarly() {
  const long off = -(long)TZ_OFFSET_SEC;
  char cst[24], cdt[24], tz[48];
  if (off % 3600) {
    snprintf(cst, sizeof(cst), "UTC%ld:%02u:%02u", off / 3600, (unsigned)abs((int)((off % 3600) / 60)), (unsigned)abs((int)(off % 60)));
    snprintf(cdt, sizeof(cdt), "DST%ld:%02u:%02u", off / 3600, (unsigned)abs((int)((off % 3600) / 60)), (unsigned)abs((int)(off % 60)));
  } else {
    snprintf(cst, sizeof(cst), "UTC%ld", off / 3600);
    snprintf(cdt, sizeof(cdt), "DST%ld", off / 3600);
  }
  snprintf(tz, sizeof(tz), "%s%s", cst, cdt);
  setenv("TZ", tz, 1);
  tzset();
}

// ---- boot diagnostics (config.h 8o) ------------------------------
const char* resetReasonName(uint8_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "SDIO";
    case RESET_NET_RECOVERY: return "NET_RECOVERY";   // Patch 7 gated reboot, Wi-Fi ladder step 3
    case RESET_HEAP_GUARD:   return "HEAP_GUARD";     // Patch 7 gated reboot, heap fragmentation
    default:                return "UNKNOWN";
  }
}

// A reset that indicates something went wrong, as opposed to a
// deliberate power-up or an upload.
static bool resetIsFault(uint8_t r) {
  return r == ESP_RST_PANIC || r == ESP_RST_BROWNOUT ||
         r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
}

// Does the RTC keep counting across this kind of reset? Only a loss
// of power stops it -- and that is exactly the case where the age of
// a stored record cannot be measured. See config.h 8o.
static bool resetKeepsClock(uint8_t r) {
  return !(r == ESP_RST_POWERON || r == ESP_RST_BROWNOUT || r == ESP_RST_UNKNOWN);
}

bool localNow(struct tm* out) {
  time_t t = nowEpoch();
  if (t < 1700000000L) return false;
  localtime_r(&t, out);
  return true;
}

int32_t dateStamp(time_t t) {
  struct tm tmv; localtime_r(&t, &tmv);
  return (tmv.tm_year + 1900) * 10000 + (tmv.tm_mon + 1) * 100 + tmv.tm_mday;
}
void dateString(time_t t, char* out) {
  struct tm tmv; localtime_r(&t, &tmv);
  strftime(out, 12, "%Y-%m-%d", &tmv);
}
// 20260801 -> "2026-08-01"
void stampToString(int32_t s, char* out) {
  // Clamped so the 12-byte destination is provably large enough.
  // Real stamps are always in range; this only pins the bound.
  int y = (int)(s / 10000), m = (int)((s / 100) % 100), d = (int)(s % 100);
  if (y < 0) y = 0; else if (y > 9999) y = 9999;
  if (m < 0) m = 0; else if (m > 99)   m = 99;
  if (d < 0) d = 0; else if (d > 99)   d = 99;
  snprintf(out, 12, "%04d-%02d-%02d", y, m, d);
}

// Link health is judged on DATA, never on the socket. See defect 2.
static bool bmsFresh() {
  uint32_t last = bmsShared.lastFrameMs;     // 32-bit read is atomic
  return last && (millis() - last) < BMS_FRAME_TIMEOUT_MS;
}
static bool bmsLost() {
  uint32_t last = bmsShared.lastFrameMs;
  return !last || (millis() - last) > 300000UL;
}

const char* srcName(Source s) {
  return s == SRC_SOLAR ? "solar" : s == SRC_UTILITY ? "utility" : "none";
}
const char* bleStateName(BleState s) {
  switch (s) {
    case BLE_IDLE:       return "idle";
    case BLE_CONNECTING: return "connecting";
    case BLE_DISCOVER:   return "discovering";
    case BLE_WAIT_DATA:  return "waiting";
    case BLE_STREAMING:  return "streaming";
    default:             return "off";
  }
}


// ============================================================
//  SECTION 3 - JK BMS PROTOCOL
//
//  parseCellInfo() runs on the NimBLE host task. It must stay a
//  pure memcpy-and-scale routine: no flash, no network, no NVS,
//  no logging beyond a counter. See defect 1 in the header.
// ============================================================
static uint8_t  frameBuf[400];
static uint16_t frameLen = 0;
static volatile uint8_t rawLogLeft = 10;

static void parseCellInfo(const uint8_t* d) {
  DATA_LOCK();
  for (int i = 0; i < 4; i++) bmsShared.cell[i] = u16(d, 6 + i * 2) * 0.001f;
  bmsShared.mosT      = s16(d, 144) * 0.1f;
  bmsShared.packV     = u32(d, 150) * 0.001f;
  bmsShared.packI     = s32(d, 158) * 0.001f;
  bmsShared.packW     = bmsShared.packV * bmsShared.packI;
  bmsShared.t1        = s16(d, 162) * 0.1f;
  bmsShared.t2        = s16(d, 164) * 0.1f;
  bmsShared.errBits   = u32(d, 166);
  bmsShared.balI      = s16(d, 170) * 0.001f;
  bmsShared.balancing = d[172] != 0x00;
  bmsShared.soc       = d[173];
  bmsShared.remainAh  = u32(d, 174) * 0.001f;
  bmsShared.fullAh    = u32(d, 178) * 0.001f;
  bmsShared.cycles    = u32(d, 182);
  bmsShared.soh       = d[190];
  bmsShared.chgMos    = d[198] != 0;
  bmsShared.disMos    = d[199] != 0;
  bmsShared.lastFrameMs = millis();
  bmsShared.frameCount++;
  DATA_UNLOCK();
  rawLogLeft = 0;                       // stop raw dumping once parsing works
}

static void assembleFrame(const uint8_t* data, size_t len) {
  if (len >= 4 && data[0]==0x55 && data[1]==0xAA && data[2]==0xEB && data[3]==0x90)
    frameLen = 0;
  if (frameLen + len > sizeof(frameBuf)) { frameLen = 0; return; }
  memcpy(frameBuf + frameLen, data, len);
  frameLen += len;

  if (frameLen >= 300) {
    if (sumCrc(frameBuf, 299) == frameBuf[299]) {
      if (frameBuf[4] == 0x02) parseCellInfo(frameBuf);
    }
    frameLen = 0;
  }
}

static void notifyCB(NimBLERemoteCharacteristic* c, uint8_t* data, size_t len, bool) {
  if (rawLogLeft) {
    rawLogLeft--;
    Serial.printf("[BLE] notify h=0x%02X len=%u first8=", c->getHandle(), (unsigned)len);
    for (size_t i = 0; i < len && i < 8; i++) Serial.printf("%02X ", data[i]);
    Serial.println();
  }
  assembleFrame(data, len);
}

// ---------------------------------------------------------------
// Reverse-engineered from a real JK app BLE capture (btsnoop) on
// this exact BMS (hw V21H). These two 20-byte frames are sent
// verbatim by the official app before it will stream cell data.
// The trailing bytes are NOT random/session-based: they were
// identical across two separate connection sessions captured
// 14 minutes apart, so they are a fixed key this firmware relies
// on. Zero-padding is silently ignored by the BMS.
// Both go to UUID 0xFFE1 only.
// ---------------------------------------------------------------
static const uint8_t CMD_DEVICE_INFO[20] = {
  0xAA,0x55,0x90,0xEB,0x97,0x00,
  0x97,0xA2,0x55,0x53,0xBE,0xF1,0xFC,0xF9,0x79,0x6B,0x52,0x14,
  0x13,0xF3
};
static const uint8_t CMD_CELL_INFO[20] = {
  0xAA,0x55,0x90,0xEB,0x96,0x00,
  0xE9,0xE2,0x2D,0x51,0x8E,0x1F,0x56,0x08,0x57,0x27,0xA7,0x05,
  0xD4,0x62
};

// ============================================================
//  SECTION 4 - BLE LINK TASK
//
//  Owns the whole BMS connection lifecycle. This is the only
//  task allowed to call NimBLE connect/disconnect, so there is
//  no way for two contexts to fight over the client handle.
// ============================================================
static NimBLEClient* bleClient = nullptr;
static NimBLERemoteCharacteristic* chrFfe1 = nullptr;
static volatile bool bleLinkUp = false;        // ACL state from callbacks

class ClientCB : public NimBLEClientCallbacks {
  void onConnect(NimBLEClient*) override { bleLinkUp = true; }
  void onDisconnect(NimBLEClient*, int /* reason */) override {
    bleLinkUp = false;
    chrFfe1 = nullptr;                          // handle is dead, never reuse
    Serial.println("[BLE] disconnected");
  }
};
static ClientCB clientCb;                       // static: never leaks

static void bmsSend(const uint8_t* frame) {
  NimBLERemoteCharacteristic* c = chrFfe1;
  if (!c || !bleLinkUp) return;
  c->writeValue((uint8_t*)frame, 20, false);    // write without response
}

// Walk the GATT table and subscribe. Returns false on any problem;
// the caller then tears the link down rather than limping on.
static bool bleDiscover() {
  chrFfe1 = nullptr;
  rawLogLeft = 10;

  NimBLERemoteService* svc = bleClient->getService(NimBLEUUID((uint16_t)0xFFE0));
  if (!svc) { Serial.println("[BLE] service 0xffe0 missing"); return false; }

  NimBLERemoteCharacteristic* c = svc->getCharacteristic(NimBLEUUID((uint16_t)0xFFE1));
  if (!c) { Serial.println("[BLE] characteristic 0xffe1 missing"); return false; }

  Serial.printf("[BLE] ffe1 handle=0x%02X notify=%d writeNR=%d\n",
                c->getHandle(), c->canNotify(), c->canWriteNoResponse());

  if (!c->canNotify() || !c->subscribe(true, notifyCB, true)) {
    Serial.println("[BLE] subscribe to 0xffe1 failed");
    return false;
  }
  chrFfe1 = c;
  Serial.println("[BLE] subscribed to 0xffe1");
  return true;
}

// Full teardown. Called on every failure path so a half-open link
// or a stale characteristic handle can never survive into the next
// attempt -- that was one of the ways v3 got stuck.
static void bleTeardown(const char* why) {
  Serial.printf("[BLE] teardown: %s\n", why);
  chrFfe1 = nullptr;
  if (bleClient && bleClient->isConnected()) bleClient->disconnect();
  // give the stack a moment to run the disconnect callback
  for (int i = 0; i < 20 && bleLinkUp; i++) vTaskDelay(pdMS_TO_TICKS(25));
  bleLinkUp = false;
}

static void bleTask(void*) {
  esp_task_wdt_add(NULL);

  uint32_t backoff      = BLE_BACKOFF_MIN_MS;
  uint32_t nextAttempt  = 0;
  uint32_t stateSince   = millis();
  uint32_t lastKeepAlive = 0;
  // frameCount at the moment we subscribed. "Has this session
  // produced data?" must be judged against THIS connection, not
  // against lastFrameMs, which survives a reconnect and would make
  // every retry look instantly healthy.
  uint32_t framesAtSubscribe = 0;

  bleClient = NimBLEDevice::createClient();
  bleClient->setClientCallbacks(&clientCb, false);
  bleClient->setConnectTimeout(BLE_CONNECT_TIMEOUT_S * 1000UL);
  bleState = BLE_IDLE;

  for (;;) {
    esp_task_wdt_reset();
    uint32_t now = millis();

    switch (bleState) {

      case BLE_IDLE:
        // Patch 7: a BLE (re)connect never starts while netTask is in
        // the middle of a WiFi join -- both want the radio for scans and
        // the join is the shorter of the two. The flag is a deadline, so
        // a join that never reports back cannot hold BLE off for more
        // than NET_JOIN_TIMEOUT_MS.
        if ((int32_t)(now - nextAttempt) >= 0 && !wifiJoinActive(now)) {
          bleState = BLE_CONNECTING;
          stateSince = now;
        }
        break;

      case BLE_CONNECTING: {
        Serial.printf("[BLE] connecting (backoff %lus)...\n", (unsigned long)(backoff / 1000));
        bool ok = bleClient->connect(NimBLEAddress(BMS_MAC, BLE_ADDR_PUBLIC));
        if (!ok) {
          Serial.println("[BLE] connect failed (JK app still open?)");
          bleTeardown("connect failed");
          backoff = min(backoff * 2, (uint32_t)BLE_BACKOFF_MAX_MS);
          nextAttempt = millis() + backoff;
          bleState = BLE_IDLE;
          break;
        }
        Serial.println("[BLE] connected");
        bleState = BLE_DISCOVER;
        stateSince = millis();
        break;
      }

      case BLE_DISCOVER: {
        vTaskDelay(pdMS_TO_TICKS(300));         // let the stack settle
        if (!bleDiscover()) {
          bleTeardown("discovery failed");
          backoff = min(backoff * 2, (uint32_t)BLE_BACKOFF_MAX_MS);
          nextAttempt = millis() + backoff;
          bleState = BLE_IDLE;
          break;
        }
        vTaskDelay(pdMS_TO_TICKS(300));
        bmsSend(CMD_DEVICE_INFO);
        vTaskDelay(pdMS_TO_TICKS(300));
        bmsSend(CMD_CELL_INFO);
        Serial.println("[BLE] wake sequence sent");
        framesAtSubscribe = bmsShared.frameCount;
        lastKeepAlive = millis();
        stateSince    = millis();
        bleState      = BLE_WAIT_DATA;
        break;
      }

      case BLE_WAIT_DATA: {
        if (!bleLinkUp) {
          bleTeardown("link dropped while waiting for data");
          backoff = min(backoff * 2, (uint32_t)BLE_BACKOFF_MAX_MS);
          nextAttempt = millis() + backoff;
          bleState = BLE_IDLE;
          break;
        }
        if (bmsShared.frameCount != framesAtSubscribe) {   // data on THIS link
          Serial.println("[BLE] streaming");
          // Backoff is NOT forgiven here. One frame proves the link
          // came up, not that it will stay up; BLE_STREAMING clears
          // the backoff only after BLE_STABLE_AFTER_MS of real data.
          stateSince = millis();
          bleState   = BLE_STREAMING;
          break;
        }
        // Still waiting for the first frame of this session. Re-poking
        // here is legitimate -- the stream has not started yet -- but
        // each write chirps the BMS buzzer, so keep it slow.
        if (now - lastKeepAlive >= BMS_NUDGE_AFTER_MS) {
          lastKeepAlive = now;
          Serial.println("[BLE] no frames yet, resending wake sequence");
          bmsSend(CMD_DEVICE_INFO);
          vTaskDelay(pdMS_TO_TICKS(150));
          bmsSend(CMD_CELL_INFO);
        }
        if (now - stateSince > BMS_HANDSHAKE_MS) {
          bleTeardown("subscribed but BMS never sent data");
          bleReconnects++;
          backoff = min(backoff * 2, (uint32_t)BLE_BACKOFF_MAX_MS);
          nextAttempt = millis() + backoff;
          bleState = BLE_IDLE;
        }
        break;
      }

      case BLE_STREAMING: {
        // THE FIX FOR DEFECT 2. A live socket is not a live link:
        // supervise the data, and treat silence as failure.
        //
        // Backoff is only forgiven once the session has actually held
        // up for BLE_STABLE_AFTER_MS. Resetting it on the first frame
        // (v4.0) meant a link that connected, delivered one frame and
        // dropped kept retrying at the 3 s floor forever -- a BLE
        // connection, and therefore a BMS buzzer chirp, every 3 s.
        if (backoff != BLE_BACKOFF_MIN_MS && now - stateSince >= BLE_STABLE_AFTER_MS) {
          backoff = BLE_BACKOFF_MIN_MS;
          Serial.println("[BLE] link stable, backoff reset");
        }

        if (!bleLinkUp) {
          bleTeardown("stack reported disconnect");
          bleReconnects++;
          backoff = min(backoff * 2, (uint32_t)BLE_BACKOFF_MAX_MS);
          nextAttempt = millis() + backoff;
          bleState = BLE_IDLE;
          break;
        }
        if (!bmsFresh()) {
          bleTeardown("no frame for 20 s, link is dead");
          bleReconnects++;
          backoff = min(backoff * 2, (uint32_t)BLE_BACKOFF_MAX_MS);
          nextAttempt = millis() + backoff;
          bleState = BLE_IDLE;
          break;
        }

        // NO unconditional keep-alive. The BMS chirps its buzzer on
        // every command write it accepts, and it does not need the
        // request repeated -- the notify subscription streams on its
        // own. Only re-prime if the stream has actually gone quiet,
        // and then at most once per BMS_NUDGE_AFTER_MS.
        uint32_t quietFor = millis() - bmsShared.lastFrameMs;
        if (quietFor >= BMS_NUDGE_AFTER_MS && now - lastKeepAlive >= BMS_NUDGE_AFTER_MS) {
          lastKeepAlive = now;
          Serial.printf("[BLE] stream quiet %lu ms, re-priming\n", (unsigned long)quietFor);
          bmsSend(CMD_CELL_INFO);
        }
        break;
      }

      default:
        bleState = BLE_IDLE;
        break;
    }

    // Coexistence gate (config.h 8o), set from one place rather than
    // scattered through the cases so it cannot be left raised on an
    // error path. It is true exactly while the radio is busy bringing
    // the link up -- connect() and GATT discovery -- which is the
    // window that contends with a TLS handshake. netTask reads it and
    // skips its cloud work for one 100 ms pass. Neither task ever
    // blocks on the other and there is no delay involved.
    bleBusy = (bleState == BLE_CONNECTING || bleState == BLE_DISCOVER);

    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

// ============================================================
//  SECTION 5 - PV METERING + ENERGY INTEGRATION
// ============================================================
// PART I. The GPIO34/35 dividers are gone from the hardware, and so
// is the code that read them -- no analogRead survives anywhere in
// this file. Harvest is what the BMS measures flowing INTO the pack,
// which is the only calibrated number available and the one every
// other consumer already used.
static float readPvWatts(const BmsData& b) {
  return b.packW > 0 ? b.packW : 0;
}

// solarProducing() retired with the deep-discharge backstop that was
// its only caller (patch 6 part B.5). Nothing else in the firmware
// needed "is the array working right now" as a boolean -- the CEB
// release path uses the filtered charge power directly.

// ---- v7: measurement stabilisation (config.h section 8j) --------
//
// One-pole low-pass on the two power signals the controller reads.
// dt comes from integrateEnergy(), which already rejects gaps, so
// the filter cannot be stepped by a stalled link.
static void filterUpdate(float dt) {
  if (dt <= 0 || dt > 5.0f) return;
  if (!filtInit) { pvFilt = pvW; loadFilt = loadW; filtInit = true; return; }
  float a = dt / (PV_FILTER_TC_S + dt);
  pvFilt   += a * (pvW   - pvFilt);
  loadFilt += a * (loadW - loadFilt);
}

// Pack voltage, filtered exactly as the power signals are (config.h
// 8p). A sample outside the plausible window for a 4S pack is
// dropped rather than averaged in, for the same reason socUpdate()
// rejects an impossible SoC byte: one bad frame must not be able to
// reach a relay.
static void packVUpdate(float v, float dt) {
  if (v < PACK_V_VALID_MIN || v > PACK_V_VALID_MAX) return;
  if (!packVOk) { packVFilt = v; packVOk = true; return; }
  if (dt <= 0 || dt > 5.0f) return;
  float a = dt / (PACK_V_FILTER_TC_S + dt);
  packVFilt += a * (v - packVFilt);
}

// Validate one raw SoC byte and maintain the short-term trend.
//
// THE ROOT CAUSE OF THE REPORTED OSCILLATION. bmsShared.soc is frame
// byte 173 with no sanity check anywhere between the radio and the
// relay, so a single corrupt or transient frame reading 0% satisfied
// "soc <= SOC_CEB_ON", latched CEB, and held the house on mains for
// CEB_MIN_ON_MS before handing it back. Everything downstream now
// reads socStableVal instead, and a lone bad sample never reaches it.
//
// A sustained change IS still honoured: SOC_OUTLIER_CONFIRM repeats
// of the same implausible value are accepted, so a genuine BMS
// recalibration gets through within a few control ticks.
static bool bmsSnapshotFresh(const BmsData& b) {
  return b.lastFrameMs && millis() - b.lastFrameMs < BMS_FRAME_TIMEOUT_MS;
}

static void socUpdate(const BmsData& b, uint32_t now) {
  if (!bmsSnapshotFresh(b)) {
    // No data is UNKNOWN. It is never 0%, and nothing downstream may
    // turn it into 0% and then act on it.
    socStableVal = -1;
    socPending   = -1;
    socPendCount = 0;
    socTrendN    = 0;
    socTrend     = 0;
    return;
  }

  int raw = (int)b.soc;
  if (raw < SOC_VALID_MIN || raw > SOC_VALID_MAX) {
    socPending   = -1;                 // impossible value: drop it silently
    socPendCount = 0;
  } else if (socStableVal < 0) {
    socStableVal = raw;                // first reading establishes the value
    socPending   = -1;
    socPendCount = 0;
  } else if (raw - socStableVal <= SOC_MAX_JUMP &&
             socStableVal - raw <= SOC_MAX_JUMP) {
    socStableVal = raw;                // plausible step: accept
    socPending   = -1;
    socPendCount = 0;
  } else {
    int d = raw - socPending;
    if (socPending >= 0 && d <= 1 && d >= -1) socPendCount++;
    else { socPending = raw; socPendCount = 1; }
    if (socPendCount >= SOC_OUTLIER_CONFIRM) {
      Serial.printf("[soc] %d%% -> %d%% accepted after %u confirmations\n",
                    socStableVal, raw, (unsigned)socPendCount);
      socStableVal = raw;
      socPending   = -1;
      socPendCount = 0;
    } else {
      Serial.printf("[soc] rejected implausible sample %d%% (stable %d%%)\n",
                    raw, socStableVal);
    }
  }

  // Short-term trend over SOC_TREND_SPAN samples. Used for reporting
  // and diagnostics; the decision gates use persistence, not trend,
  // so a trend cannot on its own move a relay.
  if (socStableVal >= 0 &&
      (socTrendMs == 0 || (uint32_t)(now - socTrendMs) >= SOC_TREND_PERIOD_MS)) {
    socTrendMs = now;
    int oldest = socTrendRing[socTrendHead];     // slot about to be overwritten
    socTrendRing[socTrendHead] = socStableVal;
    socTrendHead = (uint8_t)((socTrendHead + 1) % SOC_TREND_SPAN);
    if (socTrendN < SOC_TREND_SPAN) socTrendN++;
    else socTrend = socStableVal > oldest ? 1 : socStableVal < oldest ? -1 : 0;
  }
}

const char* socTrendName() {
  if (socTrendN < SOC_TREND_SPAN) return "settling";
  return socTrend > 0 ? "rising" : socTrend < 0 ? "falling" : "flat";
}

// Time-based integration on the control tick. v3 integrated inside
// the BLE callback, so the sample rate followed the BMS frame rate
// and a stalled link silently froze the counters.
static void integrateEnergy(const BmsData& b) {
  static uint32_t lastMs = 0;
  uint32_t nowMs = millis();

  if (!bmsFresh()) {                 // no trustworthy data: pause cleanly
    lastMs = 0;
    pvW = 0;
    loadW = 0;
    filtInit = false;                // do not drag the filters across a gap
    packVOk  = false;                // and never judge voltage on stale data
    return;
  }

  pvW   = readPvWatts(b);
  loadW = b.packW < 0 ? -b.packW : 0;

  if (lastMs == 0) { lastMs = nowMs; return; }
  float dt = (nowMs - lastMs) / 1000.0f;
  lastMs = nowMs;
  if (dt <= 0 || dt > 5.0f) return;  // clamp: a gap is not energy

  filterUpdate(dt);                  // v7: filtered PV/load for the controller
  packVUpdate(b.packV, dt);          // 8p: filtered pack voltage

  float wh = b.packW * dt / 3600.0f;
  if (b.packI >  CURRENT_DEADBAND) { todayChgWh += wh;  lifeChgWh += wh; }
  if (b.packI < -CURRENT_DEADBAND) { todayDisWh += -wh; lifeDisWh += -wh; }
  if (b.packW > todayPeakW) todayPeakW = b.packW;
  if (b.soc && b.soc < todayMinSoc) todayMinSoc = b.soc;
  todayPvWh += pvW * dt / 3600.0f;

  // ---- real-time PV evidence ----
  // Count MINUTES the array spends genuinely working, inside the
  // daylight window. This is the corrective signal that lets today's
  // measurement override a wrong forecast (config.h 8f). It only
  // ever rises within a day, so the verdict it feeds cannot chatter.
  {
    struct tm tmv;
    if (localNow(&tmv) &&
        tmv.tm_hour >= PV_WINDOW_START_HOUR && tmv.tm_hour < PV_WINDOW_END_HOUR &&
        b.packW >= PV_GOOD_W) {
      pvAccumMs += (uint32_t)(dt * 1000.0f);
      while (pvAccumMs >= 60000UL) { pvAccumMs -= 60000UL; pvGoodMin++; }
    }
  }
}

// ============================================================
//  SECTION 6 - PERSISTENCE
// ============================================================
static void saveCounters() {
  prefs.putFloat("tc", todayChgWh);
  prefs.putFloat("td", todayDisWh);
  prefs.putFloat("tp", todayPeakW);
  prefs.putFloat("tv", todayPvWh);
  prefs.putDouble("lc", lifeChgWh);
  prefs.putDouble("ld", lifeDisWh);
  prefs.putInt("day", dayStamp);
  prefs.putInt("dsyn", daySynced);
  prefs.putUChar("mso", todayMinSoc);
  // "qp" (the old single-file queue offset) is no longer written: the
  // queue head lives in /q/head. It is still read once, at the first
  // boot after the upgrade, as a fallback for a missing /queue.pos.
  prefs.putInt("adj", clockAdj);
  prefs.putUInt("us", utilitySecToday);
  prefs.putUInt("ls", lightSecToday);
  prefs.putUInt("ts", travelSecToday);
  prefs.putInt("pvg", pvGoodMin);      // PV evidence survives a midday reboot
  prefs.putLong64("ep", (int64_t)nowEpoch());
}

// Patch 8 restart-resume: called every COUNTER_SAVE_MS (1 min) from loop().
// Writes only the keys whose value moved since the last write, so a
// restart loses at most a minute of energy accounting. The clock hint
// "ep" is refreshed every 5 min as before. saveCounters() (rollover,
// planned reboot) still writes everything.
static void saveCountersChanged() {
  static bool  primed = false;
  static float sTc, sTd, sTp, sTv;
  static double sLc, sLd;
  static int32_t sDay, sDsyn, sAdj, sPvg;
  static uint8_t sMso;
  static uint32_t sUs, sLs, sTs, sEpAt;
  const uint32_t now = millis();
  if (!primed) {
    // The values loadCounters() read are what NVS already holds.
    primed = true;
    sTc = todayChgWh; sTd = todayDisWh; sTp = todayPeakW; sTv = todayPvWh;
    sLc = lifeChgWh; sLd = lifeDisWh; sDay = dayStamp; sDsyn = daySynced;
    sMso = todayMinSoc; sAdj = clockAdj; sUs = utilitySecToday;
    sLs = lightSecToday; sTs = travelSecToday; sPvg = pvGoodMin; sEpAt = now;
  }
  if (todayChgWh != sTc) { prefs.putFloat("tc", todayChgWh); sTc = todayChgWh; }
  if (todayDisWh != sTd) { prefs.putFloat("td", todayDisWh); sTd = todayDisWh; }
  if (todayPeakW != sTp) { prefs.putFloat("tp", todayPeakW); sTp = todayPeakW; }
  if (todayPvWh  != sTv) { prefs.putFloat("tv", todayPvWh);  sTv = todayPvWh; }
  if (lifeChgWh  != sLc) { prefs.putDouble("lc", lifeChgWh); sLc = lifeChgWh; }
  if (lifeDisWh  != sLd) { prefs.putDouble("ld", lifeDisWh); sLd = lifeDisWh; }
  if (dayStamp   != sDay)  { prefs.putInt("day", dayStamp);   sDay = dayStamp; }
  if (daySynced  != sDsyn) { prefs.putInt("dsyn", daySynced); sDsyn = daySynced; }
  if (todayMinSoc != sMso) { prefs.putUChar("mso", todayMinSoc); sMso = todayMinSoc; }
  if (clockAdj   != sAdj)  { prefs.putInt("adj", clockAdj);   sAdj = clockAdj; }
  if (utilitySecToday != sUs) { prefs.putUInt("us", utilitySecToday); sUs = utilitySecToday; }
  if (lightSecToday   != sLs) { prefs.putUInt("ls", lightSecToday);   sLs = lightSecToday; }
  if (travelSecToday  != sTs) { prefs.putUInt("ts", travelSecToday);  sTs = travelSecToday; }
  if (pvGoodMin  != sPvg) { prefs.putInt("pvg", pvGoodMin); sPvg = pvGoodMin; }
  if (now - sEpAt >= 300000UL) { prefs.putLong64("ep", (int64_t)nowEpoch()); sEpAt = now; }
}

// ---- source persistence (config.h 8o) ----------------------------
//
// Written ONLY from a completed transfer, so the write count equals
// the transfer count -- roughly twice a day on this system.
static void sourceSave(Source s, SrcReason why) {
  prefs.putUChar(SRC_NVS_STATE,  (uint8_t)s);
  prefs.putLong64(SRC_NVS_EPOCH, (int64_t)nowEpoch());
  prefs.putUChar(SRC_NVS_REASON, (uint8_t)why);
  prefs.putChar(SRC_NVS_SOC,     (int8_t)(socStableVal < 0 ? -1 : socStableVal));
  prefs.putUInt(SRC_NVS_OPS,     relayOps);
  srcLastReason = why;
}

// Pull the faulting task, PC and backtrace out of the core dump
// left by the last panic, then ERASE it so the next panic is
// captured fresh rather than the first one being kept forever.
//
// This is the whole of Part A.1: no breadcrumbs, no guessing --
// the panic handler already recorded the truth, it was simply
// never read back.
static void panicCapture() {
  if (esp_core_dump_image_check() != ESP_OK) return;

  esp_core_dump_summary_t* sum =
      (esp_core_dump_summary_t*)malloc(sizeof(esp_core_dump_summary_t));
  if (!sum) return;                       // no heap: leave the dump for next boot

  if (esp_core_dump_get_summary(sum) == ESP_OK) {
    strncpy(panicTask, sum->exc_task, sizeof(panicTask) - 1);
    panicTask[sizeof(panicTask) - 1] = 0;
    panicPc = sum->exc_pc;
    panicBtN = (uint8_t)sum->exc_bt_info.depth;
    if (panicBtN > 8) panicBtN = 8;
    for (uint8_t i = 0; i < panicBtN; i++) panicBt[i] = sum->exc_bt_info.bt[i];

    prefs.putBytes("pnct", panicTask, sizeof(panicTask));
    prefs.putUInt("pncpc", panicPc);
    prefs.putBytes("pncbt", panicBt, sizeof(panicBt));
    prefs.putUChar("pncbn", panicBtN);
  }
  free(sum);
  esp_core_dump_image_erase();
}

static void panicLoad() {
  size_t n = prefs.getBytesLength("pnct");
  if (n == sizeof(panicTask)) prefs.getBytes("pnct", panicTask, sizeof(panicTask));
  panicPc  = prefs.getUInt("pncpc", 0);
  panicBtN = prefs.getUChar("pncbn", 0);
  if (prefs.getBytesLength("pncbt") == sizeof(panicBt))
    prefs.getBytes("pncbt", panicBt, sizeof(panicBt));
  if (panicBtN > 8) panicBtN = 8;
}

static void resetLogLoad() {
  size_t n = prefs.getBytesLength(RESET_LOG_NVS);
  if (n == sizeof(resetLog)) prefs.getBytes(RESET_LOG_NVS, resetLog, sizeof(resetLog));
  else                       memset(resetLog, 0, sizeof(resetLog));
}

// Push this boot onto the ring. One write per boot.
static void resetLogPush(uint8_t reason, int32_t stamp, uint16_t prevUpMin) {
  for (int i = RESET_LOG_N - 1; i > 0; i--) resetLog[i] = resetLog[i - 1];
  resetLog[0].stamp  = stamp;
  resetLog[0].upMin  = prevUpMin;
  resetLog[0].reason = reason;
  resetLog[0].pad    = 0;
  // Attach the faulting task to THIS boot's record, so the table
  // says not just "PANIC" but "PANIC in netTask".
  memset(resetLog[0].task, 0, sizeof(resetLog[0].task));
  strncpy(resetLog[0].task, panicTask, sizeof(resetLog[0].task) - 1);
  resetLog[0].pc = panicPc;
  prefs.putBytes(RESET_LOG_NVS, resetLog, sizeof(resetLog));
}

static void loadCounters() {
  todayChgWh = prefs.getFloat("tc", 0);
  todayDisWh = prefs.getFloat("td", 0);
  todayPeakW = prefs.getFloat("tp", 0);
  todayPvWh  = prefs.getFloat("tv", 0);
  lifeChgWh  = prefs.getDouble("lc", 0);
  lifeDisWh  = prefs.getDouble("ld", 0);
  dayStamp   = prefs.getInt("day", 0);
  daySynced  = prefs.getInt("dsyn", 0);
  todayMinSoc = prefs.getUChar("mso", 100);
  clockAdj   = prefs.getInt("adj", 0);
  utilitySecToday = prefs.getUInt("us", 0);
  lightSecToday   = prefs.getUInt("ls", 0);
  travelSecToday  = prefs.getUInt("ts", 0);
  pvGoodMin = prefs.getInt("pvg", 0);
  // Restore an approximate clock from NVS -- but ONLY if the RTC is
  // not already running. After a soft reset the RTC survived and is
  // strictly newer; overwriting it with the last saved epoch would
  // step the clock BACKWARDS and make the source-record age test in
  // section 8o read as older than it is.
  int64_t ep = prefs.getLong64("ep", 0);
  if (ep > 1700000000LL && !timeReady()) {
    struct timeval tv = { .tv_sec = (time_t)ep, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
  }
}

// ============================================================
//  SECTION 7 - JSON BUILDERS
// ============================================================
// The boot ring as a compact array: [["TASK_WDT",20260909,142],...]
// Written into a caller-supplied buffer with snprintf -- no String,
// so this cannot fragment the heap however long the box runs.
static int buildResetJson(char* out, size_t cap) {
  int n = snprintf(out, cap, "[");
  bool first = true;
  for (int i = 0; i < RESET_LOG_N && n < (int)cap; i++) {
    if (!resetLog[i].reason && !resetLog[i].stamp) continue;
    char tk[13];
    memcpy(tk, resetLog[i].task, 12); tk[12] = 0;
    n += snprintf(out + n, cap - n, "%s[\"%s\",%ld,%u,\"%s\",%lu]",
                  first ? "" : ",", resetReasonName(resetLog[i].reason),
                  (long)resetLog[i].stamp, (unsigned)resetLog[i].upMin,
                  tk, (unsigned long)resetLog[i].pc);
    first = false;
  }
  if (n < (int)cap) n += snprintf(out + n, cap - n, "]");
  return n;
}

// Patch 7: defined with the network and queue code further down.
static int      netRssi();
static uint32_t queueQueued();
static int      buildLiveExtra(char* out, size_t cap);

// Patch 7: called ONLY by liveSnapshotTick() on loopTask, once a second,
// into liveBuf under liveLock. /api/live and pushLive() copy that
// snapshot; nothing builds this on the async_tcp stack any more.
static int buildLiveJson(char* out, size_t cap) {
  static char resets[560];          // loopTask only: static keeps them off its stack
  buildResetJson(resets, sizeof(resets));
  static char extra[1100];
  if (buildLiveExtra(extra, sizeof(extra)) >= (int)sizeof(extra)) extra[0] = 0;
  BmsData b = bmsGet();
  time_t t = nowEpoch();
  return snprintf(out, cap,
    "{\"ts\":%ld,\"ntp\":%s,"
    "\"v\":%.2f,\"i\":%.2f,\"p\":%.1f,\"soc\":%u,\"remAh\":%.1f,"
    "\"c1\":%.3f,\"c2\":%.3f,\"c3\":%.3f,\"c4\":%.3f,"
    "\"t1\":%.1f,\"t2\":%.1f,\"mosT\":%.1f,\"balI\":%.3f,\"bal\":%s,"
    "\"chgMos\":%s,\"disMos\":%s,\"err\":%lu,\"soh\":%u,\"cyc\":%lu,"
    "\"todayChg\":%.1f,\"todayDis\":%.1f,\"peakW\":%.1f,"
    "\"lifeChg\":%.0f,\"lifeDis\":%.0f,"
    "\"pvW\":%.1f,\"loadW\":%.1f,\"gridW\":%.1f,\"harvestWh\":%.1f,"
    "\"src\":\"%s\",\"relayU\":%s,\"relayS\":%s,\"why\":\"%s\","
    "\"manual\":%s,\"travel\":%s,\"light\":%s,\"utilMin\":%lu,"
    "\"rainy\":%s,\"nightFloor\":%d,"
    "\"ceb\":%s,\"cebOn\":%d,\"cebOff\":%d,\"cebRel\":\"%02d:%02d\","
    "\"house\":\"%s\","
    "\"wx\":\"%s\",\"wxOk\":%s,\"wxIcon\":\"%s\",\"wxText\":\"%s\","
    "\"wxSource\":\"%s\",\"wxScore\":%d,\"wxDays\":%d,"
    "\"fcCond\":\"%s\",\"fcText\":\"%s\",\"fcClass\":\"%s\","
    "\"fcAgeDays\":%d,\"fcConf\":%d,\"pvConf\":%d,\"wxAgree\":\"%s\","
    "\"fcCloud\":%d,\"fcRain\":%.1f,"
    "\"baseWh\":%.0f,\"predTodayWh\":%.0f,"
    "\"boot\":\"%s\",\"sysFault\":%s,\"relayOps\":%lu,"
    "\"panicTask\":\"%s\",\"panicPc\":%lu,"
    "\"heapBlock\":%lu,\"stkBle\":%u,\"stkNet\":%u,\"stkLoop\":%u,"
    "\"packV\":%.2f,\"packVOk\":%s,\"vCebOn\":%.2f,\"vCebOff\":%.2f,"
    "\"solarDay\":\"%s\",\"solarRatio\":%d,\"cebHold\":%s,\"cebHoldTill\":\"%02d:%02d\","
    "\"nightAlarm\":%s,\"nightWarn\":%d,"
    "\"srcRestored\":%s,\"xferBurst\":%s,\"heapMin\":%lu,\"resets\":%s,"
    "\"lightMode\":\"%s\",\"lightMin\":%lu,\"loadCut\":%s,"
    "\"travel\":%s,\"travelMin\":%lu,\"loadCutSoc\":%d,"
    "\"lightOn\":\"%02d:%02d\",\"lightOff\":\"%02d:%02d\","
    "\"tomCond\":\"%s\",\"tomText\":\"%s\",\"tomConf\":\"%s\","
    "\"tomWh\":%.0f,\"tomPct\":%d,"
    "\"pvGoodMin\":%d,\"pvVerdict\":\"%s\","
    "\"socStable\":%d,\"socTrend\":\"%s\",\"pvFilt\":%.1f,"
    "\"loadFilt\":%.1f,\"srcPhase\":\"%s\",\"srcDwellS\":%lu,"
    "\"cutoff\":%s,\"buzz\":%u,\"emerg\":%s,"
    "\"bmsLink\":%s,\"ble\":\"%s\",\"reconn\":%lu,"
    "\"rssi\":%d,\"buffered\":%lu,\"heap\":%lu,\"up\":%lu%s%s}",
    (long)t, ntpSynced ? "true" : "false",
    b.packV, b.packI, b.packW, b.soc, b.remainAh,
    b.cell[0], b.cell[1], b.cell[2], b.cell[3],
    b.t1, b.t2, b.mosT, b.balI, b.balancing ? "true" : "false",
    b.chgMos ? "true" : "false", b.disMos ? "true" : "false",
    (unsigned long)b.errBits, b.soh, (unsigned long)b.cycles,
    todayChgWh, todayDisWh, todayPeakW, lifeChgWh, lifeDisWh,
    pvW, loadW, srcActual == SRC_UTILITY ? loadW : 0.0f, harvestWhToday(),
    srcName(srcActual),
    srcActual == SRC_UTILITY ? "true" : "false",
    srcActual == SRC_SOLAR   ? "true" : "false",
    srcReason,
    manualSrc != SRC_NONE ? "true" : "false",
    travelMode ? "true" : "false", lightOn ? "true" : "false",
    (unsigned long)(utilitySecToday / 60),
    wxEffectiveClass() == WX_HEAVY ? "true" : "false",   /* legacy key */
    SOC_CEB_ON,                                       /* legacy key */
    cebOn ? "true" : "false", SOC_CEB_ON, SOC_CEB_OFF,
    cebRelMin / 60, cebRelMin % 60,
    srcActual == SRC_UTILITY ? "CEB" : "Pack",
    wxName(wxEffectiveClass()), wxTrusted() ? "true" : "false",
    wxIconKey(wxIconNow()), wxIconName(wxIconNow()),
    wxDecisionSrc(), pvExpectedScore(), pvHistDays(),
    wxCondKey(wxCondNow()), wxCondName(wxCondNow()),
    wxName(wxForecastClass()), wxAgeDays(), fcConfidence(), pvConfidence(),
    wxAgreement(),
    wxRelevantCloud(), wxRelevantRain(),
    predToday().baseWh, predToday().predWh,
    resetReasonName(bootReasonEx), sysFault ? "true" : "false",
    (unsigned long)relayOps,
    panicTask, (unsigned long)panicPc,
    (unsigned long)ESP.getMaxAllocHeap(),
    hBle ? uxTaskGetStackHighWaterMark(hBle) : 0,
    hNet ? uxTaskGetStackHighWaterMark(hNet) : 0,
    (unsigned)uxTaskGetStackHighWaterMark(nullptr),
    packVFilt, packVOk ? "true" : "false", PACK_V_CEB_ON, PACK_V_CEB_OFF,
    solarDayName(), solarDayRatio(), cebSolarHold ? "true" : "false",
    cebHoldDeadlineMin() / 60, cebHoldDeadlineMin() % 60,
    nightAlarm ? "true" : "false", NIGHT_SOC_WARN,
    srcRestored ? "true" : "false", xferBurst ? "true" : "false",
    (unsigned long)ESP.getMinFreeHeap(), resets,
    lightModeName(), (unsigned long)(lightSecToday / 60),
    loadCut ? "true" : "false",
    travelMode ? "true" : "false", (unsigned long)(travelSecToday / 60), LOAD_CUT_SOC,
    travelLightsOnMinute() / 60, travelLightsOnMinute() % 60,
    travelLightsOffMinute() / 60, travelLightsOffMinute() % 60,
    wxCondKey((WxCond)predTomorrow().cond), predCondWord((WxCond)predTomorrow().cond),
    predConfWord(predTomorrow()),
    predTomorrow().predWh, predTomorrow().pct,
    pvGoodMin, pvVerdictName(),
    socStableVal, socTrendName(), pvFilt, loadFilt,
    srcPhase == SRCP_WAIT ? "starting" : "running",
    (unsigned long)((srcEverSet && millis() - srcSince < SOURCE_MIN_DWELL_MS)
                    ? (SOURCE_MIN_DWELL_MS - (millis() - srcSince)) / 1000UL : 0UL),
    loadCut ? "true" : "false", (unsigned)buzzMode, emergAlarm ? "true" : "false",
    bmsFresh() ? "true" : "false",
    bleStateName(bleState), (unsigned long)bleReconnects,
    netRssi(), (unsigned long)queueQueued(),
    (unsigned long)ESP.getFreeHeap(), (unsigned long)(millis() / 1000),
    extra[0] ? "," : "", extra);
}

static int buildSampleJson(char* out, size_t cap, time_t t, const BmsData& b) {
  return snprintf(out, cap,
    "{\"t\":%ld,\"v\":%.2f,\"i\":%.2f,\"p\":%.1f,\"soc\":%u,"
    "\"pv\":%.1f,\"src\":%u,\"approx\":%s}",
    (long)t, b.packV, b.packI, b.packW, b.soc,
    pvW, (unsigned)srcActual, ntpSynced ? "false" : "true");
}

// ============================================================
//  SECTION 8 - FIREBASE OVER A PERSISTENT TLS SESSION
//
//  A fresh handshake costs ~1.5 s and ~40 kB, which is why v3
//  could not push faster than every 15 s. One session is opened
//  and reused. The client stays allocated across socket failures
//  and is released on station loss.
//
//  Only netTask may call these.
// ============================================================
static std::atomic<WifiLinkState> wifiLinkState{WifiLinkState::Starting};
static std::atomic<bool> wifiDefaultRoute{false};
static std::atomic<uint32_t> wifiStationRestarts{0};
static std::atomic<NetworkCheck> dnsCheck{NET_UNKNOWN};
static std::atomic<NetworkCheck> internetCheck{NET_UNKNOWN};
static std::atomic<NetworkCheck> firebaseCheck{NET_UNKNOWN};
static constexpr uint32_t NETWORK_DIAG_INTERVAL_MS = 60000UL;

// The /api/live snapshot: built once a second by loopTask (the owner of
// almost every value in it), copied by the API handler and pushLive().
#ifndef LIVE_JSON_CAP
#define LIVE_JSON_CAP 4096
#endif
static SemaphoreHandle_t liveLock = nullptr;
static char liveBuf[LIVE_JSON_CAP];
static int  liveLen = 0;

// ---- Patch 7: network supervision state -------------------------------
//
// netTask owns the NetSupervisor and the Wi-Fi driver. Everything other
// tasks need is published here: a small struct under a spinlock, and a
// few atomics. Nothing outside netTask calls a WiFi.* or esp_wifi_* that
// changes state.


// Reboot requests, raised by netTask, decided by loopTask through the
// safe gate (RebootGate.h). One flag per requester, plain load/store only:
// atomic fetch_or / fetch_and are library calls that sit in IRAM on the
// ESP32, and the first Patch 7 link overflowed IRAM because of them.
static std::atomic<bool> rebootReqNet{false};
static std::atomic<bool> rebootReqHeap{false};
static char rebootBlock[40] = "";         // last gate verdict, loopTask writes
static uint32_t autoRebootCount = 0;      // lifetime, NVS "arc"

static NetStatus netStat;
static portMUX_TYPE netStatMux = portMUX_INITIALIZER_UNLOCKED;

static NetStatus netStatGet() {
  NetStatus s;
  portENTER_CRITICAL(&netStatMux);
  s = netStat;
  portEXIT_CRITICAL(&netStatMux);
  return s;
}

static const char* triName(uint8_t t) {
  return t == (uint8_t)sp::Tri::Up ? "up" : t == (uint8_t)sp::Tri::Down ? "down" : "unknown";
}

// IEEE 802.11 / ESP-IDF disconnect reasons by name (wifi_err_reason_t).
static const char* wifiReasonName(int r) {
  switch (r) {
    case -1:  return "none";
    case 1:   return "UNSPECIFIED";
    case 2:   return "AUTH_EXPIRE";
    case 3:   return "AUTH_LEAVE";
    case 4:   return "ASSOC_EXPIRE";
    case 5:   return "ASSOC_TOOMANY";
    case 6:   return "NOT_AUTHED";
    case 7:   return "NOT_ASSOCED";
    case 8:   return "ASSOC_LEAVE";
    case 9:   return "ASSOC_NOT_AUTHED";
    case 10:  return "DISASSOC_PWRCAP_BAD";
    case 11:  return "DISASSOC_SUPCHAN_BAD";
    case 13:  return "IE_INVALID";
    case 14:  return "MIC_FAILURE";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT";
    case 16:  return "GROUP_KEY_UPDATE_TIMEOUT";
    case 17:  return "IE_IN_4WAY_DIFFERS";
    case 18:  return "GROUP_CIPHER_INVALID";
    case 19:  return "PAIRWISE_CIPHER_INVALID";
    case 20:  return "AKMP_INVALID";
    case 23:  return "802_1X_AUTH_FAILED";
    case 24:  return "CIPHER_SUITE_REJECTED";
    case 34:  return "MISSING_ACKS";
    case 200: return "BEACON_TIMEOUT";
    case 201: return "NO_AP_FOUND";
    case 202: return "AUTH_FAIL";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT";
    case 205: return "CONNECTION_FAIL";
    case 206: return "AP_TSF_RESET";
    case 207: return "ROAMING";
    case 208: return "ASSOC_COMEBACK_TIME_TOO_LONG";
    case 209: return "SA_QUERY_TIMEOUT";
    case 210: return "NO_AP_FOUND_W_COMPATIBLE_SECURITY";
    case 211: return "NO_AP_FOUND_IN_AUTHMODE_THRESHOLD";
    case 212: return "NO_AP_FOUND_IN_RSSI_THRESHOLD";
    default:  return "OTHER";
  }
}

// ---- net + queue event ring (/api/netlog) ------------------------------
enum NetEvt : uint8_t {
  EV_BOOT = 1, EV_DISCONNECT, EV_LINK_UP, EV_GW_FAIL, EV_ZOMBIE, EV_QUICK_RETRY,
  EV_SOFT_RECONNECT, EV_STATION_RESTART, EV_REBOOT_REQUEST, EV_REBOOT_DEFER,
  EV_REBOOT_GO, EV_LAN_PROVEN, EV_UPSTREAM, EV_COEX, EV_HEAP_LOW,
  EV_QUEUE_JAM, EV_QUEUE_POISON, EV_QUEUE_DOWNSAMPLE, EV_QUEUE_DROP,
  EV_QUEUE_IO, EV_ACK_STALE, EV_FAULT_INJECT, EV_CLOUD_MODE
};
static const char* netEvtName(uint8_t e) {
  switch (e) {
    case EV_BOOT:             return "boot";
    case EV_DISCONNECT:       return "disconnect";
    case EV_LINK_UP:          return "link-up";
    case EV_GW_FAIL:          return "gateway-probe-failed";
    case EV_ZOMBIE:           return "zombie";
    case EV_QUICK_RETRY:      return "quick-retry";
    case EV_SOFT_RECONNECT:   return "step1-soft-reconnect";
    case EV_STATION_RESTART:  return "step2-station-restart";
    case EV_REBOOT_REQUEST:   return "step3-reboot-request";
    case EV_REBOOT_DEFER:     return "reboot-deferred";
    case EV_REBOOT_GO:        return "reboot";
    case EV_LAN_PROVEN:       return "lan-proven";
    case EV_UPSTREAM:         return "upstream";
    case EV_COEX:             return "coex";
    case EV_HEAP_LOW:         return "heap-low";
    case EV_QUEUE_JAM:        return "queue-jam";
    case EV_QUEUE_POISON:     return "queue-poison";
    case EV_QUEUE_DOWNSAMPLE: return "queue-downsample";
    case EV_QUEUE_DROP:       return "queue-drop";
    case EV_QUEUE_IO:         return "queue-io-error";
    case EV_ACK_STALE:        return "ack-stale";
    case EV_FAULT_INJECT:     return "fault-inject";
    case EV_CLOUD_MODE:       return "cloud-mode";
    default:                  return "?";
  }
}
// Each entry carries the context it happened in (Part H.1): rssi, ladder
// step, heap, largest block and queue depth. Heap and block are stored in
// 16-byte units to keep an entry at 24 B (32 entries = 768 B).
struct NetLogRec {
  uint32_t ep; uint32_t upS; int32_t b; int16_t a;
  uint16_t heap16, block16, queued;
  int8_t rssi; uint8_t step; uint8_t ev; uint8_t pad;
};
#define NETLOG_N 32
static NetLogRec netLog[NETLOG_N];
static uint8_t   netLogHead = 0, netLogCount = 0;
static portMUX_TYPE netLogMux = portMUX_INITIALIZER_UNLOCKED;

static QueueStat queueStatGet();            // defined in section 9

static void netLogPush(uint8_t ev, int16_t a, int32_t b) {
  NetLogRec r;
  r.ep = timeReady() ? (uint32_t)nowEpoch() : 0;
  r.upS = millis() / 1000UL;
  r.ev = ev; r.pad = 0; r.a = a; r.b = b;
  const NetStatus ns = netStatGet();
  const uint32_t q = queueStatGet().queued;
  r.rssi = (int8_t)ns.rssi; r.step = ns.ladder;
  r.heap16 = (uint16_t)(ESP.getFreeHeap() >> 4);
  r.block16 = (uint16_t)(ESP.getMaxAllocHeap() >> 4);
  r.queued = q > 65535u ? 65535u : (uint16_t)q;
  portENTER_CRITICAL(&netLogMux);
  netLog[netLogHead] = r;
  netLogHead = (netLogHead + 1) % NETLOG_N;
  if (netLogCount < NETLOG_N) netLogCount++;
  portEXIT_CRITICAL(&netLogMux);
}

static bool validIpv4(const IPAddress& ip) {
  return ip[0] != 0 && ip[0] != 127 && ip[0] < 224;
}

static bool wifiLanReady() {
  return WiFi.STA.connected() && WiFi.STA.hasIP() && validIpv4(WiFi.localIP());
}

static bool wifiHasRoute() {
  return wifiLanReady() && validIpv4(WiFi.gatewayIP());
}

static const char* wifiLinkName(WifiLinkState state) {
  switch (state) {
    case WifiLinkState::Up:           return "up";
    case WifiLinkState::Verifying:    return "verifying";   // address, gateway not yet proven
    case WifiLinkState::Zombie:       return "zombie";      // address, gateway silent
    case WifiLinkState::Dhcp:         return "dhcp";
    case WifiLinkState::Reconnecting: return "reconnecting";
    default:                          return "starting";
  }
}

static const char* networkCheckName(NetworkCheck check) {
  switch (check) {
    case NET_UP: return "up";
    case NET_DOWN: return "down";
    default: return "unknown";
  }
}

static uint32_t firebaseRetrySince = 0;
static bool firebaseRetryPending = false;
static constexpr uint32_t FIREBASE_TRANSPORT_RETRY_MS = 15000UL;

static void reportFirebaseResult(bool ok, const char* detail, int code) {
  static uint32_t lastReport = 0;
  static NetworkCheck lastReported = NET_UNKNOWN;
  uint32_t now = millis();
  NetworkCheck check = ok ? NET_UP : NET_DOWN;
  firebaseCheck = check;
  bool changed = lastReported != check;
  uint32_t interval = changed ? LIVE_PUSH_MS : NETWORK_DIAG_INTERVAL_MS;
  if (lastReported == NET_UNKNOWN || ((changed || !ok) && now - lastReport >= interval)) {
    lastReported = check;
    lastReport = now;
    if (code) Serial.printf("[fb] %s | %s=%d\n", ok ? "UP" : "DOWN", detail, code);
    else Serial.printf("[fb] %s | %s\n", ok ? "UP" : "DOWN", detail);
  }
}

// HTTPClient's destructor stops its socket even after end() kept it open.
static HTTPClient* firebaseHttp = nullptr;
static WiFiClientSecure* tls = nullptr;

// Drains a reply. With a buffer it also keeps the first cap-1 bytes
// (Patch 8: GET /commands/house reads its small body this way, on the
// same TLS session -- no second client, no String).
class FirebaseResponseSink : public Stream {
public:
  char*  buf = nullptr;
  size_t cap = 0, len = 0;
  bool   overflow = false;
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t* d, size_t n) override {
    if (buf && cap) {
      size_t take = n;
      if (len + take > cap - 1) { take = cap - 1 - len; overflow = true; }
      memcpy(buf + len, d, take);
      len += take;
      buf[len] = 0;
    }
    return n;
  }
};
// millis() of the last successful Firebase request (netTask writes).
// Feeds the supervisor's L5 evidence and the queue jam detector.
static std::atomic<uint32_t> cloudLastOkMs{0};
static uint32_t fbOkCount = 0, fbFailCount = 0;    // netTask only
static uint32_t tlsLastUse = 0;
static uint32_t tlsConnectHeap = 0;  // free heap before the current TLS handshake

static void tlsDrop(const char* why) {
  if (!tls) return;
  Serial.printf("[fb] TLS session dropped: %s\n", why);
  delete firebaseHttp;                // it can still refer to the TLS client
  firebaseHttp = nullptr;
  delete tls;
  tls = nullptr;
  tlsConnectHeap = 0;
}

static bool tlsEnsure() {
  if (tls && tls->connected()) {
    if (firebaseHttp && millis() - tlsLastUse <= TLS_IDLE_MAX_MS) return true;
    tls->stop();                        // reuse the client object for the next socket
  }
  uint32_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < HEAP_TLS_FLOOR) return false;
  tlsConnectHeap = freeHeap;
  if (!tls) {
    tls = new WiFiClientSecure();
    if (!tls) return false;
    tls->setInsecure();                 // see README known limits
    tls->setTimeout(8);
    tls->setHandshakeTimeout(8);
  }
  if (!firebaseHttp) firebaseHttp = new HTTPClient();
  return firebaseHttp != nullptr;
}

static bool firebaseTransportFailed(const char* detail, int code) {
  if (tls && tls->connected()) tls->stop();
  tlsConnectHeap = 0;
  firebaseRetrySince = millis();
  firebaseRetryPending = true;
  reportFirebaseResult(false, detail, code);
  return false;
}

// Patch 7: path is a plain C string and the URL is built with snprintf,
// so a push every LIVE_PUSH_MS no longer concatenates Strings. codeOut
// (may be nullptr) receives the HTTP status, so the uploader can tell a
// rejected record (400) from a transport failure.
static bool fbRequestEx(const char* method, const char* path, const char* body, int* codeOut,
                        char* respOut, size_t respCap) {
  if (codeOut) *codeOut = 0;
  if (respOut && respCap) respOut[0] = 0;
  if (!wifiHasRoute()) return false;
  if (firebaseRetryPending) {
    if (millis() - firebaseRetrySince < FIREBASE_TRANSPORT_RETRY_MS) return false;
    firebaseRetryPending = false;
  }
  if (!tlsEnsure()) return firebaseTransportFailed("TLS client unavailable", 0);

  // The path MUST start with '/'. An empty path used to yield
  //   https://<host>.json
  // which is a different HOSTNAME, not the database root -- DNS fails,
  // sendRequest returns <= 0, and the caller sees a permanent failure.
  // That is what silently broke every backlog upload: the root
  // multi-path PATCH is the one call that passes a root path.
  static char url[256];
  const char* sep = (path && path[0] == '/') ? "" : "/";
  int ul = snprintf(url, sizeof(url), "https://%s%s%s.json%s%s", FIREBASE_HOST, sep, path ? path : "",
                    FIREBASE_AUTH[0] ? "?auth=" : "", FIREBASE_AUTH);
  if (ul <= 0 || ul >= (int)sizeof(url)) return firebaseTransportFailed("URL too long", 0);

  HTTPClient& http = *firebaseHttp;
  http.setReuse(true);                // keep the socket for the next push
  http.setConnectTimeout(6000);
  http.setTimeout(8000);
  if (!http.begin(*tls, url)) return firebaseTransportFailed("HTTP client setup failed", 0);
  int code;
  if (body) {
    http.addHeader("Content-Type", "application/json");
    // The byte overload sends directly from the caller's buffer.
    // The String overload takes its payload by value and duplicates it on the heap.
    auto* payload = reinterpret_cast<uint8_t*>(const_cast<char*>(body));
    code = http.sendRequest(method, payload, strlen(body));
  } else {
    code = http.sendRequest(method);            // GET: no body
  }
  // Consume the response before reusing the connection. The HTTP status
  // already acknowledges a write even if the reply body cannot be drained.
  bool truncated = false;
  if (code > 0 && http.getSize() != 0) {
    FirebaseResponseSink sink;
    if (respOut && respCap) { sink.buf = respOut; sink.cap = respCap; }
    if (http.writeToStream(&sink) < 0) http.setReuse(false);
    truncated = sink.overflow;
  }
  http.end();

  if (codeOut) *codeOut = code;
  if (code <= 0) { fbFailCount++; return firebaseTransportFailed("transport code", code); }
  tlsLastUse = millis();
  bool ok = code >= 200 && code < 300;
  if (ok) { fbOkCount++; cloudLastOkMs.store(millis() | 1); } else fbFailCount++;
  reportFirebaseResult(ok, "HTTP", code);
  if (truncated && respOut) respOut[0] = 0;      // never parse half a reply
  return ok;
}

// Patch 8: read a small node (the remote light command) over the same
// session. resp receives the JSON text, "null" when the node is empty.
static bool fbGet(const char* path, char* resp, size_t cap) {
  return fbRequestEx("GET", path, nullptr, nullptr, resp, cap) && resp[0];
}

static bool fbRequest(const char* method, const char* path, const char* body, int* codeOut) {
  return fbRequestEx(method, path, body, codeOut, nullptr, 0);
}

// Copies loopTask's once-a-second snapshot (liveBuf) and PUTs it. The
// buffer is allocated on first use.
static void pushLive() {
  static bool lastLiveOk = false;
  // Patch 8: sent straight from liveBuf with liveLock held, instead of a
  // 4 kB heap copy. loopTask only ever TRIES the lock (timeout 0), so it
  // skips one snapshot rebuild while a push is in flight; it never waits.
  if (!liveLock || xSemaphoreTake(liveLock, pdMS_TO_TICKS(50)) != pdTRUE) return;
  if (liveLen <= 0) { xSemaphoreGive(liveLock); return; }
  bool ok = fbRequest("PUT", "/live", liveBuf, nullptr);
  xSemaphoreGive(liveLock);
  if (ok && !lastLiveOk) Serial.println("[fb] live snapshot uploaded");
  lastLiveOk = ok;
}

// Write one day's totals under an EXPLICIT date. Never derives the
// date from the current clock -- that was defect 3, root cause A.
static bool pushDailyFor(int32_t stamp, float chg, float dis, float harvest,
                         float peak, uint8_t minSoc, uint32_t utilMin, bool closed) {
  if (!stamp) return false;
  char date[12]; stampToString(stamp, date);
  char body[280];
  snprintf(body, sizeof(body),
    "{\"chgWh\":%.1f,\"disWh\":%.1f,\"harvestWh\":%.1f,\"peakW\":%.1f,"
    "\"minSoc\":%u,\"utilMin\":%lu,\"closed\":%s}",
    chg, dis, harvest, peak, minSoc, (unsigned long)utilMin,
    closed ? "true" : "false");
  char path[24]; snprintf(path, sizeof(path), "/daily/%s", date);
  return fbRequest("PATCH", path, body, nullptr);
}

// today's running totals, refreshed while the day is still open
static void pushDailyToday() {
  if (!dayStamp) return;
  pushDailyFor(dayStamp, todayChgWh, todayDisWh, harvestWhToday(),
               todayPeakW, todayMinSoc, utilitySecToday / 60, false);
}

// ============================================================
//  SECTION 9 - FLASH LOG STORE
//
//  Patch 7. The offline queue is QueueStore.h: segment files under
//  /q, a head file, a journal, crash-safe downsampling instead of
//  blind drops, a sequence number on every record and a quarantine
//  file for poison lines. The single /queue.jsonl + /queue.pos left by
//  earlier firmware is adopted at boot and drained first, so nothing
//  already queued is lost by the upgrade.
//
//  ONE OWNER PER RESOURCE
//    fsLock     guards QueueStore and every multi-step file operation
//    loopTask   QueueStore::append() only, with a LOOP_FS_WAIT_MS
//               try-lock. A sample that cannot get the lock waits in
//               logPend* and is retried on the next pass (20 ms).
//    netTask    everything else: applying acks, maintenance (one 4 kB
//               chunk per step, lock released between steps), the
//               batch cache that /api/queue serves, daily/history prune
//    async_tcp  never touches QueueStore. It reads the batch cache
//               under qLock and hands acknowledgements to netTask.
// ============================================================
#define FS_BASE "/littlefs"

// POSIX file calls on the LittleFS mount. File descriptors rather than
// FILE* so no stdio buffer is allocated per call.
class PosixQueueFs : public sp::QueueFs {
public:
  long size(const char* p) override {
    char f[80]; full(p, f, sizeof(f));
    struct stat st;
    return ::stat(f, &st) == 0 ? (long)st.st_size : -1;
  }
  long read(const char* p, long off, char* buf, long n) override {
    char f[80]; full(p, f, sizeof(f));
    int fd = ::open(f, O_RDONLY);
    if (fd < 0) return -1;
    long r = -1;
    if (::lseek(fd, off, SEEK_SET) == off) {
      long got = 0;
      while (got < n) {
        ssize_t k = ::read(fd, buf + got, n - got);
        if (k <= 0) break;
        got += k;
      }
      r = got;
    }
    ::close(fd);
    return r;
  }
  bool append(const char* p, const char* d, long n) override {
    char f[80]; full(p, f, sizeof(f));
    int fd = ::open(f, O_WRONLY | O_CREAT | O_APPEND, 0666);
    if (fd < 0) return false;
    bool ok = writeAll(fd, d, n);
    return (::close(fd) == 0) && ok;
  }
  // Replace through a temporary and an atomic rename, so a reset in the
  // middle leaves the old content or the new, never a torn file.
  bool writeFile(const char* p, const char* d, long n) override {
    char f[80]; full(p, f, sizeof(f));
    if (n == 0) {
      int fd = ::open(f, O_WRONLY | O_CREAT | O_TRUNC, 0666);
      return fd >= 0 && ::close(fd) == 0;
    }
    char t[84]; snprintf(t, sizeof(t), "%s~", f);
    int fd = ::open(t, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) return false;
    bool ok = writeAll(fd, d, n);
    ok = (::close(fd) == 0) && ok;
    if (!ok) { ::unlink(t); return false; }
    return ::rename(t, f) == 0;
  }
  bool rename(const char* a, const char* b) override {
    char fa[80], fb[80]; full(a, fa, sizeof(fa)); full(b, fb, sizeof(fb));
    return ::rename(fa, fb) == 0;
  }
  bool remove(const char* p) override {
    char f[80]; full(p, f, sizeof(f));
    if (::unlink(f) == 0) return true;
    return errno == ENOENT;
  }
  bool truncate(const char* p, long len) override {
    char f[80]; full(p, f, sizeof(f));
    return ::truncate(f, (off_t)len) == 0;
  }
  bool mkdir(const char* p) override {
    char f[80]; full(p, f, sizeof(f));
    struct stat st;
    if (::stat(f, &st) == 0) return S_ISDIR(st.st_mode);
    return ::mkdir(f, 0777) == 0;
  }
  int list(const char* dir, ListFn fn, void* ctx) override {
    char f[80]; full(dir, f, sizeof(f));
    DIR* d = ::opendir(f);
    if (!d) return -1;
    int n = 0;
    struct dirent* e;
    while ((e = ::readdir(d)) != nullptr) {
      if (e->d_name[0] == '.') continue;
      char p[112]; snprintf(p, sizeof(p), "%s/%s", f, e->d_name);
      struct stat st;
      fn(ctx, e->d_name, ::stat(p, &st) == 0 ? (long)st.st_size : 0);
      n++;
    }
    ::closedir(d);
    return n;
  }
  // LittleFS walks the whole tree to count used blocks, so the answer is
  // cached for a minute; it is only a safety floor, not the budget.
  long freeBytes() override {
    const uint32_t now = millis();
    if (!freeAt_ || now - freeAt_ > 60000UL) {
      freeAt_ = now | 1;
      size_t tot = LittleFS.totalBytes(), used = LittleFS.usedBytes();
      free_ = tot > used ? (long)(tot - used) : 0;
    }
    return free_;
  }
private:
  static void full(const char* p, char* out, size_t cap) { snprintf(out, cap, FS_BASE "%s", p); }
  static bool writeAll(int fd, const char* d, long n) {
    long put = 0;
    while (put < n) {
      ssize_t k = ::write(fd, d + put, n - put);
      if (k <= 0) return false;
      put += k;
    }
    return true;
  }
  uint32_t freeAt_ = 0;
  long free_ = -1;
};

static sp::QueueConfig queueConfig() {
  sp::QueueConfig c;
  c.dir       = "/q";
  c.legacy    = QUEUE_FILE;
  c.legacyPos = QUEUE_POS_FILE;
  c.bad       = QUEUE_BAD_FILE;
  c.segMax    = QUEUE_SEG_BYTES;
  c.budget    = QUEUE_BUDGET_BYTES;
  c.fsReserve = QUEUE_FS_RESERVE_BYTES;
  c.badMax    = QUEUE_BAD_MAX_BYTES;
  c.blockSize = 4096;
  c.keepEvery = QUEUE_KEEP_EVERY;
  return c;
}
static PosixQueueFs     qfs;
static sp::QueueStore   qstore(qfs, queueConfig());

// QueueStat (the published copy of the store's counters) is in SpTypes.h.
static QueueStat qStat;
static portMUX_TYPE qStatMux = portMUX_INITIALIZER_UNLOCKED;
static std::atomic<uint32_t> logDeferred{0};     // samples that had to wait for the lock
static std::atomic<uint32_t> logDeferDrops{0};   // samples replaced while still waiting
static std::atomic<uint32_t> qAppends{0};        // successful appends, so netTask can refresh its cache

static QueueStat queueStatGet() {
  QueueStat s;
  portENTER_CRITICAL(&qStatMux);
  s = qStat;
  portEXIT_CRITICAL(&qStatMux);
  return s;
}

// Caller holds fsLock.
static void queuePublish() {
  QueueStat s;
  s.queued      = qstore.queued();
  s.bad         = qstore.badCount();
  s.downsampled = qstore.downsampled();
  s.dropped     = qstore.dropped();
  s.migrated    = qstore.migrated();
  s.ioErrors    = qstore.ioErrors();
  s.acked       = qstore.acked();
  s.nextSeq     = qstore.nextSeq();
  s.headSeq     = qstore.headSeq();
  s.gen         = qstore.gen();
  s.usage       = (uint32_t)qstore.usage();
  s.segments    = (uint16_t)qstore.segments();
  s.legacy      = qstore.legacyPresent();
  s.busy        = qstore.busy();
  s.truncOk     = qstore.truncateSupported();
  portENTER_CRITICAL(&qStatMux);
  s.oldestT = qStat.oldestT;
  qStat = s;
  portEXIT_CRITICAL(&qStatMux);
}

static void queueSetOldest(int32_t t) {
  portENTER_CRITICAL(&qStatMux);
  qStat.oldestT = t;
  portEXIT_CRITICAL(&qStatMux);
}

// History CSV row. pv and src are passed in, captured at the moment the
// sample was taken, so a deferred write records the same values the
// queue line carries.
//
// Patch 8: off by default (LOCAL_HISTORY_CSV 0). Only the removed local
// web API ever read these files; Firebase /history (fed from the queue)
// is the history. Old /h files still age out through pruneHistory().
#ifndef LOCAL_HISTORY_CSV
#define LOCAL_HISTORY_CSV 0
#endif
#if LOCAL_HISTORY_CSV
static void appendHistoryCsv(time_t t, const BmsData& b, float pv, Source src) {
  char path[32];
  struct tm tmv; localtime_r(&t, &tmv);
  snprintf(path, sizeof(path), HISTORY_DIR "/%04d%02d%02d.csv",
           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
  bool isNew = !LittleFS.exists(path);
  File f = LittleFS.open(path, "a");
  if (!f) return;
  if (isNew) f.println("t,v,i,p,soc,pv,src");
  f.printf("%ld,%.2f,%.2f,%.1f,%u,%.1f,%u\n",
           (long)t, b.packV, b.packI, b.packW, b.soc, pv, (unsigned)src);
  f.close();
}
#endif

// netTask only, fsLock held.
static void pruneHistory() {
  if (!timeReady()) return;
  int32_t cutoff = dateStamp(nowEpoch() - (time_t)LOCAL_HISTORY_DAYS * 86400L);

  char doomed[8][32];
  int nDoomed = 0;

  File dir = LittleFS.open(HISTORY_DIR);
  if (!dir || !dir.isDirectory()) { if (dir) dir.close(); return; }
  File e = dir.openNextFile();
  while (e && nDoomed < 8) {
    const char* name = e.name();
    const char* slash = strrchr(name, '/');
    const char* base = slash ? slash + 1 : name;
    if (strlen(base) == 12 && strcmp(base + 8, ".csv") == 0) {
      int32_t stamp = atol(base);              // stops at the '.'
      if (stamp && stamp < cutoff) snprintf(doomed[nDoomed++], 32, HISTORY_DIR "/%s", base);
    }
    e.close();
    e = dir.openNextFile();
  }
  if (e) e.close();
  dir.close();

  for (int i = 0; i < nDoomed; i++) {
    LittleFS.remove(doomed[i]);
    Serial.printf("[hist] pruned %s\n", doomed[i]);
  }
}

// YYYY-MM-DD at the start of a daily.csv row -> YYYYMMDD, 0 if not a date.
static int32_t dailyRowStamp(const String& row) {
  if (row.length() < 10 || row[4] != '-' || row[7] != '-') return 0;
  for (int i : {0, 1, 2, 3, 5, 6, 8, 9}) if (row[i] < '0' || row[i] > '9') return 0;
  return row.substring(0, 4).toInt() * 10000 + row.substring(5, 7).toInt() * 100 + row.substring(8, 10).toInt();
}

// netTask only, fsLock held. Keeps the header plus the newest
// DAILY_LOG_DAYS rows; written to a temporary and renamed over.
//
// dropFrom (YYYYMMDD, 0 = off): rows dated on or after it are removed.
// Called with today's date once NTP has set the clock: a row for a
// day that has not ended yet can only be one closed early by the old
// UTC-before-Wi-Fi bug, and left in place it would block the real
// row at midnight (appendDailyRow never writes a date twice).
static void pruneDailyCsv(int32_t dropFrom) {
  int rows = 0, early = 0;
  File in = LittleFS.open(DAILY_FILE, "r");
  if (!in) return;
  while (in.available()) {
    String row = in.readStringUntil('\n');
    rows++;
    int32_t st = dailyRowStamp(row);
    if (dropFrom && st && st >= dropFrom) early++;
  }
  in.close();
  if (rows <= DAILY_LOG_DAYS + 1 && !early) return;
  in = LittleFS.open(DAILY_FILE, "r");
  File out = LittleFS.open("/daily.tmp", "w");
  bool ok = in && out;
  if (ok) {
    out.println(in.readStringUntil('\n'));            // header
    int skip = rows - 1 - DAILY_LOG_DAYS;
    for (int i = 0; i < skip; i++) in.readStringUntil('\n');
    while (in.available()) {
      String row = in.readStringUntil('\n');
      row.trim();
      int32_t st = dailyRowStamp(row);
      if (dropFrom && st && st >= dropFrom) {
        Serial.printf("[day] removed early-closed row %s from daily.csv\n", row.c_str());
        continue;
      }
      if (row.length()) out.println(row);
    }
  }
  if (in) in.close();
  if (out) out.close();
  // rename replaces atomically on LittleFS: no window without a daily.csv
  if (ok) LittleFS.rename("/daily.tmp", DAILY_FILE);
  else    LittleFS.remove("/daily.tmp");
}

static std::atomic<bool> fsPruneDue{true};       // set at rollover, done by netTask

// daily.csv is the SOURCE OF TRUTH for monthly and yearly totals.
// It is written first, before anything tries to reach the network,
// so a rollover during an outage still produces a correct record.
//
// Patch 7: loopTask waits at most LOOP_FS_WAIT_MS for the lock. When
// it is busy this returns false and rolloverCheck() tries again on the
// next pass, before it has changed anything. The prune that used to
// follow (a whole-file rewrite) now runs on netTask.
static bool appendDailyRow(int32_t stamp) {
  if (!fsOk || !stamp) return true;
  char date[12]; stampToString(stamp, date);

  if (!fsTryLock(LOOP_FS_WAIT_MS)) return false;
  // Idempotence: never write the same day twice, however many times
  // a rollover is retried after a reboot.
  bool already = false;
  File chk = LittleFS.open(DAILY_FILE, "r");
  if (chk) {
    while (chk.available()) {
      String row = chk.readStringUntil('\n');
      if (row.startsWith(date)) { already = true; break; }
    }
    chk.close();
  }

  if (!already) {
    bool isNew = !LittleFS.exists(DAILY_FILE);
    File f = LittleFS.open(DAILY_FILE, "a");
    if (f) {
      if (isNew) f.println("date,chgWh,disWh,harvestWh,peakW,minSoc,utilMin");
      f.printf("%s,%.1f,%.1f,%.1f,%.1f,%u,%lu\n",
               date, todayChgWh, todayDisWh, harvestWhToday(), todayPeakW,
               todayMinSoc, (unsigned long)(utilitySecToday / 60));
      f.close();
      Serial.printf("[day] %s written to daily.csv\n", date);
    }
  }
  FS_UNLOCK();
  fsPruneDue = true;
  return true;
}

// ---- the sample logger (loopTask) ---------------------------------
static char     logPendLine[200];
static int      logPendLen = 0;
static time_t   logPendT = 0;
static BmsData  logPendB;
static float    logPendPv = 0;
static Source   logPendSrc = SRC_NONE;
static bool     logPendCsvDone = false;
static bool     logPendCounted = false;
static uint8_t  logPendTries = 0;

// Try to write the pending sample. Called every loop pass while one is
// waiting; never waits more than LOOP_FS_WAIT_MS for the lock.
static void logFlush() {
  if (!logPendLen) return;
  if (!fsTryLock(LOOP_FS_WAIT_MS)) {
    if (!logPendCounted) { logPendCounted = true; logDeferred++; }
    return;
  }
  uint32_t q = 0;
  const bool ok = qstore.append(logPendLine, logPendLen, &q);
  if (ok) qAppends++;
#if LOCAL_HISTORY_CSV
  if (!logPendCsvDone) { appendHistoryCsv(logPendT, logPendB, logPendPv, logPendSrc); logPendCsvDone = true; }
#endif
  queuePublish();
  FS_UNLOCK();
  if (ok || ++logPendTries >= 5) {
    if (!ok) Serial.printf("[queue] sample t=%ld could not be stored (I/O errors %lu)\n",
                           (long)logPendT, (unsigned long)qstore.ioErrors());
    logPendLen = 0;
  }
}

static void logSample() {
  if (!fsOk) return;
  BmsData b = bmsGet();
  if (!b.lastFrameMs) return;
  if (logPendLen) {
    logDeferDrops++;
    Serial.println("[queue] previous sample still waiting for the flash lock - replaced");
  }
  logPendT   = nowEpoch();
  logPendB   = b;
  logPendPv  = pvW;
  logPendSrc = srcActual;
  int n = buildSampleJson(logPendLine, sizeof(logPendLine), logPendT, b);
  logPendLen = (n > 0 && n < (int)sizeof(logPendLine)) ? n : 0;
  logPendCsvDone = false;
  logPendCounted = false;
  logPendTries = 0;
  logFlush();
}

// ---- the batch cache served by /api/queue (netTask builds it) ------
//
// netTask peeks the next batch into qCache under qLock; the async
// handler copies it out under the same lock. An acknowledgement is
// validated against the cached batch and handed to netTask, which
// applies it to the store. The handler never touches flash.
#define QCACHE_CAP    3072
#define QCACHE_HDR    384               // reserved in front of the items
#define QCACHE_TAIL   448               // q array and trailer
static SemaphoreHandle_t qLock = nullptr;
static char            qCache[QCACHE_CAP];
static int             qCacheLen = 0;
static bool            qCacheValid = false;
static sp::QueueBatch  qCacheBatch;
static uint32_t        qCacheAppends = 0;     // appends seen when it was built
static std::atomic<bool> qAckPending{false};
static sp::QueueBatch  qAckBatch;             // owned by netTask once qAckPending is set
static uint16_t        qAckK = 0;
static uint8_t         qAckReason[sp::QB_MAX_LINES];
static uint16_t        qAckN = 0;
static std::atomic<uint32_t> qAcksAccepted{0}, qAcksStale{0};

static int32_t firstItemT(const char* items, int len) {
  long long t = 0;
  int n = 0;
  while (n < len && items[n] != '}') n++;
  if (n < len && sp::qtext::fieldLong(items, n + 1, "t", &t)) return (int32_t)t;
  return 0;
}
// ============================================================
//  SECTION 10 - DAY ROLLOVER
//
//  Runs on the control task only. The day being closed is always
//  named by dayStamp, never by the clock, so a rollover noticed
//  late (reboot, outage, NTP step) still lands on the right date.
// ============================================================
static bool rollRetry = false;          // appendDailyRow() found the flash lock busy

static void rolloverCheck() {
  if (!timeReady()) return;
  int32_t ds = dateStamp(nowEpoch());
  if (dayStamp == 0) { dayStamp = ds; return; }
  if (ds == dayStamp) return;

  // A date that goes BACKWARDS is a clock or time-zone step, never the
  // end of a day: closing here would write the open day early with
  // partial counters (Patch 7 daily-totals fix). Before NTP, wait.
  // Once NTP has set the clock it is the authority: the open day was
  // mislabelled, so relabel it and keep counting -- nothing is closed.
  if (ds < dayStamp) {
    static int32_t warned = 0;
    if (warned != dayStamp) {
      warned = dayStamp;
      Serial.printf("[day] clock date %ld is before the open day %ld - not closing\n",
                    (long)ds, (long)dayStamp);
    }
    if (!ntpSynced) return;
    dayStamp = ds;
    saveCounters();
    return;
  }

  static int32_t announced = 0;
  if (announced != dayStamp) {
    announced = dayStamp;
    Serial.printf("[day] rollover %ld -> %ld, harvest %.1f Wh\n",
                  (long)dayStamp, (long)ds, harvestWhToday());
  }

  // 1. durable record first. netTask picks it up from here whenever
  //    the network allows, so an outage cannot lose the day.
  //    Patch 7: if the flash lock is busy nothing below has run yet;
  //    loop() calls again on its next pass (rollRetry), well inside
  //    the 10 s granularity this check always had.
  if (!appendDailyRow(dayStamp)) { rollRetry = true; return; }
  rollRetry = false;

  // 2. score the finished day against the label that was issued for
  //    it, BEFORE the history store moves on. Display-only: this
  //    updates the outlook screen's bias table and nothing else.
  predLearn(dayStamp, harvestWhToday());

  // 3. today's measured PV evidence becomes part of tomorrow's
  //    expectation. This is the only writer of the history store,
  //    and it runs once per day boundary.
  pvHistPut(dayStamp, pvGoodMin, harvestWhToday());

  // 4. reset for the new day
  todayChgWh = todayDisWh = todayPeakW = todayPvWh = 0;
  todayMinSoc = 100;
  utilitySecToday = 0;
  lightSecToday = 0;
  travelSecToday = 0;
  pvGoodMin = 0;                   // today's PV evidence starts empty
  pvAccumMs = 0;
  // CEB is NOT reset here. It is a live electrical decision:
  // if the pack is still under SOC_CEB_ON at midnight the house
  // must stay on mains across the date boundary. decideSource()
  // releases it on its own terms once the pack recovers.
  dayStamp = ds;
  saveCounters();
}

// Push the oldest finished day that has not reached Firebase yet.
// Returns false when there is nothing left to send.
//
// This is what makes monthly and yearly totals survive an outage:
// daily.csv is written at rollover regardless of the network, and
// daySynced (in NVS) only advances on a confirmed 2xx, so every day
// eventually lands under its own correct date exactly once.
static bool syncOneDay() {
  if (!fsOk || !timeReady()) return false;

  int32_t bestStamp = 0;
  float chg = 0, dis = 0, har = 0, peak = 0;
  int   minSoc = 100;
  long  utilMin = 0;

  FS_LOCK();
  File f = LittleFS.open(DAILY_FILE, "r");
  if (f) {
    f.readStringUntil('\n');                       // header
    while (f.available()) {
      String row = f.readStringUntil('\n');
      row.trim();
      if (row.length() < 12) continue;
      int32_t stamp = row.substring(0, 4).toInt() * 10000 +
                      row.substring(5, 7).toInt() * 100 +
                      row.substring(8, 10).toInt();
      if (stamp <= daySynced) continue;            // already in the cloud
      if (bestStamp && stamp >= bestStamp) continue;
      int c[6], ci = 0;
      for (int i = 0; i < (int)row.length() && ci < 6; i++)
        if (row[i] == ',') c[ci++] = i;
      if (ci < 6) continue;
      bestStamp = stamp;                           // oldest unsynced wins
      chg  = row.substring(c[0] + 1, c[1]).toFloat();
      dis  = row.substring(c[1] + 1, c[2]).toFloat();
      har  = row.substring(c[2] + 1, c[3]).toFloat();
      peak = row.substring(c[3] + 1, c[4]).toFloat();
      minSoc  = row.substring(c[4] + 1, c[5]).toInt();
      utilMin = row.substring(c[5] + 1).toInt();
    }
    f.close();
  }
  FS_UNLOCK();

  if (!bestStamp) return false;
  // Patch 8: a row with no energy at all is an early close left by the
  // old UTC-before-Wi-Fi bug (a real day always draws something). Never
  // let it overwrite the cloud row, which may hold the repaired total.
  const bool emptyRow = chg < 1.0f && dis < 1.0f;
  if (emptyRow) {
    Serial.printf("[day] %ld: empty local row (old early close) - cloud row left as is\n", (long)bestStamp);
  } else if (!pushDailyFor(bestStamp, chg, dis, har, peak,
                           (uint8_t)minSoc, (uint32_t)utilMin, true)) {
    return false;
  }

  daySynced = bestStamp;
  prefs.putInt("dsyn", daySynced);
  if (!emptyRow) Serial.printf("[day] %ld synced to Firebase\n", (long)bestStamp);
  return true;
}

// A few per call, so a first boot against an existing daily.csv (or
// a long outage) backfills in minutes rather than hours, without
// ever monopolising netTask.
#define DAILY_SYNC_PER_PASS 4
static void syncPendingDaily() {
  for (int i = 0; i < DAILY_SYNC_PER_PASS; i++) {
    if (!syncOneDay()) return;
    esp_task_wdt_reset();
  }
}

// ============================================================
//  SECTION 11 - QUEUE SERVICE AND DIRECT UPLOAD  (netTask only)
//
//  Every call into QueueStore except append() is made from here,
//  with fsLock held and released again before the next step.
// ============================================================

// Rebuild the /api/queue answer from the store. Caller holds fsLock.
static void queueCacheBuild() {
  if (xSemaphoreTake(qLock, pdMS_TO_TICKS(200)) != pdTRUE) return;
  char* items = qCache + QCACHE_HDR;
  const int itemsCap = QCACHE_CAP - QCACHE_HDR - QCACHE_TAIL;
  int itemsLen = 0;
  sp::QueueBatch& b = qCacheBatch;
  if (!qstore.peek(b, QUEUE_BATCH, clockAdj, items, itemsCap, &itemsLen)) {
    qCacheValid = false;
    xSemaphoreGive(qLock);
    return;
  }
  queuePublish();
  const QueueStat s = queueStatGet();
  const int32_t oldest = b.items ? firstItemT(items, itemsLen) : 0;
  queueSetOldest(oldest);
  const time_t now = nowEpoch();
  const float days = (oldest > 0 && now > oldest && timeReady()) ? (float)(now - oldest) / 86400.0f : 0.0f;
  char hdr[QCACHE_HDR];
  int h = snprintf(hdr, sizeof(hdr),
    "{\"ok\":true,\"gen\":%lu,\"file\":%lu,\"legacy\":%s,\"from\":%lu,\"to\":%lu,"
    "\"first\":%lu,\"last\":%lu,\"lines\":%u,\"count\":%u,\"seqFrom\":%lu,\"seqTo\":%lu,"
    "\"queued\":%lu,\"bad\":%lu,\"days\":%.2f,\"clockAdj\":%ld,\"items\":[",
    (unsigned long)b.gen, (unsigned long)b.fileId, b.legacy ? "true" : "false",
    (unsigned long)b.from, (unsigned long)b.to, (unsigned long)b.from, (unsigned long)b.to,
    (unsigned)b.lines, (unsigned)b.items, (unsigned long)b.seqFrom, (unsigned long)b.seqTo,
    (unsigned long)s.queued, (unsigned long)s.bad, days, (long)clockAdj);
  if (h <= 0 || h >= (int)sizeof(hdr)) { qCacheValid = false; xSemaphoreGive(qLock); return; }
  memcpy(qCache, hdr, h);                       // never overlaps: h < QCACHE_HDR
  memmove(qCache + h, items, itemsLen);
  int n = h + itemsLen;
  n += snprintf(qCache + n, QCACHE_CAP - n, "],\"q\":[");
  bool first = true;
  for (int i = 0; i < b.lines && n < QCACHE_CAP; i++) {
    if (b.lineItem[i] < 0) continue;
    n += snprintf(qCache + n, QCACHE_CAP - n, "%s%lu", first ? "" : ",", (unsigned long)b.lineQ[i]);
    first = false;
  }
  if (n < QCACHE_CAP) n += snprintf(qCache + n, QCACHE_CAP - n, "]}");
  qCacheValid = n > 0 && n < QCACHE_CAP;
  qCacheLen = qCacheValid ? n : 0;
  qCacheAppends = qAppends.load();
  xSemaphoreGive(qLock);
}

// Caller holds fsLock.
static void queueApplyAck() {
  if (!qAckPending.load()) return;
  const uint32_t badBefore = qstore.badCount();
  const sp::QueueStore::Ack r =
      qstore.ack(qAckBatch, qAckK, qAckReason, qAckN, (int64_t)nowEpoch());
  if (r == sp::QueueStore::Ack::Busy) return;               // retried next pass
  if (r == sp::QueueStore::Ack::Ok) {
    const uint32_t bad = qstore.badCount() - badBefore;
    if (bad) {
      Serial.printf("[queue] POISON: %lu record(s) quarantined to " QUEUE_BAD_FILE
                    " (total %lu)\n", (unsigned long)bad, (unsigned long)qstore.badCount());
      netLogPush(EV_QUEUE_POISON, (int16_t)bad, (int32_t)qstore.badCount());
      prefs.putUInt("qbad", qstore.badCount());
    }
  } else {
    qAcksStale++;
    Serial.println("[queue] acknowledged batch went stale before it was applied - "
                   "it will be offered again (Firebase keys are idempotent)");
    netLogPush(EV_ACK_STALE, 0, (int32_t)qAckBatch.from);
  }
  qAckPending = false;
  queuePublish();
}

static uint32_t qMaintAt = 0;
static uint32_t qJamGen = 0, qJamSince = 0;
static bool     qJamLogged = false;

// One pass of queue work. Returns true when maintenance has more
// bounded steps to do, so netTask comes back in 20 ms instead of 100.
static bool queueService(uint32_t now) {
  if (!fsOk) return false;
  const bool ackWaiting = qAckPending.load();
  const QueueStat st = queueStatGet();
  const bool maintDue = st.busy || now - qMaintAt >= 1000UL;
  const bool rebuild = !qCacheValid ||
                       (qCacheBatch.lines < QUEUE_BATCH && qAppends.load() != qCacheAppends);
  if (!ackWaiting && !maintDue && !rebuild) return false;
  if (xSemaphoreTake(fsLock, pdMS_TO_TICKS(500)) != pdTRUE) return false;

  bool more = false, changed = false;
  if (ackWaiting) { queueApplyAck(); changed = true; }

  if (maintDue && !qAckPending.load()) {
    qMaintAt = now;
    const uint32_t g = qstore.gen(), ds = qstore.downsampled(), dr = qstore.dropped(),
                   mg = qstore.migrated(), io = qstore.ioErrors();
    more = qstore.maintain((int64_t)nowEpoch());
    if (qstore.downsampled() != ds) {
      Serial.printf("[queue] over budget: oldest segment thinned to 1 in %u (%lu samples merged away, %lu queued)\n",
                    (unsigned)QUEUE_KEEP_EVERY, (unsigned long)(qstore.downsampled() - ds),
                    (unsigned long)qstore.queued());
      netLogPush(EV_QUEUE_DOWNSAMPLE, (int16_t)(qstore.downsampled() - ds), (int32_t)qstore.queued());
    }
    if (qstore.dropped() != dr) {
      Serial.printf("[queue] FULL even at 1 in %u: oldest segment dropped, %lu samples lost\n",
                    (unsigned)QUEUE_KEEP_EVERY, (unsigned long)(qstore.dropped() - dr));
      netLogPush(EV_QUEUE_DROP, 0, (int32_t)(qstore.dropped() - dr));
    }
    if (qstore.migrated() != mg) Serial.printf("[queue] legacy /queue.jsonl: one chunk moved into /q (%lu so far)\n",
                                               (unsigned long)qstore.migrated());
    if (qstore.ioErrors() != io) {
      Serial.printf("[queue] flash I/O error (%lu total)\n", (unsigned long)qstore.ioErrors());
      netLogPush(EV_QUEUE_IO, 0, (int32_t)qstore.ioErrors());
    }
    if (qstore.gen() != g) changed = true;
    queuePublish();
  }

  if (changed || rebuild) queueCacheBuild();

  // A batch made only of lines the firmware itself cannot send (torn
  // or corrupt) is quarantined here, so no relay -- old or new -- can
  // ever be stuck behind it.
  if (qCacheValid && qCacheBatch.lines > 0 && qCacheBatch.items == 0 && !qAckPending.load()) {
    sp::QueueBatch b = qCacheBatch;
    const uint32_t badBefore = qstore.badCount();
    if (qstore.ack(b, b.lines, nullptr, 0, (int64_t)nowEpoch()) == sp::QueueStore::Ack::Ok) {
      const uint32_t bad = qstore.badCount() - badBefore;
      Serial.printf("[queue] POISON: skipped %u unreadable line(s), %lu quarantined to " QUEUE_BAD_FILE "\n",
                    (unsigned)b.lines, (unsigned long)bad);
      if (bad) { netLogPush(EV_QUEUE_POISON, (int16_t)bad, (int32_t)qstore.badCount()); prefs.putUInt("qbad", qstore.badCount()); }
      queueCacheBuild();
    }
  }
  FS_UNLOCK();

  // Jam detector: records waiting, Firebase reachable, and the head not
  // moving for QUEUE_JAM_MS. Detection and a log line only.
  const QueueStat s2 = queueStatGet();
  const uint32_t okMs = cloudLastOkMs.load();
  const uint32_t cloudAge = okMs ? now - okMs : 0xFFFFFFFFu;
  if (s2.queued == 0 || s2.gen != qJamGen || cloudAge > 120000UL) {
    qJamGen = s2.gen; qJamSince = now; qJamLogged = false;
  } else if (!qJamLogged && now - qJamSince >= QUEUE_JAM_MS) {
    qJamLogged = true;
    Serial.printf("[queue] JAM? %lu records waiting, Firebase reachable, head unchanged for %lu min\n",
                  (unsigned long)s2.queued, (unsigned long)((now - qJamSince) / 60000UL));
    netLogPush(EV_QUEUE_JAM, 0, (int32_t)s2.queued);
  }
  return more;
}

// Hand an accepted acknowledgement to netTask. Caller holds qLock and
// has checked that qCacheBatch is valid and no ack is pending.
static void queueAckSubmit(uint16_t k, const uint8_t* reasons, uint16_t nItems) {
  qAckBatch = qCacheBatch;
  qAckK = k;
  qAckN = nItems > sp::QB_MAX_LINES ? sp::QB_MAX_LINES : nItems;
  memset(qAckReason, 0, sizeof(qAckReason));
  if (reasons) memcpy(qAckReason, reasons, qAckN);
  qCacheValid = false;                 // GET answers 503 until netTask rebuilt it
  qAcksAccepted++;
  qAckPending = true;                  // last: publishes the fields above
}

// ---- direct upload: the device itself writes Firebase history ------
// Patch 8: the only uploader (no PC relay any more).
static char* directBody = nullptr;     // allocated on first use only
static bool  directSingle = false;     // after a 400: one record per request
#define DIRECT_BODY_CAP 3072      /* Patch 8: ~2.7 kB for a full 20-record batch; a fuller one is cut short and sent anyway */

static void uploadTask() {
  if (!fsOk || !timeReady() || qAckPending.load()) return;
  if (!directBody) { directBody = (char*)malloc(DIRECT_BODY_CAP); if (!directBody) return; }
  if (xSemaphoreTake(qLock, pdMS_TO_TICKS(100)) != pdTRUE) return;
  if (!qCacheValid || qCacheBatch.items == 0) { xSemaphoreGive(qLock); return; }
  const sp::QueueBatch b = qCacheBatch;
  const char* p = strstr(qCache, "\"items\":[");
  const char* end = strstr(qCache, "],\"q\":[");
  int n = 0, included = 0;
  if (p && end) {
    p += 9;
    n = snprintf(directBody, DIRECT_BODY_CAP, "{");
    while (p < end && *p == '{' && included < (directSingle ? 1 : (int)b.items)) {
      const char* close = (const char*)memchr(p, '}', end - p);
      if (!close) break;
      const int len = (int)(close - p) + 1;
      long long t = 0;
      if (!sp::qtext::fieldLong(p, len, "t", &t)) break;
      char date[12]; dateString((time_t)t, date);
      const int need = len + 40;
      if (n + need + 2 >= DIRECT_BODY_CAP) break;
      n += snprintf(directBody + n, DIRECT_BODY_CAP - n, "%s\"history/%s/%lld\":%.*s",
                    included ? "," : "", date, t, len, p);
      included++;
      p = close + 1;
      if (p < end && *p == ',') p++;
    }
    n += snprintf(directBody + n, DIRECT_BODY_CAP - n, "}");
  }
  xSemaphoreGive(qLock);
  if (!included) return;

  // lines to consume: up to and including the line of the last record sent
  uint16_t k = 0;
  for (uint16_t i = 0; i < b.lines; i++) if (b.lineItem[i] == included - 1) { k = i + 1; break; }
  if (!k) return;

  int code = 0;
  const bool ok = fbRequest("PATCH", "/", directBody, &code);
  uint8_t reasons[sp::QB_MAX_LINES] = {0};
  if (!ok) {
    if (code != 400) return;                           // transport or auth: retry later
    if (!directSingle) { directSingle = true; Serial.println("[queue] Firebase rejected a batch (400) - retrying one record at a time"); return; }
    reasons[0] = sp::QB_REJECTED;                      // this single record is the poison
  } else if (directSingle) {
    directSingle = false;
  }
  if (xSemaphoreTake(qLock, pdMS_TO_TICKS(100)) != pdTRUE) return;
  if (qCacheValid && !qAckPending.load() && qCacheBatch.gen == b.gen && qCacheBatch.from == b.from)
    queueAckSubmit(k, reasons, (uint16_t)included);
  xSemaphoreGive(qLock);
  if (ok) Serial.printf("[queue] uploaded %d record(s) directly\n", included);
}

// ============================================================
//  SECTION 11b - EXPECTED SOLAR  (measured PV only, no internet)
//
//  v7 deleted the Open-Meteo client entirely: the HTTP fetch, the
//  API host/coordinates, the WMO code mapping, the precipitation
//  and cloud thresholds, the 7-day NVS forecast cache and the
//  netTask hook that drove it. Nothing in this file opens a socket
//  to a weather service any more, and no weather failure can reach
//  the source state machine because there is no weather service.
//
//  What remains is the part that was working: the array itself.
//  integrateEnergy() already counted the minutes the array spends
//  above PV_GOOD_W (config.h 8f). That counter is now
//
//    - scored 0..100 against a full-strength day,
//    - kept for PV_HIST_DAYS finished days in NVS (8g),
//    - and combined with today's running count to give an
//      expectation that exists before the day has developed.
//
//  Everything the OLED and the dashboard label as SUNNY / PARTLY
//  CLOUDY / CLOUDY / LOW SOLAR comes from here. They are expected
//  solar conditions inferred from generation, not meteorological
//  observations, and the wording in the UI says so.
//
//  This module can produce no answer at all -- a fresh install has
//  no history -- and the source state machine still works, just
//  with WX_UNKNOWN, which selects the solar-first 08:30 deadline.
//  Measured SoC and measured charge current decide what matters.
// ============================================================

const char* wxName(WeatherClass w) {
  return w == WX_CLEAR ? "clear" : w == WX_HALF ? "half"
       : w == WX_HEAVY ? "heavy" : "unknown";
}

const char* wxIconName(WxIcon i) {
  switch (i) {
    case WI_SUNNY:  return "SUNNY";
    case WI_PARTLY: return "PARTLY CLOUDY";
    case WI_CLOUDY: return "CLOUDY";
    case WI_LOWSUN: return "LOW SOLAR";
    default:        return "UNKNOWN";
  }
}

// Short form for the 128 px OLED at text size 2 (10 chars max).
const char* wxIconShort(WxIcon i) {
  switch (i) {
    case WI_SUNNY:  return "SUNNY";
    case WI_PARTLY: return "PARTLY";
    case WI_CLOUDY: return "CLOUDY";
    case WI_LOWSUN: return "LOW SUN";
    default:        return "--";
  }
}

// Machine-readable key for the dashboard, so the web UI and the
// OLED render the SAME condition from the SAME firmware field.
const char* wxIconKey(WxIcon i) {
  switch (i) {
    case WI_SUNNY:  return "sunny";
    case WI_PARTLY: return "partly";
    case WI_CLOUDY: return "cloudy";
    case WI_LOWSUN: return "lowsolar";
    default:        return "unknown";
  }
}

// ---- the history store -----------------------------------------
// One blob in the Preferences namespace the energy counters already
// use. No new storage subsystem, no second database.
static void pvHistSave() {
  prefs.putBytes(PV_HIST_NVS_KEY, pvHist, sizeof(pvHist));
}

static void pvHistLoad() {
  size_t n = prefs.getBytesLength(PV_HIST_NVS_KEY);
  if (n == sizeof(pvHist)) {
    prefs.getBytes(PV_HIST_NVS_KEY, pvHist, sizeof(pvHist));
    int have = 0;
    for (int i = 0; i < PV_HIST_DAYS; i++) if (pvHist[i].stamp) have++;
    Serial.printf("K: PV history restored, %d day(s)\n", have);
    return;
  }
  memset(pvHist, 0, sizeof(pvHist));
  Serial.println("K: PV history empty, expectation stays UNKNOWN until it fills");
}

// Minutes above PV_GOOD_W -> 0..100 strength. See config.h 8f for
// the measured days this scale was fitted to.
static uint8_t pvScoreOf(int mins) {
  if (mins <= 0) return 0;
  long v = (long)mins * 100L / (long)PV_SCORE_FULL_MIN;
  return v > 100 ? 100 : (uint8_t)v;
}

// YYYYMMDD -> whole days, so ages can be compared across months.
static long stampToDays(int32_t st) {
  if (st <= 0) return 0;
  struct tm t;
  memset(&t, 0, sizeof(t));
  t.tm_year = (int)(st / 10000) - 1900;
  t.tm_mon  = (int)((st / 100) % 100) - 1;
  t.tm_mday = (int)(st % 100);
  t.tm_hour = 12;                       // midday: immune to DST edges
  time_t e = mktime(&t);
  return e <= 0 ? 0 : (long)(e / 86400L);
}

// Record a finished day. Called once, from rolloverCheck().
static void pvHistPut(int32_t stamp, int mins, float wh) {
  if (stamp <= 0) return;
  int same = -1, empty = -1, oldest = 0;
  for (int i = 0; i < PV_HIST_DAYS; i++) {
    if (pvHist[i].stamp == stamp) same = i;
    if (empty < 0 && pvHist[i].stamp == 0) empty = i;
    if (pvHist[i].stamp < pvHist[oldest].stamp) oldest = i;
  }
  int slot = same >= 0 ? same : (empty >= 0 ? empty : oldest);
  if (mins < 0)   mins = 0;
  if (mins > 255) mins = 255;
  if (wh < 0)      wh = 0;
  if (wh > 65535.0f) wh = 65535.0f;
  pvHist[slot].stamp = stamp;
  pvHist[slot].mins  = (uint8_t)mins;
  pvHist[slot].score = pvScoreOf(mins);
  pvHist[slot].wh    = (uint16_t)(wh + 0.5f);
  pvHistSave();
  Serial.printf("[pv] %ld logged: %d min above %.0f W -> score %u, %u Wh\n",
                (long)stamp, mins, PV_GOOD_W, (unsigned)pvHist[slot].score,
                (unsigned)pvHist[slot].wh);
}

// How many trustworthy days the store holds right now.
static int pvHistDays() {
  if (!timeReady()) return 0;
  long today = stampToDays(dateStamp(nowEpoch()));
  int n = 0;
  for (int i = 0; i < PV_HIST_DAYS; i++) {
    if (pvHist[i].stamp == 0) continue;
    long age = today - stampToDays(pvHist[i].stamp);
    if (age >= 1 && age <= PV_HIST_TRUST_DAYS) n++;
  }
  return n;
}

// Median daily harvest over the trusted history, in Wh. The MEDIAN
// rather than the mean because one washout or one exceptional day
// should not drag the baseline the whole outlook rests on.
//
// Returns false when the store holds nothing usable.
static bool pvHistMedianWh(float* out, int* daysOut) {
  if (!timeReady()) return false;
  long today = stampToDays(dateStamp(nowEpoch()));
  uint16_t v[PV_HIST_DAYS];
  int n = 0;
  for (int i = 0; i < PV_HIST_DAYS; i++) {
    if (pvHist[i].stamp == 0) continue;
    long age = today - stampToDays(pvHist[i].stamp);
    if (age < 1 || age > PV_HIST_TRUST_DAYS) continue;
    v[n++] = pvHist[i].wh;
  }
  if (daysOut) *daysOut = n;
  if (n < 1) return false;
  for (int i = 1; i < n; i++) {                 // insertion sort, n <= 14
    uint16_t k = v[i];
    int j = i - 1;
    while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; }
    v[j + 1] = k;
  }
  *out = (n & 1) ? (float)v[n / 2]
                 : (float)(v[n / 2 - 1] + v[n / 2]) / 2.0f;
  return *out > 0;
}

// ---- the prediction --------------------------------------------
//
// Baseline: yesterday weighted against the recent mean. Solar
// conditions are strongly autocorrelated day to day -- a monsoon
// spell is a spell, not a coin flip -- which is the entire basis
// for predicting anything without an external forecast, and it is
// why the weight on yesterday is only half rather than all.
//
// Returns false when the store is too thin to say anything. That
// is reported as UNKNOWN, not guessed at.
static bool pvBaseline(int* out) {
  if (!timeReady()) return false;
  int32_t today = dateStamp(nowEpoch());
  long    tD    = stampToDays(today);
  long sum = 0; int n = 0, yest = -1;
  for (int i = 0; i < PV_HIST_DAYS; i++) {
    if (pvHist[i].stamp == 0 || pvHist[i].stamp >= today) continue;
    long age = tD - stampToDays(pvHist[i].stamp);
    if (age < 1 || age > PV_HIST_TRUST_DAYS) continue;
    sum += pvHist[i].score;
    n++;
    if (age == 1) yest = pvHist[i].score;
  }
  if (n < PV_PRED_MIN_DAYS) return false;
  int mean = (int)(sum / n);
  *out = (yest >= 0)
       ? (PV_PRED_YEST_PCT * yest + (100 - PV_PRED_YEST_PCT) * mean) / 100
       : mean;
  return true;
}

// How far through the PV counting window we are, 0..100.
static int pvWindowPct() {
  struct tm t;
  if (!localNow(&t)) return 0;
  int nowMin = t.tm_hour * 60 + t.tm_min;
  int a = PV_WINDOW_START_HOUR * 60, b = PV_WINDOW_END_HOUR * 60;
  if (nowMin <= a) return 0;
  if (nowMin >= b) return 100;
  return (nowMin - a) * 100 / (b - a);
}

// Today's evidence so far, extrapolated to a whole window.
static int pvLiveScore() {
  int pct = pvWindowPct();
  if (pct <= 0) return 0;
  long full = (long)pvGoodMin * 100L / (long)pct;
  return (int)pvScoreOf((int)full);
}

// The expected-solar score the whole system reports, -1 = unknown.
// Pure baseline before the window opens, pure measurement once it
// has closed, a straight-line blend in between -- so there is no
// step change at any hour and no second calculation anywhere.
static int pvExpectedScore() {
  int  base = 0;
  bool haveBase = pvBaseline(&base);
  int  pct = pvWindowPct();
  if (pct <= 0) return haveBase ? base : -1;
  int live = pvLiveScore();
  if (!haveBase) return pct >= 50 ? live : -1;   // half a window is evidence
  return (live * pct + base * (100 - pct)) / 100;
}

// After 20:00 the overnight CEB period belongs to TOMORROW's solar
// day, so the morning handover must be judged on tomorrow. Today's
// finished measurement has not reached the history store yet, so it
// is folded in here with the same weight yesterday normally gets.
static int pvTomorrowScore() {
  int  base = 0;
  bool haveBase = pvBaseline(&base);
  int  today = (int)pvScoreOf(pvGoodMin);
  if (!haveBase) return pvWindowPct() >= 100 ? today : -1;
  return (PV_PRED_YEST_PCT * today + (100 - PV_PRED_YEST_PCT) * base) / 100;
}

static WxIcon pvIconFromScore(int sc) {
  if (sc < 0)                 return WI_UNKNOWN;
  if (sc >= PV_SCORE_SUNNY)   return WI_SUNNY;
  if (sc >= PV_SCORE_PARTLY)  return WI_PARTLY;
  if (sc >= PV_SCORE_CLOUDY)  return WI_CLOUDY;
  return WI_LOWSUN;
}

// The icon the OLED draws and the dashboard renders. One function,
// one source, so the two ends cannot disagree.
WxIcon wxIconNow() { return pvIconFromScore(pvExpectedScore()); }

// PREDICTED class from MEASURED history, for the CEB decision in
// progress. The mapping to WeatherClass is deliberately unchanged
// from v6 so the release deadlines keep their existing meaning:
// only LOW SOLAR earns the 18:15 evening handover, everything else
// hands back at 08:30.
//
// Named for its evidence, not its role: wxForecastClass() below is
// the ONLINE forecast, and the two must never be confused.
static WeatherClass pvPredictedClass() {
  struct tm t;
  int sc = (localNow(&t) && t.tm_hour >= 20) ? pvTomorrowScore() : pvExpectedScore();
  if (sc < 0)                return WX_UNKNOWN;
  if (sc >= PV_SCORE_PARTLY) return WX_CLEAR;
  if (sc >= PV_SCORE_CLOUDY) return WX_HALF;
  return WX_HEAVY;
}

// Is the PV prediction backed by enough measured days to be worth
// anything? Reported to the dashboard so the UI can say so.
static bool wxTrusted() { int x; return pvBaseline(&x); }


// ============================================================
//  SECTION 11c - ONLINE FORECAST  (the subordinate second opinion)
//
//  This module answers one question -- "what does a weather service
//  think the sky will do?" -- and it is never allowed to answer any
//  other. In particular it cannot reach a relay: wxEffectiveClass()
//  below is the only consumer, it only ever picks a release
//  DEADLINE, and today's measured generation outranks it.
//
//  Everything here is confined to netTask. No socket is opened from
//  the control loop, a BLE callback or a web handler, the Firebase
//  TLS session is never touched, and a total failure of the weather
//  service costs the system nothing but a stale cache entry that
//  then decays to zero influence on its own (config.h 8k).
//
//  See config.h 8d for why it is subordinate and 8k for the
//  arithmetic that keeps it there.
// ============================================================

const char* wxCondName(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return "SUNNY";
    case WC_PARTLY:    return "PARTLY CLOUDY";
    case WC_CLOUDY:    return "CLOUDY";
    case WC_FOG:       return "FOG";
    case WC_RAIN:      return "RAIN";
    case WC_HEAVYRAIN: return "HEAVY RAIN";
    case WC_STORM:     return "THUNDERSTORM";
    default:           return "UNKNOWN";
  }
}

// Short form for the 128 px OLED at text size 2 (10 chars max).
const char* wxCondShort(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return "SUNNY";
    case WC_PARTLY:    return "PARTLY";
    case WC_CLOUDY:    return "CLOUDY";
    case WC_FOG:       return "FOG";
    case WC_RAIN:      return "RAIN";
    case WC_HEAVYRAIN: return "HVY RAIN";
    case WC_STORM:     return "STORM";
    default:           return "--";
  }
}

const char* wxCondKey(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return "sunny";
    case WC_PARTLY:    return "partly";
    case WC_CLOUDY:    return "cloudy";
    case WC_FOG:       return "fog";
    case WC_RAIN:      return "rain";
    case WC_HEAVYRAIN: return "heavyrain";
    case WC_STORM:     return "storm";
    default:           return "unknown";
  }
}

// WMO code -> condition. Snow codes land on CLOUDY: they cannot
// occur here, and inventing a snow icon for a tropical valley would
// be decoration rather than information.
static WxCond wxCondFromCode(int code) {
  switch (code) {
    case 0: case 1:                       return WC_SUNNY;
    case 2:                               return WC_PARTLY;
    case 3:                               return WC_CLOUDY;
    case 45: case 48:                     return WC_FOG;
    case 51: case 53: case 55:
    case 56: case 57:
    case 61: case 63: case 66:
    case 80: case 81:                     return WC_RAIN;
    case 65: case 67: case 82:            return WC_HEAVYRAIN;
    case 95: case 96: case 99:            return WC_STORM;
    case 71: case 73: case 75: case 77:
    case 85: case 86:                     return WC_CLOUDY;
    default:                              return WC_UNKNOWN;
  }
}

// Nominal cloud cover for a condition, used only when the API omits
// cloud_cover_mean. Keeps the class rule below total rather than
// having it fall through a hole in the response.
static uint8_t wxCloudFromCond(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return 10;
    case WC_PARTLY:    return 45;
    case WC_CLOUDY:    return 90;
    case WC_FOG:       return 90;
    case WC_RAIN:      return 90;
    case WC_HEAVYRAIN: return 95;
    case WC_STORM:     return 95;
    default:           return 50;
  }
}

// ---- the cache -------------------------------------------------
static void wxSave() {
  prefs.putBytes(WEATHER_NVS_KEY, wxCache, sizeof(wxCache));
  prefs.putInt("wxf", wxFetchedStamp);
}

static void wxLoad() {
  size_t n = prefs.getBytesLength(WEATHER_NVS_KEY);
  if (n == sizeof(wxCache)) {
    prefs.getBytes(WEATHER_NVS_KEY, wxCache, sizeof(wxCache));
    wxFetchedStamp = prefs.getInt("wxf", 0);
    int have = 0;
    for (int i = 0; i < WEATHER_DAYS; i++) if (wxCache[i].stamp) have++;
    Serial.printf("K: forecast cache restored, %d day(s), fetched %ld\n",
                  have, (long)wxFetchedStamp);
    return;
  }
  memset(wxCache, 0, sizeof(wxCache));
  wxFetchedStamp = 0;
  Serial.println("K: forecast cache empty");
}

// Date-indexed lookup. A reboot or a missed refresh cannot shift
// the alignment and apply one day's forecast to another.
static const WxDay* wxFind(int32_t stamp) {
  if (stamp <= 0) return nullptr;
  for (int i = 0; i < WEATHER_DAYS; i++)
    if (wxCache[i].stamp == stamp) return &wxCache[i];
  return nullptr;
}

// Whole days since the cache was last successfully refreshed.
// -1 when it has never been filled. Age is measured from the FETCH,
// not from the day: a 7-day forecast pulled this morning knows
// about Friday at age 0.
int wxAgeDays() {
  if (!wxFetchedStamp || !timeReady()) return -1;
  long a = stampToDays(dateStamp(nowEpoch()));
  long b = stampToDays(wxFetchedStamp);
  if (!a || !b) return -1;
  long d = a - b;
  return d < 0 ? 0 : (int)d;
}

// The forecast record that applies to the solar day the CEB machine
// is currently reasoning about -- tomorrow once the overnight CEB
// period has begun, today otherwise. Mirrors pvTomorrowScore().
static const WxDay* wxRelevant() {
  if (!timeReady()) return nullptr;
  struct tm t;
  if (!localNow(&t)) return nullptr;
  time_t base = nowEpoch();
  if (t.tm_hour >= 20) base += 86400;
  return wxFind(dateStamp(base));
}

// ---- confidence (config.h 8k) ----------------------------------
//
// Linear decay to zero at WEATHER_TRUST_DAYS. Requirement 19 falls
// straight out of this: five days without WiFi and the forecast
// carries no weight at all, so real-time PV and the measured
// history are all that remain.
int fcConfidence() {
  const WxDay* d = wxRelevant();
  if (!d || d->cond == WC_UNKNOWN) return 0;
  int age = wxAgeDays();
  if (age < 0 || age >= WEATHER_TRUST_DAYS) return 0;
  return WX_CONF_FRESH * (WEATHER_TRUST_DAYS - age) / WEATHER_TRUST_DAYS;
}

// Grows with the evidence behind it: trusted history days, plus how
// much of today's counting window has actually been measured.
int pvConfidence() {
  int base;
  if (!pvBaseline(&base)) return 0;
  int days = pvHistDays();
  if (days > PV_CONF_DAY_CAP) days = PV_CONF_DAY_CAP;
  int c = PV_CONF_BASE + PV_CONF_PER_DAY * days
        + PV_CONF_WINDOW * pvWindowPct() / 100;
  return c > 100 ? 100 : c;
}

// ---- forecast -> WeatherClass ----------------------------------
// The same precipitation and cloud thresholds v6 used, so the
// release-deadline policy is unchanged. Only its standing changed.
static WeatherClass wxClassOf(const WxDay* d) {
  if (!d || d->cond == WC_UNKNOWN) return WX_UNKNOWN;
  float mm    = d->precip10 / 10.0f;
  int   cloud = d->cloud;
  if (mm >= WX_HEAVY_PRECIP_MM || cloud >= WX_HEAVY_CLOUD_PCT) return WX_HEAVY;
  if (cloud <= WX_CLEAR_CLOUD_PCT && mm < 1.0f)                 return WX_CLEAR;
  return WX_HALF;
}

// The ONLINE forecast's opinion about the solar day in progress.
static WeatherClass wxForecastClass() { return wxClassOf(wxRelevant()); }

// The condition to display. WC_UNKNOWN when there is no forecast
// worth showing, in which case the UI falls back to the measured
// expectation rather than inventing weather.
WxCond wxCondNow() {
  if (fcConfidence() <= 0) return WC_UNKNOWN;
  const WxDay* d = wxRelevant();
  return d ? (WxCond)d->cond : WC_UNKNOWN;
}

// Cloud cover and rainfall behind the forecast, for the dashboard.
// -1 / 0 when there is no trustworthy forecast to quote.
int wxRelevantCloud() {
  const WxDay* d = (fcConfidence() > 0) ? wxRelevant() : nullptr;
  return d ? (int)d->cloud : -1;
}

float wxRelevantRain() {
  const WxDay* d = (fcConfidence() > 0) ? wxRelevant() : nullptr;
  return d ? d->precip10 / 10.0f : 0.0f;
}

// Do the two opinions agree? Reported, never acted on.
const char* wxAgreement() {
  WeatherClass f = wxForecastClass(), p = pvPredictedClass();
  if (f == WX_UNKNOWN || p == WX_UNKNOWN) return "n/a";
  return f == p ? "agree" : "differ";
}

// Which evidence actually decided the class in force right now.
const char* wxDecisionSrc() {
  if (pvVerdictGood() || pvVerdictPoor()) return "measured";
  int pc = pvConfidence(), fc = fcConfidence();
  if (pc == 0 && fc == 0) return "none";
  return fc > pc ? "forecast" : "pv-history";
}

// ---- the fetch (netTask only) ----------------------------------
//
// A hand-rolled reader rather than a JSON library: the response is
// three flat arrays of known shape, and 40 kB of parser for that
// would be heap this device does not have to spare.

// Open-Meteo returns a "daily_units" object BEFORE "daily", and it
// contains every one of the same key names:
//
//   "daily_units":{"time":"iso8601","weather_code":"wmo code",...},
//   "daily":{"time":[...],"weather_code":[...],...}
//
// A bare indexOf("\"weather_code\"") therefore lands in daily_units,
// and the next '[' after that is the TIME array in daily. Every
// numeric field was being read out of the date strings: "2026-09-23"
// -> toFloat() -> 2026 -> wxCondFromCode(2026) -> WC_UNKNOWN.
//
// That is why the forecast has been permanently "unknown" and why
// the dashboard said "none cached" while the fetch reported success.
// Searching from the start of the "daily" OBJECT fixes all of it:
// the condition, the cloud cover, the rainfall and the sunset.
static int dailyBase(const String& body) {
  int d = body.indexOf("\"daily\":");
  return d < 0 ? 0 : d;
}

// Numeric element i of the array that follows "key".
static bool jsonArrNum(const String& body, const char* key, int i, float* out) {
  int k = body.indexOf(key, dailyBase(body));
  if (k < 0) return false;
  int a = body.indexOf('[', k);
  int b = body.indexOf(']', a);
  if (a < 0 || b < 0) return false;
  int p = a + 1;
  for (int n = 0; n < i; n++) {
    p = body.indexOf(',', p);
    if (p < 0 || p > b) return false;
    p++;
  }
  while (p < b && (body[p] == ' ' || body[p] == '"')) p++;
  if (p >= b) return false;
  if (body[p] == 'n') return false;                 // JSON null
  *out = body.substring(p, b).toFloat();
  return true;
}

// "....THH:MM" element i of a string array -> minutes past local
// midnight, 0 when absent. Open-Meteo returns sunset as a local
// ISO timestamp, so only the clock part is needed.
static uint16_t jsonArrHHMM(const String& body, const char* key, int i) {
  int k = body.indexOf(key, dailyBase(body));
  if (k < 0) return 0;
  int a = body.indexOf('[', k);
  int b = body.indexOf(']', a);
  if (a < 0 || b < 0) return 0;
  int p = a + 1;
  for (int n = 0; n < i; n++) {
    p = body.indexOf(',', p);
    if (p < 0 || p > b) return 0;
    p++;
  }
  int t = body.indexOf('T', p);
  if (t < 0 || t + 6 > b) return 0;
  int hh = body.substring(t + 1, t + 3).toInt();
  int mm = body.substring(t + 4, t + 6).toInt();
  if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return 0;
  int v = hh * 60 + mm;
  return v ? (uint16_t)v : 1;          // 0 is the "absent" sentinel
}

// "YYYY-MM-DD" element i of the "time" array -> YYYYMMDD.
static int32_t jsonArrDate(const String& body, int i) {
  int k = body.indexOf("\"time\"", dailyBase(body));
  if (k < 0) return 0;
  int a = body.indexOf('[', k);
  int b = body.indexOf(']', a);
  if (a < 0 || b < 0) return 0;
  int p = a + 1;
  for (int n = 0; n < i; n++) {
    p = body.indexOf(',', p);
    if (p < 0 || p > b) return 0;
    p++;
  }
  int q = body.indexOf('"', p);
  if (q < 0 || q + 11 > b) return 0;
  String d = body.substring(q + 1, q + 11);         // YYYY-MM-DD
  if (d.length() != 10) return 0;
  return d.substring(0, 4).toInt() * 10000 +
         d.substring(5, 7).toInt() * 100 +
         d.substring(8, 10).toInt();
}

// Forecasts share the radio and heap with Firebase.
static bool weatherFetch() {
#if !WEATHER_ENABLE
  return false;
#else
  if (!wifiHasRoute() || !timeReady() || bleBusy) return false;

  // If the last handshake started below the forecast's heap requirement,
  // closing its socket is unlikely to make enough space. Keep it alive.
  uint32_t freeHeap = ESP.getFreeHeap();
  bool firebaseConnected = tls && tls->connected();
  uint32_t estimatedHeap = firebaseConnected && tlsConnectHeap > freeHeap
                           ? tlsConnectHeap : freeHeap;
  if (estimatedHeap < WX_TLS_HEADROOM) {
    Serial.printf("[wx] skipped, forecast needs %lu bytes (estimated %lu available)\n",
                  (unsigned long)WX_TLS_HEADROOM, (unsigned long)estimatedHeap);
    return false;
  }

  // Release any Firebase client before opening the forecast TLS session.
  tlsDrop("weather fetch needs the heap");
  if (ESP.getFreeHeap() < WX_TLS_HEADROOM) return false;
  esp_task_wdt_reset();

  String url = String("https://") + WEATHER_HOST +
               "/v1/forecast?latitude=" + WEATHER_LAT +
               "&longitude=" + WEATHER_LON +
               "&daily=weather_code,cloud_cover_mean,precipitation_sum,sunset"
               "&timezone=" + WEATHER_TZ +
               "&forecast_days=" + String(WEATHER_DAYS);

  WiFiClientSecure* c = new WiFiClientSecure();
  if (!c) return false;
  c->setInsecure();                       // same posture as Firebase
  c->setTimeout(WEATHER_HTTP_TIMEOUT_MS / 1000);
  c->setHandshakeTimeout((WEATHER_HTTP_TIMEOUT_MS + 999) / 1000);

  HTTPClient http;
  http.setTimeout(WEATHER_HTTP_TIMEOUT_MS);
  http.setConnectTimeout(WEATHER_HTTP_TIMEOUT_MS);
  bool ok = false;
  String body;
  if (http.begin(*c, url)) {
    int code = http.GET();
    esp_task_wdt_reset();                 // GET can sit for the full timeout
    if (code == 200) { body = http.getString(); ok = body.length() > 40; }
    else Serial.printf("[wx] HTTP %d\n", code);
    http.end();
  }
  c->stop();
  delete c;
  esp_task_wdt_reset();
  if (!ok) return false;

  // Parse into a SCRATCH array and commit only if something real
  // came back. A truncated response can never overwrite a good
  // cache with holes.
  WxDay tmp[WEATHER_DAYS];
  memset(tmp, 0, sizeof(tmp));
  int filled = 0;
  for (int i = 0; i < WEATHER_DAYS; i++) {
    int32_t st = jsonArrDate(body, i);
    if (st <= 0) break;
    float code = 0, cloud = -1, precip = 0;
    if (!jsonArrNum(body, "\"weather_code\"", i, &code)) break;
    jsonArrNum(body, "\"cloud_cover_mean\"", i, &cloud);
    jsonArrNum(body, "\"precipitation_sum\"", i, &precip);
    WxCond cd = wxCondFromCode((int)code);
    // A code we cannot map is not a forecast. Committing it would
    // put fcConfidence() at zero anyway, but it would also make
    // wxFetchedStamp claim a successful fetch -- which is exactly
    // how the "none cached" state hid a parser bug for weeks.
    if (cd == WC_UNKNOWN) {
      Serial.printf("[wx] day %ld: unmapped weather code %d, skipped\n", (long)st, (int)code);
      continue;
    }
    tmp[i].stamp    = st;
    tmp[i].cond     = (uint8_t)cd;
    tmp[i].cloud    = (cloud < 0) ? wxCloudFromCond(cd)
                                  : (uint8_t)(cloud > 100 ? 100 : cloud);
    tmp[i].precip10 = (int16_t)(precip * 10.0f + 0.5f);
    tmp[i].sunsetMin = jsonArrHHMM(body, "\"sunset\"", i);
    filled++;
  }
  if (filled <= 0) { Serial.println("[wx] response unusable, cache kept"); return false; }

  memcpy(wxCache, tmp, sizeof(wxCache));
  wxFetchedStamp = dateStamp(nowEpoch());
  wxEverOk = true;
  wxSave();
  const WxDay* t0 = wxFind(wxFetchedStamp);
  Serial.printf("[wx] %d day(s) cached; today %s, %u%% cloud, %.1f mm, sunset %02u:%02u\n",
                filled, t0 ? wxCondName((WxCond)t0->cond) : "?",
                t0 ? t0->cloud : 0, t0 ? t0->precip10 / 10.0f : 0.0f,
                t0 ? t0->sunsetMin / 60 : 0, t0 ? t0->sunsetMin % 60 : 0);
  return true;
#endif
}

// Scheduler. Called from netTask only. Nothing here blocks the
// control loop and nothing here can run twice concurrently.
static void weatherTask() {
#if WEATHER_ENABLE
  uint32_t now = millis();

  // Without a clock a response cannot be filed against a date, and
  // the morning rule below has no meaning. Come back shortly rather
  // than burning a retry slot before NTP has landed.
  if (!timeReady()) { wxNextTry = now + 30000UL; return; }

  // PATCH 5 PART A. wxNextTry lived only in RAM, so every boot
  // re-ran the fetch within seconds. Combined with the heap spike
  // above that produced a self-sustaining loop: fetch, panic,
  // reboot, fetch. The schedule is now an EPOCH in NVS, so a
  // reboot inherits the same next-fetch time a running device
  // would have had, and a crash loop cannot re-trigger it.
  //
  // Plus a hard floor: nothing is fetched in the first two minutes
  // after any boot, so the radio, the BLE link and the Firebase
  // session all settle first.
  if (now < WX_BOOT_DEFER_MS) return;

  int32_t today = dateStamp(nowEpoch());
  time_t  nowEp = nowEpoch();
  int64_t nextEp = prefs.getLong64(WX_NVS_NEXT, 0);
  if (nextEp > 1700000000LL && nowEp < (time_t)nextEp) return;

  bool due = (int32_t)(now - wxNextTry) >= 0;

  // One refresh each morning before the 08:30 handover decision, so
  // the day is never judged on yesterday's pull.
  //
  // wxLastMorning is stamped on the ATTEMPT, not on success. Marking
  // it only when the fetch worked would leave this condition true
  // all day after one failure, and since it bypasses wxNextTry the
  // task would then re-enter on every netTask pass -- a 10 Hz retry
  // storm against a public API. A failed morning attempt falls back
  // to the ordinary WEATHER_RETRY_MS schedule below, which still
  // gets the forecast in well before 08:30.
  if (!due) {
    struct tm t;
    if (localNow(&t) && t.tm_hour >= WEATHER_MORNING_HOUR && wxLastMorning != today)
      due = true;
  }
  if (!due) return;
  wxLastMorning = today;

  if (weatherFetch()) {
    wxFails = 0;
    wxNextTry = now + WEATHER_REFRESH_MS;
    prefs.putLong64(WX_NVS_NEXT, (int64_t)(nowEpoch() + WEATHER_REFRESH_MS / 1000UL));
  } else {
    wxFails++;
    wxNextTry = now + WEATHER_RETRY_MS;
    prefs.putLong64(WX_NVS_NEXT, (int64_t)(nowEpoch() + WEATHER_RETRY_MS / 1000UL));
    Serial.printf("[wx] fetch failed (%lu in a row), retry in %lu min\n",
                  (unsigned long)wxFails, (unsigned long)(WEATHER_RETRY_MS / 60000UL));
  }
#endif
}

// ---- real-time PV verdict (unchanged from v6) --------------------
//
// The corrective signal that lets today's measured generation
// override the expectation in BOTH directions. Both verdicts read a
// counter that only rises within a day, so neither can oscillate and
// neither can chatter the relay.

// Enough sustained generation to call today genuinely good.
// Latches for the rest of the day.
static bool pvVerdictGood() { return pvGoodMin >= PV_GOOD_MINUTES; }

// Past the verdict hour with almost nothing in the bank: today is
// genuinely poor, whatever was expected.
static bool pvVerdictPoor() {
  struct tm tmv;
  if (!localNow(&tmv)) return false;
  return tmv.tm_hour >= PV_VERDICT_HOUR && pvGoodMin < PV_POOR_MINUTES;
}

const char* pvVerdictName() {
  return pvVerdictGood() ? "good" : pvVerdictPoor() ? "poor" : "pending";
}

// ---- PART C: is today a genuinely poor solar day? ----------------
//
// Observed PV energy so far against what this site's OWN history
// says to expect by this hour. Measured PV outranks the forecast,
// as section 8k already establishes -- the forecast never enters
// this comparison at all.
//
// Returns -1 when there is no baseline to compare against, in which
// case nothing downstream may claim the day is poor.
int solarDayRatio() {
  int pct = pvWindowPct();
  if (pct <= 0) return -1;                 // before the window opens
  float base;
  int days = 0;
  if (!pvHistMedianWh(&base, &days) || base < 1.0f) return -1;

  // Expected harvest BY NOW is the day's median scaled by how much
  // of the counting window has elapsed. Same window, same units, so
  // the ratio is dimensionless and comparable across days.
  float expectedSoFar = base * pct / 100.0f;
  if (expectedSoFar < 1.0f) return -1;
  float observed = harvestWhToday();
  long r = (long)(observed * 100.0f / expectedSoFar);
  if (r < 0) r = 0;
  if (r > 999) r = 999;
  return (int)r;
}

// Latched with two persistence gates, so a passing cloud cannot
// flip the classification and neither can a single bright minute.
static void solarDayUpdate(uint32_t now) {
  int r = solarDayRatio();
  if (r < 0) { pPoorDay.reset(); pGoodDay.reset(); return; }

  if (!poorSolarDay) {
    if (pPoorDay.hold(r < POOR_DAY_RATIO, (uint32_t)POOR_DAY_HOLD_MIN * 60000UL, now)) {
      poorSolarDay = true;
      pPoorDay.reset();
      Serial.printf("SOLAR DAY: POOR - observed %d.%02d of expected - CEB hold until %02d:%02d\n",
                    r / 100, r % 100, CEB_HOLD_DEADLINE_H, CEB_HOLD_DEADLINE_M);
    }
  } else {
    if (pGoodDay.hold(r >= GOOD_SOLAR_RATIO, (uint32_t)GOOD_DAY_HOLD_MIN * 60000UL, now)) {
      poorSolarDay = false;
      pGoodDay.reset();
      Serial.printf("SOLAR DAY: RECOVERED - observed %d.%02d of expected - CEB release armed\n",
                    r / 100, r % 100);
    }
  }
}

// The hold deadline in minutes-from-midnight, extended only while
// the day is STILL classified poor.
int cebHoldDeadlineMin() {
  return poorSolarDay ? (CEB_HOLD_BAD_H * 60 + CEB_HOLD_BAD_M)
                      : (CEB_HOLD_DEADLINE_H * 60 + CEB_HOLD_DEADLINE_M);
}

const char* solarDayName() {
  if (!poorSolarDay) return solarDayRatio() < 0 ? "unknown" : "normal";
  return "poor";
}

// The class the CEB machine actually acts on. Three tiers, in
// order, exactly as config.h 8k describes them:
//
//   1. TODAY'S MEASUREMENT, once it has something to say. An array
//      that has genuinely worked for 90 minutes is not "expecting"
//      anything, it is reporting, and no label outranks that --
//      in either direction (requirement 16).
//   2. THE MORE CONFIDENT OF THE TWO PREDICTIONS. The PV history
//      normally wins; a fresh forecast wins on a young install
//      whose history cannot yet say anything (config.h 8k has the
//      worked numbers).
//   3. UNKNOWN when neither has any confidence, which selects the
//      conservative solar-first 08:30 deadline.
//
// This is the ONLY consumer of either prediction, and all it ever
// changes is the release DEADLINE. No branch here can move a relay.
static WeatherClass wxEffectiveClass() {
  if (pvVerdictGood()) return WX_CLEAR;   // real sun beats a gloomy label
  if (pvVerdictPoor()) return WX_HEAVY;   // real gloom beats a sunny label

  const int pc = pvConfidence();
  const int fc = fcConfidence();
  if (pc == 0 && fc == 0) return WX_UNKNOWN;
  if (fc > pc) {
    WeatherClass w = wxForecastClass();
    if (w != WX_UNKNOWN) return w;
  }
  return pvPredictedClass();
}


// ============================================================
//  SECTION 11d - TOMORROW'S OUTLOOK  (DISPLAY ONLY)
//
//  ###########################################################
//  #  NOTHING HERE IS CALLED FROM SECTION 12.                #
//  #  decideSource() reads wxEffectiveClass() and nothing    #
//  #  else. This module exists so a person can look at the   #
//  #  panel at 20:00 and know whether to expect a good day;  #
//  #  it has no vote in what the relay does.                 #
//  ###########################################################
//
//  See config.h 8m for the model. In one line:
//
//      predicted_Wh = median(history) x factor[label] x bias[label]
//
//  where factor is the label's nominal share of a clear day and
//  bias is what that label has actually delivered HERE, learned one
//  observation per night.
// ============================================================

// Nominal share of a clear day for a forecast label, x1000.
static uint16_t predFactor(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return PRED_F_SUNNY;
    case WC_PARTLY:    return PRED_F_PARTLY;
    case WC_CLOUDY:    return PRED_F_CLOUDY;
    case WC_FOG:       return PRED_F_FOG;
    case WC_RAIN:      return PRED_F_RAIN;
    case WC_HEAVYRAIN: return PRED_F_HEAVYRAIN;
    case WC_STORM:     return PRED_F_STORM;
    default:           return 1000;             // no label: no adjustment
  }
}

// The words the brief asks for, which are not the same words the
// weather screen uses -- "MOSTLY SUN" reads better than "PARTLY"
// when it is paired with a solar verdict underneath.
const char* predCondWord(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return "SUNNY";
    case WC_PARTLY:    return "MOSTLY SUN";
    case WC_CLOUDY:    return "CLOUDY";
    case WC_FOG:       return "CLOUDY";
    case WC_RAIN:      return "RAIN";
    case WC_HEAVYRAIN: return "HEAVY RAIN";
    case WC_STORM:     return "STORM";
    default:           return "NO DATA";
  }
}

// ---- the learned bias table ------------------------------------
static void predBiasSave() { prefs.putBytes(PRED_BIAS_NVS_KEY, wxBias, sizeof(wxBias)); }

static void predBiasLoad() {
  size_t n = prefs.getBytesLength(PRED_BIAS_NVS_KEY);
  if (n == sizeof(wxBias)) {
    prefs.getBytes(PRED_BIAS_NVS_KEY, wxBias, sizeof(wxBias));
    Serial.print("K: forecast bias restored:");
    for (int i = 1; i < 8; i++)
      if (wxBias[i].n) Serial.printf(" %s=%.2f(n%u)", wxCondName((WxCond)i),
                                     wxBias[i].f1000 / 1000.0f, (unsigned)wxBias[i].n);
    Serial.println();
    return;
  }
  for (int i = 0; i < 8; i++) { wxBias[i].f1000 = 1000; wxBias[i].n = 0; }
  Serial.println("K: forecast bias table empty, every label starts unbiased");
}

// The nightly observation. Called ONCE per rollover, from
// rolloverCheck(), before the day's counters are cleared.
//
// Scores the day that just ended against the label that was issued
// for it. A day with no cached label teaches nothing and is skipped
// rather than being folded in as if the forecast had said "clear".
static void predLearn(int32_t stamp, float actualWh) {
  const WxDay* d = wxFind(stamp);
  if (!d || d->cond == WC_UNKNOWN) {
    Serial.printf("[pred] %ld: no label was issued, nothing learned\n", (long)stamp);
    return;
  }
  float base;
  int days = 0;
  if (!pvHistMedianWh(&base, &days) || base <= 1.0f) {
    Serial.printf("[pred] %ld: no baseline yet (%d day(s)), nothing learned\n",
                  (long)stamp, days);
    return;
  }

  WxCond c   = (WxCond)d->cond;
  float expect = base * predFactor(c) / 1000.0f;
  if (expect < 1.0f) return;

  long ratio = (long)(actualWh * 1000.0f / expect);
  if (ratio < PRED_RATIO_MIN) ratio = PRED_RATIO_MIN;   // clamp: one freak
  if (ratio > PRED_RATIO_MAX) ratio = PRED_RATIO_MAX;   // day cannot dominate

  WxBias& b = wxBias[c];
  uint8_t n = b.n < PRED_BIAS_MAX ? b.n : PRED_BIAS_MAX;
  // Running mean, with the count capped so the table keeps tracking
  // a changing season instead of freezing after a month.
  b.f1000 = (uint16_t)(((long)b.f1000 * n + ratio) / (n + 1));
  if (b.n < 255) b.n++;
  predBiasSave();

  Serial.printf("[pred] %ld label=%s expected=%.0fWh actual=%.0fWh ratio=%.2f "
                "-> bias[%s]=%.2f (n=%u, baseline=%.0fWh over %d days)\n",
                (long)stamp, wxCondName(c), expect, actualWh, ratio / 1000.0f,
                wxCondName(c), b.f1000 / 1000.0f, (unsigned)b.n, base, days);
}

// ---- tomorrow's estimate ---------------------------------------
//
// Everything the outlook screen needs, computed in one place so the
// OLED and the dashboard cannot disagree.
// PredOut is declared in config.h; see the note there.
//
// dayOffset 0 = today, 1 = tomorrow. Today's estimate is what the
// dashboard's accuracy card compares against what the array
// actually produced; tomorrow's is what the OLED shows in the
// evening. One code path, so the two can never disagree.
static PredOut predFor(int dayOffset) {
  PredOut o;
  o.ok = false; o.learning = false; o.starred = false;
  o.cond = (uint8_t)WC_UNKNOWN; o.baseWh = 0; o.predWh = 0; o.pct = 0;

  int days = 0;
  if (!pvHistMedianWh(&o.baseWh, &days)) return o;
  o.ok = true;
  o.learning = days < PRED_MIN_DAYS;

  // The label for TOMORROW, and how much it is still worth. The
  // weight is the existing section-8k confidence: full when fresh,
  // zero once the cache passes WEATHER_TRUST_DAYS. So a forecast
  // older than a day blends its factor back toward 1.0 on its own,
  // and a five-day outage drops the label entirely -- no second
  // staleness rule anywhere in this module.
  const WxDay* t = nullptr;
  if (timeReady()) t = wxFind(dateStamp(nowEpoch() + (time_t)dayOffset * 86400));
  int w = fcConfidence();                        // 0..WX_CONF_FRESH

  if (!t || t->cond == WC_UNKNOWN || w <= 0) {
    o.starred = true;                            // historical median alone
    o.predWh  = o.baseWh;
    o.cond    = t ? t->cond : (uint8_t)WC_UNKNOWN;
  } else {
    o.cond = t->cond;
    long f    = predFactor((WxCond)o.cond);
    long bias = wxBias[o.cond].f1000 ? wxBias[o.cond].f1000 : 1000;
    long eff  = f * bias / 1000L;                // corrected factor
    // Blend toward "no opinion" as the forecast ages.
    long blended = 1000 + (eff - 1000) * w / WX_CONF_FRESH;
    o.predWh = o.baseWh * blended / 1000.0f;
  }

  o.pct = (int)(o.predWh * 100.0f / (o.baseWh > 1.0f ? o.baseWh : 1.0f));
  return o;
}

static PredOut predTomorrow() { return predFor(1); }
static PredOut predToday()    { return predFor(0); }

// Confidence word from predicted/baseline. Thresholds in config 8m.
const char* predConfWord(const PredOut& o) {
  if (!o.ok)       return "NO DATA";
  if (o.learning)  return "LEARNING";
  int r = o.pct * 10;                            // -> x1000
  if (r >= PRED_STRONG) return o.starred ? "STRONG SOLAR*" : "STRONG SOLAR";
  if (r >= PRED_GOOD)   return o.starred ? "GOOD SOLAR*"   : "GOOD SOLAR";
  if (r >= PRED_WEAK)   return o.starred ? "WEAK SOLAR*"   : "WEAK SOLAR";
  return o.starred ? "POOR SOLAR*" : "POOR SOLAR";
}

// ============================================================
//  SECTION 11e - BATTERY ETA  (DISPLAY ONLY)
//
//  Reads socStableVal and the pvFilt/loadFilt the controller
//  already maintains, takes a further ETA_AVG_MINUTES rolling mean
//  of them, and turns that into a time. It writes nothing any other
//  module reads and, like 11d, has no vote in the source decision.
// ============================================================

// Sampled on the control tick. One slot per minute, ETA_AVG_MINUTES
// slots, so the mean covers exactly the advertised window.
static void etaUpdate(uint32_t now) {
  if (!bmsFresh()) {                       // a gap must not average in as 0 W
    etaRingN = 0; etaRingHead = 0;
    etaAccL = etaAccC = 0; etaAccN = 0; etaAccMs = now;
    return;
  }
  etaAccL += loadFilt;
  etaAccC += pvFilt;
  etaAccN++;
  if (!etaAccMs) etaAccMs = now;
  if ((uint32_t)(now - etaAccMs) < 60000UL) return;

  etaRingL[etaRingHead] = etaAccN ? etaAccL / etaAccN : 0;
  etaRingC[etaRingHead] = etaAccN ? etaAccC / etaAccN : 0;
  etaRingHead = (uint8_t)((etaRingHead + 1) % ETA_AVG_MINUTES);
  if (etaRingN < ETA_AVG_MINUTES) etaRingN++;
  etaAccL = etaAccC = 0; etaAccN = 0; etaAccMs = now;
}

// Mean of the ring, falling back to the partial minute so the
// screen says something sensible in the first 60 s after boot.
static float etaMean(const float* ring, float partial) {
  if (etaRingN == 0) return partial;
  float sum = 0;
  for (uint8_t i = 0; i < etaRingN; i++) sum += ring[i];
  return sum / etaRingN;
}

// EtaKind and EtaOut are declared in config.h; see the note there.
static EtaOut etaCompute() {
  EtaOut e;
  e.kind = ETA_NONE; e.hours = 0; e.hh = e.mm = 0;

  int soc = socStableVal;
  if (!bmsFresh() || soc < 0) return e;

  float load = etaMean(etaRingL, etaAccN ? etaAccL / etaAccN : loadFilt);
  float chg  = etaMean(etaRingC, etaAccN ? etaAccC / etaAccN : pvFilt);

  if (chg >= ETA_MIN_W && chg > load) {
    if (soc >= ETA_FULL_SOC) { e.kind = ETA_FULL_NOW; return e; }
    float need = PACK_USABLE_WH * (100 - soc) / 100.0f;
    float h = need / chg;
    if (h <= 0 || h > ETA_MAX_HOURS) { e.hours = h; e.kind = ETA_NONE; return e; }
    struct tm t;
    if (!localNow(&t)) return e;                 // no clock, no clock time
    int mins = t.tm_hour * 60 + t.tm_min + (int)(h * 60.0f + 0.5f);
    e.hh = (mins / 60) % 24;
    e.mm = mins % 60;
    e.hours = h;
    e.kind = ETA_FULL;
    return e;
  }

  if (load >= ETA_MIN_W) {
    // Down to the CEB floor, not to zero: past that the controller
    // hands the house to mains, so the pack never spends it.
    if (soc <= ETA_RESERVE_SOC) { e.hours = 0; e.kind = ETA_EMPTY; return e; }
    float left = PACK_USABLE_WH * (soc - ETA_RESERVE_SOC) / 100.0f;
    e.hours = left / load;
    if (e.hours > ETA_MAX_HOURS) e.hours = ETA_MAX_HOURS + 1;   // ">24h"
    e.kind = ETA_EMPTY;
    return e;
  }
  return e;                                       // below ETA_MIN_W: unknowable
}

// ============================================================
//  SECTION 11f - SOURCE RESTORE  (config.h 8o)
//
//  Runs from setup() within milliseconds of boot, BEFORE Serial,
//  LittleFS, WiFi, BLE and the weather fetch. It never waits for a
//  network or for the BMS: a reboot must not leave the house
//  transferring while the device waits for something.
//
//  It re-applies the relay and seeds the state machine. It does not
//  decide anything -- decideSource() still owns every rule, with
//  every threshold, hysteresis band and dwell value unchanged.
// ============================================================
static void sourceRestore() {
  relayOps = prefs.getUInt(SRC_NVS_OPS, 0);

#if RELAY_SOLAR_PIN < 0
  // PATCH 5 PART A. On the v5 changeover there is one coil:
  // de-energised IS the inverter, so the safe boot state that
  // setup() just applied and SRC_SOLAR are the SAME electrical
  // state. Leaving srcActual at SRC_NONE made relayTask see
  // "want SOLAR != actual NONE" on every boot and run a full
  // break-before-make transfer -- 800 ms of dead time and a
  // relayOps increment for contacts that never moved.
  //
  // That is what inflated the field unit's counter to 890 while
  // three days of stored history showed ZERO actual source
  // changes: it was counting reboots, not transfers.
  srcActual = SRC_SOLAR;
#endif

  uint8_t st  = prefs.getUChar(SRC_NVS_STATE, (uint8_t)SRC_NONE);
  int64_t when = prefs.getLong64(SRC_NVS_EPOCH, 0);
  uint8_t why = prefs.getUChar(SRC_NVS_REASON, (uint8_t)SR_NONE);
  int8_t  soc = prefs.getChar(SRC_NVS_SOC, -1);

  // Corrupt or absent record -> ordinary startup, logged, no crash.
  if (st != (uint8_t)SRC_UTILITY && st != (uint8_t)SRC_SOLAR) {
    snprintf(srcRestoreMsg, sizeof(srcRestoreMsg),
             "SOURCE RESTORE: none - no usable record - normal startup");
    return;
  }
  if (why > (uint8_t)SR_RESTORE) why = (uint8_t)SR_NONE;

  // Pack is what setup() already leaves the changeover on, so there
  // is nothing to re-apply and nothing to hold.
  if (st == (uint8_t)SRC_SOLAR) {
    snprintf(srcRestoreMsg, sizeof(srcRestoreMsg),
             "SOURCE RESTORE: Pack - already the boot state - normal startup");
    return;
  }

  // CEB. Decide whether the age test can be believed at all.
  long ageS = -1;
  if (clockTrusted && when > 1700000000LL && timeReady())
    ageS = (long)(nowEpoch() - (time_t)when);

  if (ageS >= 0 && ageS > (long)SOURCE_RESTORE_MAX_AGE_S) {
    snprintf(srcRestoreMsg, sizeof(srcRestoreMsg),
             "SOURCE RESTORE: none - record %ldm old (>%lum) - normal startup",
             ageS / 60, SOURCE_RESTORE_MAX_AGE_S / 60);
    return;
  }

  // Re-apply. Break-before-make is unnecessary here: setup() has
  // already put both coils in the safe state and nothing is closed.
  setSourceRelays(SRC_UTILITY);
  srcActual  = SRC_UTILITY;
  srcTarget  = SRC_UTILITY;
  srcSince   = millis();          // arms SOURCE_MIN_DWELL_MS
  cebOn      = true;
  cebSince   = millis();          // arms CEB_MIN_ON_MS
  cebLowArmed = true;
  srcEverSet = true;              // so the first dwell actually applies
  srcRestored = true;
  srcLastReason = (SrcReason)why;
  srcReason  = "restored after reset";

  const char* w = why == SR_SOC_LOW  ? "SOC_LOW"  : why == SR_CRITICAL ? "CRITICAL"
                : why == SR_BMS_LOST ? "BMS_LOST" : why == SR_MANUAL   ? "MANUAL"
                : why == SR_DEADLINE ? "DEADLINE" : why == SR_RECOVERED ? "RECOVERED"
                                                                       : "UNKNOWN";
  if (ageS >= 0)
    snprintf(srcRestoreMsg, sizeof(srcRestoreMsg),
             "SOURCE RESTORE: CEB - stored %ldm ago - reason %s - soc %d%% - dwell armed %lum",
             ageS / 60, w, (int)soc, SOURCE_MIN_DWELL_MS / 60000UL);
  else
    snprintf(srcRestoreMsg, sizeof(srcRestoreMsg),
             "SOURCE RESTORE: CEB - age unknown (%s lost the clock) - reason %s - "
             "soc %d%% - provisional, dwell armed %lum",
             resetReasonName(bootReason), w, (int)soc, SOURCE_MIN_DWELL_MS / 60000UL);
}

// ============================================================
//  SECTION 12 - RELAY CONTROL  (single pole, LIVE only)
//
//  With the neutral relays removed, break-before-make on live is
//  the ONLY thing keeping utility and inverter apart. Every write
//  to the source relays goes through setSourceRelays(), which
//  cannot express "both on".
// ============================================================
// COIL LEVEL ONLY. "energise" means current through the coil; it
// says NOTHING about whether that connects or disconnects the load.
// Every caller must go through setSourceRelays() or setLoad(), which
// are the only two places that know each relay's contact
// arrangement. See config.h part A for the bug this separation
// exists to prevent.
static inline void relayCoil(int pin, bool energise) {
  if (pin < 0) return;
  // The output latch must be writable before pinMode enables the driver.
#if RELAY_ACTIVE_LOW
  gpio_set_level(static_cast<gpio_num_t>(pin), energise ? LOW : HIGH);
#else
  gpio_set_level(static_cast<gpio_num_t>(pin), energise ? HIGH : LOW);
#endif
}

// The load relay is NORMALLY CLOSED: de-energised passes the load.
// So "connect the lights" means DE-energise, and cutting them means
// energising. Expressed through LOAD_RELAY_ENERGISE_TO_CUT rather
// than inverted by hand, so the intent survives a future edit.
//
// A reset or a power loss leaves the coil dead, which restores the
// lights. That is the correct fail-safe for a lighting circuit.
static inline void setLoad(bool connected) {
#if LOAD_RELAY_ENERGISE_TO_CUT
  relayCoil(RELAY_LOAD_PIN, !connected);
#else
  relayCoil(RELAY_LOAD_PIN, connected);
#endif
}

// The interlock. One argument, so no caller can ever energise both
// source relays; SRC_NONE opens both.
// The CEB changeover is NORMALLY OPEN: de-energised leaves CEB
// disconnected and the house on the pack, which is the safe boot
// state and the correct behaviour after a reset.
static void setSourceRelays(Source s) {
#if CEB_RELAY_ENERGISE_TO_CONNECT
  relayCoil(RELAY_UTILITY_PIN, s == SRC_UTILITY);
  relayCoil(RELAY_SOLAR_PIN,   s == SRC_SOLAR);
#else
  relayCoil(RELAY_UTILITY_PIN, s != SRC_UTILITY);
  relayCoil(RELAY_SOLAR_PIN,   s != SRC_SOLAR);
#endif
}

// ------------------------------------------------------------
//  THE CEB / SOLAR SOURCE STATE MACHINE
//
//  ONE authoritative controller. decideSource() is the only code
//  that forms an opinion about the source, relayTask() is the only
//  code that acts on it, and setSourceRelays() is the only code
//  that writes a source pin. The web UI, the OLED, Firebase and
//  the weather module all READ srcActual; none of them can set it.
//  A manual request from /api/relay sets manualSrc, which is an
//  INPUT to this machine, not a second machine.
//
//  Solar is the default; CEB is a rescue that must justify both
//  its engagement AND its continued use.
//
//  ENGAGE when the pack is at or below SOC_CEB_ON (18%) for
//  SRC_ENGAGE_HOLD_MS continuously, or when the BMS link has been
//  lost for the same period (SoC unknown -> do not gamble the pack).
//
//  RELEASE needs ALL of:
//    - a validated SoC
//    - CEB has run at least CEB_MIN_ON_MS        (anti-chatter)
//    - SoC >= SOC_CEB_OFF                        (hysteresis, 25%)
//    - and either
//        * SoC >= CEB_EARLY_RELEASE_SOC and charging   (early-out)
//        * or past today's release deadline AND
//          (charging, or SoC >= SOC_CEB_SAFE)
//    - all of the above held for SRC_RELEASE_HOLD_MS continuously
//
//  The deadline is the ONLY thing the expected-solar class
//  influences:
//    CLEAR / HALF / UNKNOWN -> 08:30, hand back to solar early
//    HEAVY (LOW SOLAR)      -> 18:15, ride out a poor-solar day
//
//  v7 ANTI-OSCILLATION. Nothing here reads a raw sample:
//    * SoC is socStableVal, validated in socUpdate()
//    * charge power is pvFilt, low-passed over PV_FILTER_TC_S
//    * every condition passes a Persist gate before it counts
//    * relayTask() then enforces SOURCE_MIN_DWELL_MS on top
//  A load step changes loadFilt and nothing else -- house load is
//  not an input to any engage condition, by design, because a
//  kettle is not a reason to start the grid.
// ------------------------------------------------------------

// Release deadline in minutes-from-midnight for a weather class.
static uint16_t cebReleaseMinute(WeatherClass w) {
  if (w == WX_HEAVY) return CEB_HEAVY_RELEASE_HOUR * 60 + CEB_HEAVY_RELEASE_MINUTE;
  return CEB_CLEAR_RELEASE_HOUR * 60 + CEB_CLEAR_RELEASE_MINUTE;
}

// Rate-limited diagnostic for a transition that was WANTED but held
// back. Requirement 1.12: enough to explain future behaviour,
// nowhere near enough to flood the console.
static void srcLogReject(uint32_t now, const char* why) {
  if (srcLastRej && (uint32_t)(now - srcLastRej) < SRC_LOG_THROTTLE_MS) return;
  srcLastRej = now;
  Serial.printf("[src] holding %s: %s (soc=%d%% pv=%.0fW load=%.0fW trend=%s)\n",
                srcName(srcActual), why, socStableVal, pvFilt, loadFilt,
                socTrendName());
}

// Returns the source the controller WANTS.
//
// SRC_NONE means "no opinion" -- during startup, before the data is
// good enough to decide. relayTask() then leaves the relays exactly
// where setup() put them, which on the v5 changeover is the
// inverter. It does NOT mean "open both relays".
static Source decideSource() {
  const uint32_t now = millis();
  // No BmsData snapshot here, deliberately: nothing in this function
  // may read a raw sample. SoC comes from socStableVal and array
  // power from pvFilt, both maintained on the control tick.

  // Set the reported deadline FIRST, before any early return, so the
  // dashboard shows the real handover time even while the BMS is down.
  const WeatherClass wx = wxEffectiveClass();
  cebRelMin = cebReleaseMinute(wx);

  // 1. a choice made in the web UI wins until it expires
  if (manualSrc != SRC_NONE) {
    if (MANUAL_OVERRIDE_MS == 0 || (uint32_t)(now - manualSince) < MANUAL_OVERRIDE_MS) {
      srcReason = "manual override";
      return manualSrc;
    }
    manualSrc = SRC_NONE;
    Serial.println("[src] manual override expired, back to automatic");
  }

  const bool haveSoc = bmsFresh() && socStableVal >= 0;

  // 2. STARTUP STABILISATION (requirement 1.8).
  //    setup() has already put the relays in their safe state. Until
  //    the BMS has produced a validated SoC -- or the grace period
  //    runs out -- issue no command at all, so a boot cannot produce
  //    a burst of transitions from half-initialised data. No stale
  //    source state is restored from RAM or NVS; the first decision
  //    is taken from live data only.
  if (srcPhase == SRCP_WAIT) {
    if (haveSoc && now >= SRC_STARTUP_MIN_MS) {
      // SEED the machine from the pack's actual state before the
      // first command. Without this, boot always lands on solar and
      // a pack that is already below the floor then needs a second
      // transition to correct it -- which SOURCE_MIN_DWELL_MS would
      // hold off for three minutes. One boot, one relay operation.
      //
      // A RESTORED state is not re-seeded: section 11f already set
      // cebOn/cebSince from the record, and overwriting them here
      // from a freshly-validated SoC is exactly the second transition
      // this patch exists to prevent. The ordinary release rules --
      // unchanged -- then decide when CEB hands back.
      if (!srcRestored) {
        cebOn = socStableVal <= SOC_CEB_ON;
        cebLowArmed = cebOn;
        if (cebOn) cebSince = now;
      }
      srcPhase = SRCP_RUN;
      Serial.printf("[src] startup complete at %lu ms, soc=%d%%, ceb=%s\n",
                    (unsigned long)now, socStableVal, cebOn ? "on" : "off");
    } else if (now >= SRC_STARTUP_MAX_MS) {
      srcPhase = SRCP_RUN;
      Serial.println("[src] startup grace expired without valid BMS data");
    } else {
      srcReason = "initialising";
      return SRC_NONE;
    }
  }

  // 3. BMS telemetry gone -> SoC UNKNOWN, and UNKNOWN is never 0%.
  //    Preserved v4 failsafe: keep the house alive on mains rather
  //    than flatten a pack we cannot see. Now debounced, so a brief
  //    BLE gap cannot move a mains relay. Deliberately does NOT
  //    touch cebOn, so the normal machine resumes cleanly.
#if CEB_FAILSAFE_ON_BMS_LOST
  // THE ONE PATH THAT IS NEITHER OF THE TWO TRIGGERS, kept
  // deliberately and documented in config.h 8p.
  //
  // With the BLE link down socStableVal is -1 and packVOk is false,
  // so BOTH triggers below are blind -- there is nothing left to
  // protect the pack. It is debounced by SRC_ENGAGE_HOLD_MS, so it
  // cannot fire on a momentary gap, and it CANNOT fire while the
  // link is healthy: bmsLost() is false whenever a frame has
  // arrived inside BMS_STALE_MS, and the gate resets on any false.
  //
  // Set CEB_FAILSAFE_ON_BMS_LOST to 0 for literally two triggers.
  if (pLostBms.hold(bmsLost(), SRC_ENGAGE_HOLD_MS, now)) {
    srcReason = "BMS link lost, failsafe to CEB";
    srcLastReason = SR_BMS_LOST;
    return SRC_UTILITY;
  }
#endif
  if (!haveSoc) {
    // Stale or unvalidated: hold position. Never substitute 0%.
    srcReason = "waiting for valid BMS data";
    return srcActual;
  }

  const int  soc      = socStableVal;
  const bool charging = pvFilt >= CEB_RELEASE_CHARGE_W;

  struct tm tmv;
  const bool haveTime = localNow(&tmv);
  const int  nowMin   = haveTime ? tmv.tm_hour * 60 + tmv.tm_min : -1;

  // 4. ENGAGE. The low-SoC condition must hold CONTINUOUSLY.
  //    Note what is NOT here: discharge current, load power, PV
  //    power and time of day are all absent. A full pack supplying
  //    a large load satisfies nothing below, which is requirement
  //    1.5 -- discharging from 100% is normal, not an emergency.
  //
  //    The floor test itself is a Schmitt trigger. A pack parked at
  //    the floor reads 17/18/19/18 as the BMS quantises, and a plain
  //    "soc <= 18" would reset the persistence gate on every 19 --
  //    the gate would never fill and the pack would never be
  //    rescued. Arm at SOC_CEB_ON, disarm only once the SoC has
  //    climbed clear of it.
  if (cebLowArmed) {
    if (soc >= SOC_CEB_ON + SOC_ENGAGE_HYST) cebLowArmed = false;
  } else if (soc <= SOC_CEB_ON) {
    cebLowArmed = true;
  }

  //    PART B. A SECOND, PARALLEL floor on pack VOLTAGE. Every SoC
  //    condition above is untouched; this is an extra way in, not a
  //    replacement. SoC on LiFePO4 is a coulomb count that drifts
  //    and the JK only recalibrates it at the extremes, so a pack
  //    reading 30% while its terminals sag to 11.5 V under load is
  //    not at 30%. Same Schmitt shape as the SoC floor, for the same
  //    quantisation reason, and it uses the FILTERED voltage.
  if (packVOk) {
    if (cebVoltArmed) {
      if (packVFilt >= PACK_V_CEB_OFF) cebVoltArmed = false;
    } else if (packVFilt <= PACK_V_CEB_ON) {
      cebVoltArmed = true;
    }
  } else {
    cebVoltArmed = false;             // no trustworthy voltage, no opinion
  }

  if (!cebOn) {
    bool low  = cebLowArmed;
    // Both gates run every tick so neither starves the other.
    bool socHit  = pEngage.hold(low, SRC_ENGAGE_HOLD_MS, now);
    bool voltHit = pVoltLow.hold(cebVoltArmed, SRC_ENGAGE_HOLD_MS, now);
    if (socHit || voltHit) {
      cebOn    = true;
      cebSince = now;
      pEngage.reset();
      pVoltLow.reset();
      // Voltage is reported as the reason only when it is the one
      // that actually fired, so the NVS record stays truthful.
      if (voltHit && !socHit) {
        srcLastReason = SR_VOLT_LOW;
        Serial.printf("[ceb] ON  pack %.2fV (<=%.2f, held %lus) soc=%d%% wx=%s release=%02d:%02d\n",
                      packVFilt, PACK_V_CEB_ON, (unsigned long)(SRC_ENGAGE_HOLD_MS / 1000),
                      soc, wxName(wx), cebRelMin / 60, cebRelMin % 60);
      } else {
        Serial.printf("[ceb] ON  soc=%d%% (<=%d, held %lus) wx=%s release=%02d:%02d\n",
                      soc, SOC_CEB_ON, (unsigned long)(SRC_ENGAGE_HOLD_MS / 1000),
                      wxName(wx), cebRelMin / 60, cebRelMin % 60);
      }
    } else if (low) {
      srcLogReject(now, "SoC at the CEB floor but not yet persistent");
    } else if (cebVoltArmed) {
      srcLogReject(now, "pack voltage at the floor but not yet persistent");
    }
  } else {
    pEngage.reset();
    pVoltLow.reset();
  }

  // 5. RELEASE. Hysteresis (SOC_CEB_OFF is 7 points above
  //    SOC_CEB_ON) plus CEB_MIN_ON_MS plus persistence. charging is
  //    the FILTERED array power, so a passing cloud does not reset
  //    the gate but a real loss of generation does.
  if (cebOn) {
    bool dwellOk  = (uint32_t)(now - cebSince) >= CEB_MIN_ON_MS;
    bool socOk    = soc >= SOC_CEB_OFF;
    bool earlyOut = soc >= CEB_EARLY_RELEASE_SOC && charging;
    bool pastDue  = haveTime && nowMin >= (int)cebRelMin;
    bool deadline = pastDue && (charging || soc >= SOC_CEB_SAFE);
    bool want     = socOk && (earlyOut || deadline);

    // PART B. The voltage floor also has to be clear before CEB
    // hands back, with its own hysteresis -- otherwise a pack whose
    // SoC has recovered on paper but whose terminals are still sagging
    // would be handed the house straight back. Persisted, like
    // everything else here.
    bool voltClear = !packVOk ||
                     pVoltOk.hold(packVFilt >= PACK_V_CEB_OFF, SRC_RELEASE_HOLD_MS, now);
    if (want && !voltClear) srcLogReject(now, "pack voltage has not recovered past the release band");
    want = want && voltClear;

    // PART C. THE SOLAR-MAXIMISING HOLD. This can only ever turn a
    // release OFF -- it never turns one on, never engages CEB, and
    // adds no new transfer path, so it cannot cause an extra relay
    // operation. It is an optimisation and is therefore evaluated
    // LAST, after every protection term above has had its say.
    //
    // On a genuinely poor day the array cannot refill the pack, so
    // handing back at the morning deadline just drains it and CEB is
    // needed again by evening -- two transfers instead of none.
    cebSolarHold = false;
    if (want && poorSolarDay && haveTime && !earlyOut) {
      int holdUntil = cebHoldDeadlineMin();
      if (nowMin < holdUntil) {
        cebSolarHold = true;
        want = false;
        srcLogReject(now, "poor solar day, holding CEB so the array can charge the pack");
      }
    }

    if (dwellOk && pRelease.hold(want, SRC_RELEASE_HOLD_MS, now)) {
      cebOn = false;
      pRelease.reset();
      Serial.printf("[ceb] OFF soc=%d%% %.2fV %s (wx=%s, held %lus)\n", soc, packVFilt,
                    earlyOut ? "pack recovered, early handover" : "release window reached",
                    wxName(wx), (unsigned long)(SRC_RELEASE_HOLD_MS / 1000));
    } else if (want && !dwellOk) {
      srcLogReject(now, "release conditions met, waiting out CEB_MIN_ON_MS");
    }
  } else {
    pRelease.reset();
    pVoltOk.reset();
    cebSolarHold = false;
  }

  // 6. REMOVED IN PATCH 6 (part B.5): the SOC_CRITICAL deep-discharge
  //    backstop. It set cebOn when the SoC reached SOC_CRITICAL (12%)
  //    with no sun -- a THIRD automatic way in, and the brief allows
  //    exactly two.
  //
  //    Nothing is lost by deleting it. SOC_CRITICAL is 12% and
  //    SOC_CEB_ON is 18%, so any pack falling toward 12% has already
  //    crossed the SoC floor and CEB is already on; the block could
  //    only ever fire on a pack that jumped from above 18% to below
  //    12% between two control ticks, which socUpdate()'s
  //    SOC_MAX_JUMP validation rejects outright.
  //
  //    SOC_CRITICAL itself survives in relayTask(), where it still
  //    lets an ALREADY-DECIDED transfer skip the dwell. That is
  //    transfer protection, not a turn-on reason, and it is on the
  //    locked list.

  if (cebOn) {
    srcReason = (packVOk && packVFilt <= PACK_V_CEB_ON) ? "pack voltage at the floor"
              : cebSolarHold      ? "poor solar day, holding CEB to charge the pack"
              : (soc <= SOC_CEB_ON) ? "pack at the CEB floor"
              : (wx == WX_HEAVY)    ? "low-solar day, holding CEB to the evening handover"
                                    : "waiting for the morning handover";
    return SRC_UTILITY;
  }
  srcReason = charging ? "solar charging the pack" : "running from the pack";
  return SRC_SOLAR;
}

static void relayTask() {
  uint32_t now = millis();

  if (inChangeover) {
    if ((int32_t)(now - deadUntil) >= 0) {
      setSourceRelays(srcTarget);
      srcActual = srcTarget;
      srcSince = now;
      // CEB_MIN_ON_MS means "CEB has actually been carrying the
      // house this long", so the clock starts HERE, when the
      // contacts close -- not when decideSource() asked for it,
      // which can be up to SOURCE_MIN_DWELL_MS earlier.
      if (srcActual == SRC_UTILITY) cebSince = now;
      inChangeover = false;

      // The transfer is COMMITTED here, so this is where it is
      // counted and persisted -- one NVS write per transfer, never
      // on a timer and never from the control loop.
      relayOps++;
      SrcReason why = srcLastReason;
      sourceSave(srcActual, why);

      // Transfer-rate diagnostic. Counting only: it logs and pins
      // the EXISTING dwell to its maximum, and introduces no new
      // threshold into any decision.
      xferTimes[xferHead] = now;
      xferHead = (uint8_t)((xferHead + 1) % XFER_BURST_N);
      uint32_t oldest = xferTimes[xferHead];
      xferBurst = oldest && (uint32_t)(now - oldest) < XFER_BURST_WINDOW_MS;
      if (xferBurst)
        Serial.printf("[relay] WARNING %d transfers inside %lum - holding dwell at max\n",
                      XFER_BURST_N, XFER_BURST_WINDOW_MS / 60000UL);

      Serial.printf("[relay] %s -> %s (%s) op #%lu\n",
                    srcName(srcTarget == SRC_UTILITY ? SRC_SOLAR : SRC_UTILITY),
                    srcName(srcActual), srcReason, (unsigned long)relayOps);
    }
    return;
  }

  Source want = decideSource();

  // SRC_NONE from decideSource() is "no opinion", not "isolate".
  // Leave the relays exactly where they are.
  if (want == SRC_NONE || want == srcActual) return;

  // The ONLY dwell bypass, and it is a genuine battery emergency:
  // a VALIDATED SoC at or below SOC_CRITICAL, held for
  // SRC_CRITICAL_HOLD_MS. A single bad frame can no longer claim to
  // be an emergency, and safety still outranks the dwell timer
  // (requirement 1.3).
  bool critical = pUrgent.hold(want == SRC_UTILITY && bmsFresh() &&
                               socStableVal >= 0 && socStableVal <= SOC_CRITICAL,
                               SRC_CRITICAL_HOLD_MS, now);
  // The very first command after boot is not a re-transition, so it
  // is not subject to a dwell that has never started.
  bool urgent = critical || !srcEverSet;

  if (!urgent && (uint32_t)(now - srcSince) < SOURCE_MIN_DWELL_MS) {
    srcLogReject(now, "minimum source dwell has not elapsed");
    return;
  }

  // Requirement 1.12: log every ACTUAL transition with its reason
  // and the numbers behind it. Nothing is logged when nothing moves.
  // Classify the reason once, for the NVS record and the log.
  srcLastReason = manualSrc != SRC_NONE            ? SR_MANUAL
                : critical                          ? SR_CRITICAL
                : want == SRC_UTILITY && bmsLost()  ? SR_BMS_LOST
                : want == SRC_UTILITY               ? SR_SOC_LOW
                : socStableVal >= CEB_EARLY_RELEASE_SOC ? SR_RECOVERED
                                                    : SR_DEADLINE;

  Serial.printf("[src] %s -> %s | %s | soc=%d%% trend=%s pv=%.0fW load=%.0fW%s\n",
                srcName(srcActual), srcName(want), srcReason,
                socStableVal, socTrendName(), pvFilt, loadFilt,
                critical ? " [CRITICAL, dwell bypassed]" : "");

  setSourceRelays(SRC_NONE);            // break before make
  srcActual = SRC_NONE;
  srcTarget = want;
  deadUntil = now + RELAY_DEAD_TIME_MS;
  inChangeover = true;
  srcEverSet = true;
  pUrgent.reset();
}

static void utilityAccounting() {
  static uint32_t last = 0;
  static uint32_t carryMs = 0;
  uint32_t now = millis();
  if (last && srcActual == SRC_UTILITY) {
    carryMs += now - last;
    utilitySecToday += carryMs / 1000;
    carryMs %= 1000;
  }
  last = now;
}

// ============================================================
//  SECTION 13 - BUZZER  (passive, LEDC, fully non-blocking)
//
//  A melody is a list of {frequency, duration}. buzzerTick() walks
//  it on millis() and writes one LEDC register per step, so the
//  tone costs no CPU time and cannot delay relay or BLE work.
//  Frequency 0 is a rest; duration 0 ends the melody.
//
//  Split in two on purpose:
//    protectionUpdate()  policy, 250 ms control tick
//    buzzerTick()        output, every loop pass (~20 ms)
// ============================================================
// Alarm: urgent triple beep, load has been disconnected.
static const Note MELODY_ALARM[] = {
  {1568, 120 }, {   0,  80 },
  {1568, 120 }, {   0,  80 },
  {1568, 120 }, {   0,   0 },
};

// Emergency: a two-tone siren, deliberately NOTHING like the
// three-beep alarm above. Different rhythm, different pitch
// contour, so "battery is being eaten alive" cannot be confused
// with "load has been shed".
// Night low-pack warning (config.h 8r). Three short mid-pitch
// chirps: brief enough not to be punishing on a 10-minute repeat,
// and rhythmically nothing like the emergency's two-tone siren.
static const Note MELODY_NIGHT[] = {
  {1760, 90}, {0, 70}, {1760, 90}, {0, 70}, {1760, 90}, {0, 0},
};

static const Note MELODY_EMERG[] = {
  {2093, 170 }, {1568, 170 },
  {2093, 170 }, {1568, 170 },
  {2093, 170 }, {1568, 170 },
  {   0, 200 }, {   0,   0 },
};

// Ascending C5, E5, G5 and C6 with a longer finish.
static const Note MELODY_FULL[] = {
  { 523, 100 }, { 0, 50 }, { 659, 100 }, { 0, 50 },
  { 784, 140 }, { 0, 60 }, {1047, 300 }, { 0,  0 },
};

static bool fullCelebrating = false;
static uint32_t fullCelebrationStart = 0;
static uint32_t lastFullMelody = 0;

static const Note* melody     = nullptr;
static uint8_t     melodyLen  = 0;
static uint8_t     melodyIdx  = 0;
static uint32_t    noteUntil  = 0;
static uint32_t    lastMelody = 0;

static void buzzerOutput(uint16_t freq) {
  if (BUZZER_PIN < 0) return;
  if (freq == 0) {
    ledcWriteTone(BUZZER_PIN, 0);
  } else {
    // ledcWriteTone(pin, freq) forces 10-bit PWM for nonzero tones.
    if (ledcChangeFrequency(BUZZER_PIN, freq, BUZZER_LEDC_RES)) {
      ledcWrite(BUZZER_PIN, BUZZER_DUTY);
    } else {
      ledcWrite(BUZZER_PIN, 0);
    }
  }
}

static void melodyStart(const Note* m, uint8_t len) {
  melody    = m;
  melodyLen = len;
  melodyIdx = 0;
  noteUntil = millis();
}

static void fullBatteryUpdate(const BmsData& b) {
  static int previousSoc = -1;
  static bool armed = false;

  // A rejected reading can leave socStableVal holding an older value.
  // Only use a fresh snapshot that agrees with the validator.
  uint32_t now = millis();
  if (!bmsSnapshotFresh(b) || socStableVal < SOC_VALID_MIN || b.soc != socStableVal) return;

  if (previousSoc < 0) {
    armed = socStableVal < 100;
  } else if (socStableVal < FULL_BATTERY_REARM_SOC) {
    armed = true;
  } else if (armed && previousSoc < 100 && socStableVal == 100) {
    armed = false;
    fullCelebrating = true;
    fullCelebrationStart = now;
    lastFullMelody = now - FULL_BATTERY_MELODY_REPEAT_MS;
  }
  previousSoc = socStableVal;
}

static uint32_t buzzerPeriod(BuzzTone tone) {
  switch (tone) {
    case BUZZ_EMERG: return BUZZER_EMERG_PERIOD_MS;
    case BUZZ_NIGHT: return NIGHT_ALARM_REPEAT_MS;
    case BUZZ_ALARM: return BUZZER_ALARM_PERIOD_MS;
    default:         return 0;
  }
}

// The relay and night display keep their own latches. All audible
// protection alerts require a fresh measurement of actual discharge.
static void protectionUpdate(const BmsData& b) {
  const int soc = socStableVal;
  const bool haveSoc = bmsSnapshotFresh(b) && soc >= 0;
  const bool packDischarging = haveSoc && isfinite(b.packW) &&
                               b.packW <= -BUZZER_DISCHARGE_MIN_W &&
                               isfinite(b.packI) && b.packI < -CURRENT_DEADBAND;

  // PART D. The ONLY automatic load trip. No time of day, no
  // schedule, no mode: it applies in normal operation and in travel
  // mode alike, and it overrides both.
  //
  // This is the deep case -- the pack has drained, CEB engaged long
  // ago at 18%, but the utility ITSELF is absent, so the inverter is
  // carrying the house off a nearly flat battery. Shedding the
  // discretionary circuit is the last thing left to do.
  if (haveSoc && loadCut) {
    if (soc >= LOAD_CUT_SOC + LOAD_CUT_HYST) {
      loadCut = false;
      Serial.printf("[prot] SoC %d%%, load restored (above %d%%)\n",
                    soc, LOAD_CUT_SOC + LOAD_CUT_HYST);
    }
  } else if (haveSoc && soc <= LOAD_CUT_SOC) {
    loadCut = true;
    Serial.printf("[prot] SoC %d%%, LOAD SHED (at or below %d%%)\n", soc, LOAD_CUT_SOC);
  }

  // ---- emergency: the pack is being drained while critically low ----
  //
  // The scenario: the grid fails overnight while the controller
  // believes CEB is carrying the house. Nobody notices, and the
  // inverter keeps eating an already-flat battery.
  //
  // The trigger is DISCHARGE, not relay position, and that is a
  // deliberate choice. Gating on "srcActual != SRC_UTILITY" would
  // have missed the exact failure this exists for -- in that case
  // the relay IS commanded to CEB, it is the grid behind it that
  // is gone. Actual discharge current is direct evidence that the
  // battery is being consumed, whatever the relay believes, and it
  // is equally good at NOT firing when CEB genuinely has the house
  // (then the pack simply is not discharging).
  if (emergAlarm) {
    // re-arm only once the pack is genuinely out of danger
    if (soc >= SOC_EMERGENCY + SOC_ALARM_HYST || !packDischarging) {
      emergAlarm = false;
      Serial.printf("[prot] emergency cleared (soc %d%%, %s)\n",
                    soc, packDischarging ? "still on pack" : "discharge stopped or BMS data unavailable");
    }
  } else if (soc <= SOC_EMERGENCY && packDischarging) {
    emergAlarm = true;
    Serial.printf("[prot] EMERGENCY: soc %d%% and the pack is supplying %.0f W\n",
                  soc, -b.packW);
  }

  // ---- PART D: the 23:00 low-pack alarm ------------------------
  //
  // DISPLAY AND BUZZER ONLY. Nothing below is read by decideSource()
  // or by any relay path; it sets nightAlarm and nothing else.
  //
  // Arms once per calendar day at NIGHT_CHECK_HOUR if the VALIDATED
  // SoC is under the threshold, and clears on any of: the pack
  // recovering past the hysteresis band, an acknowledge from the
  // dashboard, or NIGHT_ALARM_END_HOUR.
  if (nightAlarm && nightAcked) {
    nightAlarm = false;
    Serial.println("[night] acknowledged from the dashboard");
  }
  {
    struct tm t;
    if (localNow(&t)) {
      int32_t today = dateStamp(nowEpoch());
      int nowMin = t.tm_hour * 60 + t.tm_min;
      int armMin = NIGHT_CHECK_HOUR * 60 + NIGHT_CHECK_MIN;
      int endMin = NIGHT_ALARM_END_HOUR * 60;
      // The window wraps midnight, so "inside" is >= arm OR < end.
      bool inWindow = (nowMin >= armMin) || (nowMin < endMin);

      if (nightAlarm) {
        if (!inWindow) {
          nightAlarm = false;
          Serial.println("[night] window closed, alarm cleared");
        } else if (haveSoc && soc >= NIGHT_SOC_WARN + NIGHT_SOC_HYST) {
          nightAlarm = false;
          Serial.printf("[night] pack recovered to %d%%, alarm cleared\n", soc);
        }
      } else if (haveSoc && inWindow && nowMin >= armMin && nightArmDay != today &&
                 !nightAcked && soc < NIGHT_SOC_WARN) {
        nightAlarm  = true;
        nightArmDay = today;
        Serial.printf("[night] %02d:%02d pack at %d%% (below %d%%) - TURN OFF INVERTER\n",
                      t.tm_hour, t.tm_min, soc, NIGHT_SOC_WARN);
      }
      // A new day re-arms the acknowledge.
      if (nowMin >= endMin && nowMin < armMin) nightAcked = false;
    }
  }

  BuzzTone want = BUZZ_SILENT;
  if (packDischarging) {
    if (emergAlarm)      want = BUZZ_EMERG;
    else if (loadCut)    want = BUZZ_ALARM;
    else if (nightAlarm) want = BUZZ_NIGHT;
  }

  if (want != buzzMode) {
    melody = nullptr;
    buzzerOutput(0);
    buzzMode = want;
    lastMelody = millis() - buzzerPeriod(want);
    Serial.printf("[buzz] mode=%u, soc=%d%%, pack=%.1f W / %.2f A\n",
                  (unsigned)want, soc, b.packW, b.packI);
  }
}

// ---- output: runs on every loop pass (~20 ms) ----
//
// Only touches the melody cursor and one LEDC register. Kept off
// the 250 ms tick because the shortest note is 70 ms and coarser
// quantisation would wreck the rhythm.
static void buzzerTick() {
  uint32_t now = millis();

  if (fullCelebrating && now - fullCelebrationStart >= FULL_BATTERY_CELEBRATION_MS) {
    fullCelebrating = false;
  }
  if (melody == MELODY_FULL && (!fullCelebrating || buzzMode != BUZZ_SILENT)) {
    melody = nullptr;
    buzzerOutput(0);
  }

  // start the next repetition when the gap has elapsed
  if (buzzMode != BUZZ_SILENT && !melody) {
    if (now - lastMelody >= buzzerPeriod(buzzMode)) {
      if (buzzMode == BUZZ_EMERG)
        melodyStart(MELODY_EMERG, sizeof(MELODY_EMERG) / sizeof(Note));
      else if (buzzMode == BUZZ_NIGHT)
        melodyStart(MELODY_NIGHT, sizeof(MELODY_NIGHT) / sizeof(Note));
      else if (buzzMode == BUZZ_ALARM)
        melodyStart(MELODY_ALARM, sizeof(MELODY_ALARM) / sizeof(Note));
      lastMelody = now;
    }
  } else if (buzzMode == BUZZ_SILENT && !melody && fullCelebrating &&
             now - lastFullMelody >= FULL_BATTERY_MELODY_REPEAT_MS) {
    melodyStart(MELODY_FULL, sizeof(MELODY_FULL) / sizeof(Note));
    lastFullMelody = now;
  }

  // advance one step at a time, never waiting
  if (melody && (int32_t)(now - noteUntil) >= 0) {
    if (melodyIdx >= melodyLen) {
      melody = nullptr;
      buzzerOutput(0);
    } else {
      const Note& n = melody[melodyIdx++];
      buzzerOutput(n.freq);
      noteUntil = now + n.ms;
      if (n.ms == 0) { melody = nullptr; buzzerOutput(0); }
    }
  }
}

// ============================================================
//  SECTION 14 - LOAD RELAY + TRAVEL MODE
//
//  The load relay is NORMALLY CLOSED and travelTask() is its only
//  writer. Precedence, highest first:
//
//    1. LOAD_CUT_SOC  the one automatic trip, both modes
//    2. travel lights       18:15-23:30 or temporary PIR hold while closed
//    3. LIGHT_ON / OFF      the dashboard override
//    4. LIGHT_AUTO          normal mode: lights simply available
//
//  Travel mode controls the LIGHTS ONLY. It cannot reach the source
//  state machine: nothing in this section writes srcActual, cebOn,
//  manualSrc or either source relay pin.
// ============================================================
// ---- load / lights policy (config.h 8n) --------------------------
//
// INPUTS to travelTask(), which remains the only writer of
// RELAY_LOAD_PIN. Nothing here touches the source state machine.
//
// PART C removed the normal-mode schedule entirely: the cached
// sunset lookup, the fixed fallback time and the 23:00 off-time are
// all gone. Someone is home in normal mode and can reach a switch.
// Scheduling now exists only in travel mode.

// Travel-mode window, RTC only. No WiFi, no Firebase, no forecast --
// the whole point is that it keeps running when nobody is there.
int travelLightsOnMinute()  { return TRAVEL_LIGHTS_ON_H  * 60 + TRAVEL_LIGHTS_ON_M; }
int travelLightsOffMinute() { return TRAVEL_LIGHTS_OFF_H * 60 + TRAVEL_LIGHTS_OFF_M; }

static bool travelWindow(const struct tm& tmv) {
  int nowMin = tmv.tm_hour * 60 + tmv.tm_min;
  int on = travelLightsOnMinute(), off = travelLightsOffMinute();
  if (on <= off) return nowMin >= on && nowMin < off;
  return nowMin >= on || nowMin < off;          // window crosses midnight
}

const char* lightModeName() {
  return lightMode == LIGHT_ON ? "on" : lightMode == LIGHT_OFF ? "off" : "auto";
}

// Runtime accounting, mirroring utilityAccounting() exactly. Kept
// separate so that function stays byte-for-byte what it was.
static void lightsAccounting() {
  static uint32_t last = 0;
  static uint32_t carryMs = 0;
  uint32_t now = millis();
  if (last && lightOn) {
    carryMs += now - last;
    lightSecToday += carryMs / 1000;
    carryMs %= 1000;
  }
  last = now;
}

// Travel-mode runtime, same shape, persisted beside the lights one.
static void travelAccounting() {
  static uint32_t last = 0;
  static uint32_t carryMs = 0;
  uint32_t now = millis();
  if (last && travelMode) {
    carryMs += now - last;
    travelSecToday += carryMs / 1000;
    carryMs %= 1000;
  }
  last = now;
}

// The debounced switch read, factored out so setup() can use the
// same code path and come up in the right mode from the first
// second -- no transient, no lights flicker.
//
// GPIO32, INPUT_PULLUP, switch to GND. CLOSED (LOW) = travel ON.
static bool travelSwitchClosed() {
  int raw = digitalRead(TRAVEL_SWITCH_PIN);
#if TRAVEL_SWITCH_ACTIVE_LOW
  return raw == LOW;
#else
  return raw == HIGH;
#endif
}

// ---- Patch 8: remote override state, persisted so a restart resumes ----
// Written only on an event (a switch edge, a command, an expiry), never
// periodically, so the NVS cost is a handful of writes a day.
static void houseSave() {
  prefs.putUChar("htm", travelMode ? 1 : 0);
  prefs.putString("hses", travelSession);
  prefs.putUChar("hov", travelOverride);
  prefs.putLong64("hou", travelOverrideUntil);
  prefs.putString("hcid", houseCmdId);
  prefs.putString("hcst", houseCmdStatus);
}

static void houseNewSession(const char* why) {
  snprintf(travelSession, sizeof(travelSession), "%08lx%08lx",
           (unsigned long)esp_random(), (unsigned long)esp_random());
  travelOverride = 0;
  travelOverrideUntil = 0;
  Serial.printf("[house] new travel session (%s)\n", why);
}

// setup(), after the travel switch has been read. The same session and
// any override still in force survive a restart; a switch that moved
// while the board was off starts a fresh session (old web requests die).
static void houseLoad(bool nvsOk) {
  if (nvsOk) {
    const uint8_t savedTravel = prefs.getUChar("htm", 255);
    prefs.getString("hses", travelSession, sizeof(travelSession));
    travelOverride = prefs.getUChar("hov", 0);
    travelOverrideUntil = prefs.getLong64("hou", 0);
    prefs.getString("hcid", houseCmdId, sizeof(houseCmdId));
    if (!prefs.getString("hcst", houseCmdStatus, sizeof(houseCmdStatus))) strlcpy(houseCmdStatus, "idle", sizeof(houseCmdStatus));
    if (travelOverride > 2) travelOverride = 0;
    const bool sessionOk = strlen(travelSession) == 16;
    if (!sessionOk || savedTravel != (travelMode ? 1 : 0)) {
      houseNewSession(!sessionOk ? "first boot" : "travel switch moved while powered off");
      houseSave();
    } else if (travelOverride) {
      Serial.printf("[house] resumed: lights %s override until epoch %lld\n",
                    travelOverride == 1 ? "ON" : "OFF", (long long)travelOverrideUntil);
    }
  } else {
    houseNewSession("NVS unavailable");
  }
  houseCmdQ = xQueueCreate(1, sizeof(sp::HouseCommand));
}

// loopTask: one command from netTask, decided here by the relay's owner.
static void houseCommandTick(bool haveTime, const struct tm& tmv) {
  sp::HouseCommand c;
  if (!houseCmdQ || xQueueReceive(houseCmdQ, &c, 0) != pdTRUE) return;
  sp::HouseInputs in;
  in.travel   = travelMode;
  in.haveTime = haveTime && timeReady();
  in.bmsOk    = bmsFresh() && socStableVal >= 0;
  in.loadCut  = loadCut;
  in.nowMs    = (int64_t)nowEpoch() * 1000;
  in.session  = travelSession;
  in.lastId   = houseCmdId;
  in.maxAgeS  = HOUSE_COMMAND_MAX_AGE_S;
  const sp::HouseVerdict v = sp::houseDecide(c, in);
  if (v == sp::HV_DUPLICATE) return;                 // e.g. re-read after a restart
  if (v == sp::HV_APPLIED) {
    travelOverride = (uint8_t)c.mode;
    travelOverrideUntil = c.mode == 0 ? 0 :
      (int64_t)nowEpoch() + sp::houseSecondsToEvent(tmv.tm_hour * 60 + tmv.tm_min, tmv.tm_sec,
                                                     travelLightsOnMinute(), travelLightsOffMinute());
  }
  strlcpy(houseCmdId, c.id, sizeof(houseCmdId));
  strlcpy(houseCmdStatus, sp::houseVerdictText(v), sizeof(houseCmdStatus));
  houseSave();
  livePushSoon = true;
  Serial.printf("[house] web command %s: %s -> %s\n", c.id,
                c.mode == 1 ? "lights ON" : c.mode == 2 ? "lights OFF" : "back to schedule",
                houseCmdStatus);
}

static void travelTask(bool initialiseRelay) {
  if (initialiseRelay) {
    if (RELAY_LOAD_PIN >= 0) {
      // DE-energised, before and after the driver is enabled. On this
      // normally-closed contact that means the lights come up ON and
      // the coil is never pulsed -- the level is written into the
      // latch first, so enabling the output cannot produce an edge.
      relayCoil(RELAY_LOAD_PIN, false);
      pinMode(RELAY_LOAD_PIN, OUTPUT);
      relayCoil(RELAY_LOAD_PIN, false);
      lightOn = true;                  // the contact state we just made
    }
    return;
  }

  // ---- PART E: the physical switch is the ONLY way in or out ----
  static int lastRaw = -1;
  static uint32_t lastEdge = 0;
  int raw = digitalRead(TRAVEL_SWITCH_PIN);
  if (raw != lastRaw) { lastRaw = raw; lastEdge = millis(); }
  else if (millis() - lastEdge > TRAVEL_DEBOUNCE_MS) {
    bool closed = travelSwitchClosed();
    if (closed != travelMode) {
      struct tm t;
      bool ht = localNow(&t);
      if (closed) {
        // Remember what the occupant had chosen, so leaving travel
        // mode puts them back where they were rather than on AUTO.
        lightModeBeforeTravel = lightMode;
      } else {
        lightMode = lightModeBeforeTravel;
      }
      portENTER_CRITICAL(&pirMux);
      travelMode = closed;
      if (!closed) pirActive = false;
      portEXIT_CRITICAL(&pirMux);
      // Patch 8: every switch edge ends any web override and starts a new
      // session, so a request made for the old one can never apply.
      houseNewSession(closed ? "travel mode ON" : "travel mode OFF");
      houseSave();
      // Patch 7: travel mode no longer pokes Wi-Fi. NetSupervisor watches
      // the link continuously, so there is nothing to ask for here.
      Serial.printf("[travel] %s at %02d:%02d%s\n",
                    travelMode ? "ON - lights follow the evening schedule"
                               : "OFF - manual control restored",
                    ht ? t.tm_hour : 0, ht ? t.tm_min : 0,
                    travelMode ? "" : (lightMode == LIGHT_ON ? " (was ON)"
                                     : lightMode == LIGHT_OFF ? " (was OFF)" : " (was AUTO)"));
    }
  }

  struct tm tmv;
  bool haveTime = localNow(&tmv);

  // Patch 8: a web override ends at the next scheduled event.
  if (travelOverride && haveTime && timeReady() && (int64_t)nowEpoch() >= travelOverrideUntil) {
    travelOverride = 0;
    travelOverrideUntil = 0;
    houseSave();
    livePushSoon = true;
    Serial.println("[house] web override ended - travel schedule resumed");
  }
  houseCommandTick(haveTime, tmv);

  // Precedence, lowest first, so each guard below can only subtract.
  bool want;
  const char* why = "";
  if (travelMode) {
    portENTER_CRITICAL(&pirMux);
    if (pirActive && millis() - pirMotionMs >= PIR_LIGHT_HOLD_MS) pirActive = false;
    const bool pirHold = pirActive;
    portEXIT_CRITICAL(&pirMux);

    const bool scheduled = haveTime && travelWindow(tmv);
    // The override counts only with a valid clock (its end is a time).
    const int ovr = haveTime ? travelOverride : 0;
    want = sp::houseTravelWant(scheduled, pirHold, ovr, false);   // loadCut below
    if (pirHold && !scheduled) why = " (PIR hold)";
    if (ovr == 1) why = " (web app: ON until the next schedule change)";
    if (ovr == 2) why = " (web app: OFF until the next schedule change)";
    if (!haveTime && !pirHold) {
      why = " (travel mode, no valid clock)";
      static uint32_t lastGripe = 0;
      if (millis() - lastGripe > 60000UL) {
        lastGripe = millis();
        Serial.println("[travel] RTC not valid - schedule paused");
      }
    }
  } else if (lightMode == LIGHT_ON)  {
    want = true;
  } else if (lightMode == LIGHT_OFF) {
    want = false;
  } else {
    // PART D. Normal-mode AUTO is simply "available". There is no
    // evening on-time, no night off-time and no sunset rule any
    // more -- someone is home, and they have a switch.
    want = true;
  }

  // PART D. The one automatic trip, above everything including the
  // travel schedule and any manual selection.
  if (loadCut) { want = false; why = " (low-battery cutoff active)"; }

  if (want != lightOn) {
    lightOn = want;
    setLoad(lightOn);
    Serial.printf("[load] lights %s%s\n", lightOn ? "ON" : "OFF", why);
  }
}

// ============================================================
//  SECTION 14b - OLED  (SSD1306 128x64 over I2C, U8g2, optional)
//
//  THE REGION MAP (config.h 8i) IS THE WHOLE DESIGN.
//
//    Region A   x 0..107,   y 0..45    top content, the only part
//                                      that changes between screens
//    divider    y 46, x 0..107
//    Region B   x 0..107,   y 48..63   live power, always drawn
//    lane div   x 108, full height
//    Region C   x 110..127, y 0..63    arrow lane, always drawn,
//                                      never any text
//
//  WHAT WAS WRONG BEFORE, and why this is a rewrite rather than a
//  nudge:
//
//    * The SoC number was drawn from a hand-rolled seven-segment
//      routine at a fixed y, so it sat high and could not be
//      centred against a real font metric.
//    * The percent sign was three rectangles and a diagonal. It
//      looked broken because it was.
//    * The divider sat at y=49 with the digits ending at y=45 --
//      four pixels of clearance, which on glass reads as touching.
//    * The bottom row started at y=53 in a 13 px strip, hard
//      against the bottom edge.
//    * Adafruit_GFX's 5x7 face renders 'W' as a narrow glyph that
//      genuinely does read as 'U' at size 1.
//    * The arrow shuttled two pixels. That is not an animation.
//
//  All six are properties of the drawing layer, so the drawing
//  layer is what changed. Nothing outside this section moved: the
//  values displayed still come from bmsGet(), socStableVal,
//  srcActual and the section 11b/11c weather module, and this file
//  computes no power, no SoC and no source of its own.
//
//  FAILURE POLICY, unchanged: a missing or failed panel sets
//  oledOk = false and every later call becomes a no-op. Nothing
//  here can stall the control loop, the relays, BLE or the
//  watchdog.
// ============================================================
static U8G2_SSD1306_128X64_NONAME_F_HW_I2C
       u8g2(U8G2_R0, /* reset= */ U8X8_PIN_NONE);
static bool oledOk = false;

// ---- fonts ------------------------------------------------------
//
// Chosen for legibility at arm's length on a 0.96" panel, and
// checked against the real font metrics rather than by eye:
//
//   logisoso38_tn   38 px ascent, 24 px per digit. DIGITS ONLY,
//                   which is exactly what the SoC screen needs and
//                   is why it costs under a kilobyte instead of 5.
//   logisoso32_tn   32 px ascent. The narrower fallback, used only
//                   if a three-digit reading will not fit.
//   profont17_mr    11 px ascent. Carries a clean, unclipped '%'.
//   fub20_tf        20 px ascent. A different family from the SoC
//                   face, so the source word does not read as more
//                   digits.
//   profont12_tf    8 px ascent, 6 px advance. Its 'W' is a proper
//                   four-stroke W -- this is the font that fixes
//                   the "W looks like U" complaint.
//   profont10_tf    6 px ascent, 5 px advance. Used only where a
//                   line would otherwise overrun region A.
#define FONT_SOC     u8g2_font_logisoso38_tn
#define FONT_SOC_SM  u8g2_font_logisoso32_tn
#define FONT_PCT     u8g2_font_profont17_mr
#define FONT_SRC     u8g2_font_fub20_tf
#define FONT_TXT     u8g2_font_profont12_tf
#define FONT_SMALL   u8g2_font_profont10_tf

// ---- 28x28 weather icons, XBM ----------------------------------
//
// XBM is LSB-first per byte with rows padded to whole bytes, which
// is the opposite bit order to Adafruit_GFX's drawBitmap -- the old
// 32x32 tables could not be reused and were regenerated rather than
// byte-swapped by hand.
static const unsigned char WX28_SUN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00,
  0x00, 0xC0, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x60, 0xC0, 0x80, 0x01,
  0xE0, 0xC0, 0xC0, 0x01, 0xC0, 0x41, 0xE0, 0x00, 0x80, 0xFB, 0x73, 0x00,
  0x00, 0xFF, 0x37, 0x00, 0x00, 0xFE, 0x0F, 0x00, 0x00, 0xFF, 0x1F, 0x00,
  0x00, 0xFF, 0x1F, 0x00, 0x00, 0xFF, 0x1F, 0x00, 0xFE, 0xFF, 0xBF, 0x0F,
  0x7E, 0xFF, 0x9F, 0x0F, 0x00, 0xFF, 0x1F, 0x00, 0x00, 0xFF, 0x1F, 0x00,
  0x00, 0xFE, 0x0F, 0x00, 0x00, 0xFC, 0x07, 0x00, 0x00, 0xFB, 0x33, 0x00,
  0x80, 0x03, 0x70, 0x00, 0xC0, 0x01, 0xE0, 0x00, 0xE0, 0xC0, 0xC0, 0x01,
  0x60, 0xC0, 0x80, 0x01, 0x00, 0xC0, 0x00, 0x00, 0x00, 0xC0, 0x00, 0x00,
  0x00, 0xC0, 0x00, 0x00
};
static const unsigned char WX28_PARTLY[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x80, 0x0F, 0x00, 0x00, 0xC0, 0x1F, 0x00, 0x00, 0xC0, 0x1F, 0x00, 0x00,
  0xE0, 0x3F, 0x00, 0x00, 0xC0, 0x1F, 0x00, 0x00, 0xC0, 0x1F, 0x00, 0x00,
  0x80, 0x8F, 0x3F, 0x00, 0x00, 0xC6, 0x7F, 0x00, 0x80, 0xFF, 0xFF, 0x00,
  0xC0, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x01,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0x00, 0xF8, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX28_CLOUD[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0xC0, 0x7F, 0x00,
  0x80, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x00,
  0xC0, 0xFF, 0xFF, 0x01, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0x00, 0xF8, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX28_FOG[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0xFF, 0xFF, 0x03,
  0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03, 0x00, 0x00, 0x00, 0x00,
  0xC0, 0xFF, 0x7F, 0x00, 0xC0, 0xFF, 0x7F, 0x00, 0xC0, 0xFF, 0x7F, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFC, 0xFF, 0xFF, 0x07,
  0xFC, 0xFF, 0xFF, 0x07, 0xFC, 0xFF, 0xFF, 0x07, 0x00, 0x00, 0x00, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0xFF, 0xFF, 0x01,
  0xF8, 0xFF, 0xFF, 0x01, 0xF8, 0xFF, 0xFF, 0x01, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX28_RAIN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x3F, 0x00, 0x00, 0xC0, 0x7F, 0x00,
  0x80, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x00,
  0xC0, 0xFF, 0xFF, 0x01, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0x00, 0xF8, 0x03, 0x00, 0x00, 0xC3, 0x30, 0x00,
  0x00, 0xC3, 0x30, 0x00, 0x80, 0xE3, 0x38, 0x00, 0x80, 0xE3, 0x38, 0x00,
  0x80, 0x61, 0x18, 0x00, 0xC0, 0x71, 0x1C, 0x00, 0xC0, 0x71, 0x1C, 0x00,
  0xC0, 0x30, 0x0C, 0x00
};
static const unsigned char WX28_HEAVYRAIN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x7F, 0x00, 0x00, 0x80, 0xFF, 0x00,
  0xC0, 0xDF, 0xFF, 0x01, 0xE0, 0xFF, 0xFF, 0x03, 0xF0, 0xFF, 0xFF, 0x03,
  0xF0, 0xFF, 0xFF, 0x03, 0xF0, 0xFF, 0xFF, 0x07, 0xF8, 0xFF, 0xFF, 0x03,
  0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03,
  0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03,
  0x00, 0xF8, 0x03, 0x00, 0x00, 0x40, 0x00, 0x00, 0x60, 0x8C, 0x31, 0x06,
  0x70, 0xCC, 0x31, 0x07, 0x70, 0xCE, 0x39, 0x07, 0x30, 0xC6, 0x18, 0x03,
  0x38, 0xE7, 0x9C, 0x03, 0x38, 0xE7, 0x9C, 0x03, 0x9C, 0x73, 0xCE, 0x01,
  0x9C, 0x73, 0xCE, 0x01
};
static const unsigned char WX28_STORM[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x80, 0x3F, 0x00, 0x00, 0xC0, 0x7F, 0x00, 0x80, 0xFF, 0xFF, 0x00,
  0xC0, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x00, 0xC0, 0xFF, 0xFF, 0x01,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00, 0xE0, 0xFF, 0xFF, 0x00,
  0x00, 0xF8, 0x0F, 0x00, 0x00, 0xC0, 0x03, 0x00, 0x00, 0xC0, 0x0F, 0x00,
  0x00, 0xE0, 0x0F, 0x00, 0x00, 0xF0, 0x07, 0x00, 0x00, 0xF8, 0x03, 0x00,
  0x00, 0xF8, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX28_LOWSUN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0xF8, 0x03, 0x00, 0x00, 0xBC, 0x07, 0x00,
  0x00, 0x0E, 0x0E, 0x00, 0x00, 0x06, 0x0C, 0x00, 0x00, 0x06, 0x0C, 0x00,
  0x00, 0x03, 0x18, 0x00, 0x00, 0x06, 0x7F, 0x00, 0x00, 0x86, 0xFF, 0x00,
  0xC0, 0xDF, 0xFF, 0x01, 0xE0, 0xFF, 0xFF, 0x03, 0xF0, 0xFF, 0xFF, 0x03,
  0xF0, 0xFF, 0xFF, 0x03, 0xF0, 0xFF, 0xFF, 0x07, 0xF8, 0xFF, 0xFF, 0x03,
  0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03,
  0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03, 0xF8, 0xFF, 0xFF, 0x03,
  0x00, 0xF8, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00
};

// The same eight icons at 24x24, for the outlook screen, which has
// to leave room for a label above and two text lines beside it.
static const unsigned char WX24_SUN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x30, 0x00, 0x00, 0x30, 0x00, 0x00, 0x30, 0x00,
  0x30, 0x30, 0x30, 0x70, 0x30, 0x38, 0xE0, 0x10, 0x1C, 0xC0, 0xFE, 0x0C,
  0x00, 0xFF, 0x01, 0x80, 0xFF, 0x03, 0x80, 0xFF, 0x03, 0x80, 0xFF, 0x03,
  0xFE, 0xFF, 0xF7, 0xBE, 0xFF, 0xF3, 0x80, 0xFF, 0x03, 0x80, 0xFF, 0x03,
  0x00, 0xFF, 0x01, 0x00, 0xFE, 0x00, 0xC0, 0x00, 0x0C, 0xE0, 0x00, 0x1C,
  0x70, 0x30, 0x38, 0x30, 0x30, 0x30, 0x00, 0x30, 0x00, 0x00, 0x30, 0x00
};
static const unsigned char WX24_PARTLY[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0xE0, 0x03, 0x00, 0xE0, 0x03, 0x00, 0xF0, 0x07, 0x00,
  0xE0, 0x03, 0x00, 0xE0, 0x03, 0x00, 0x80, 0xF1, 0x07, 0xC0, 0xFF, 0x0F,
  0xE0, 0xFF, 0x0F, 0xE0, 0xFF, 0x0F, 0xF0, 0xFF, 0x1F, 0xF0, 0xFF, 0x0F,
  0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX24_CLOUD[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0xF0, 0x07, 0xC0, 0xFF, 0x0F, 0xE0, 0xFF, 0x0F, 0xE0, 0xFF, 0x0F,
  0xF0, 0xFF, 0x1F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F,
  0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX24_FOG[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F, 0x00, 0x00, 0x00,
  0xE0, 0xFF, 0x07, 0xE0, 0xFF, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0xFE, 0xFF, 0x7F, 0xFE, 0xFF, 0x7F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0xFC, 0xFF, 0x1F, 0xFC, 0xFF, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX24_RAIN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x07,
  0xC0, 0xFF, 0x0F, 0xE0, 0xFF, 0x0F, 0xE0, 0xFF, 0x0F, 0xF0, 0xFF, 0x1F,
  0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F,
  0xF0, 0xFF, 0x0F, 0x80, 0x31, 0x06, 0xC0, 0x31, 0x06, 0xC0, 0x39, 0x07,
  0xC0, 0x38, 0x07, 0xC0, 0x18, 0x03, 0xE0, 0x1C, 0x03, 0xE0, 0x1C, 0x03
};
static const unsigned char WX24_HEAVYRAIN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0xE0, 0x0F, 0x00, 0xF0, 0x1F, 0xF0, 0xFF, 0x3F, 0xF8, 0xFF, 0x3F,
  0xF8, 0xFF, 0x3F, 0xF8, 0xFF, 0x7F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F,
  0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F,
  0x00, 0x10, 0x00, 0x30, 0x67, 0x66, 0x30, 0x77, 0x66, 0x38, 0x73, 0x67,
  0xB8, 0x33, 0x77, 0x98, 0xBB, 0x33, 0x9C, 0x99, 0x3B, 0x9C, 0x99, 0x39
};
static const unsigned char WX24_STORM[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xF0, 0x07, 0xC0, 0xFF, 0x0F,
  0xE0, 0xFF, 0x0F, 0xE0, 0xFF, 0x0F, 0xF0, 0xFF, 0x1F, 0xF0, 0xFF, 0x0F,
  0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F, 0xF0, 0xFF, 0x0F,
  0x00, 0xF0, 0x00, 0x00, 0x30, 0x00, 0x00, 0xF8, 0x00, 0x00, 0xFC, 0x00,
  0x00, 0x7E, 0x00, 0x00, 0x3E, 0x00, 0x00, 0x18, 0x00, 0x00, 0x00, 0x00
};
static const unsigned char WX24_LOWSUN[] U8X8_PROGMEM = {
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x82, 0x00,
  0x00, 0x82, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
  0x00, 0xE0, 0x0F, 0x80, 0xF1, 0x1F, 0xF0, 0xFF, 0x3F, 0xF8, 0xFF, 0x3F,
  0xF8, 0xFF, 0x3F, 0xF8, 0xFF, 0x7F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F,
  0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F, 0xFC, 0xFF, 0x3F,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

static const unsigned char* wxBits24(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return WX24_SUN;
    case WC_PARTLY:    return WX24_PARTLY;
    case WC_CLOUDY:    return WX24_CLOUD;
    case WC_FOG:       return WX24_FOG;
    case WC_RAIN:      return WX24_RAIN;
    case WC_HEAVYRAIN: return WX24_HEAVYRAIN;
    case WC_STORM:     return WX24_STORM;
    default:           return WX24_CLOUD;
  }
}

static const unsigned char* wxBits28(WxCond c) {
  switch (c) {
    case WC_SUNNY:     return WX28_SUN;
    case WC_PARTLY:    return WX28_PARTLY;
    case WC_CLOUDY:    return WX28_CLOUD;
    case WC_FOG:       return WX28_FOG;
    case WC_RAIN:      return WX28_RAIN;
    case WC_HEAVYRAIN: return WX28_HEAVYRAIN;
    case WC_STORM:     return WX28_STORM;
    default:           return nullptr;
  }
}

static const unsigned char* pvBits28(WxIcon i) {
  switch (i) {
    case WI_SUNNY:  return WX28_SUN;
    case WI_PARTLY: return WX28_PARTLY;
    case WI_CLOUDY: return WX28_CLOUD;
    case WI_LOWSUN: return WX28_LOWSUN;
    default:        return nullptr;
  }
}

// ---- small drawing helpers -------------------------------------

// Centre a string in region A at the given baseline.
//
// If it does not fit, step down to the small face rather than let it
// run under the lane divider. Clamping x to OLED_A_X0 (what this used
// to do) hides an overflow at the left edge while still spilling out
// of the right -- silently wrong is worse than visibly smaller.
static void aCentre(const uint8_t* font, const char* s, int16_t baseline) {
  u8g2.setFont(font);
  int16_t w = (int16_t)u8g2.getStrWidth(s);
  if (w > OLED_A_W) {
    u8g2.setFont(FONT_TXT);
    w = (int16_t)u8g2.getStrWidth(s);
  }
  int16_t x = OLED_A_X0 + (OLED_A_W - w) / 2;
  if (x < OLED_A_X0) x = OLED_A_X0;
  u8g2.drawStr(x, baseline, s);
}

// Draw a string at x, dropping to a smaller face if the preferred
// one would run past OLED_A_X1 and into the arrow lane. Returns the
// width actually used.
//
// This exists because "STRONG SOLAR" at profont12 is 72 px and
// starts at x=42, which lands at 114 -- past a lane that is
// supposed to contain nothing but arrows. Clipping would hide the
// problem; measuring and stepping down fixes it.
static int16_t aFitted(int16_t x, int16_t baseline, const char* s) {
  u8g2.setFont(FONT_TXT);
  int16_t w = (int16_t)u8g2.getStrWidth(s);
  if (x + w > OLED_A_X1 + 1) {
    u8g2.setFont(FONT_SMALL);
    w = (int16_t)u8g2.getStrWidth(s);
  }
  u8g2.drawStr(x, baseline, s);
  return w;
}

// ---- region C: the arrow lane ----------------------------------
//
// Two arrows, OLED_ARROW_GAP apart, stepping OLED_ARROW_STEP px per
// frame and wrapping modulo OLED_ARROW_WRAP. Because the gap is
// exactly half the wrap, the lane always holds one arrow fully and
// one entering or leaving, so the flow never appears to stop and
// restart.
//
//   LOAD (house drawing from the pack)  arrows point UP, travel up
//   PV   (array charging the pack)      arrows point DOWN, travel down
static uint8_t oledArrowPos = 0;      // 0..OLED_ARROW_WRAP-1
static int8_t  oledArrowDir = 0;      // -1 up, +1 down, 0 idle

// One arrow with its TIP at y. Drawn even when partly off-panel:
// U8g2 clips, and that is what makes the wrap seamless.
static void oledArrowAt(int16_t y, bool up) {
  const int16_t cx = OLED_ARROW_CX;
  const int16_t hw = OLED_ARROW_HEAD_W / 2;
  const int16_t hh = OLED_ARROW_HEAD_H;
  const int16_t th = OLED_ARROW_TAIL_H;
  if (up) {
    u8g2.drawTriangle(cx, y, cx - hw, y + hh, cx + hw, y + hh);
    u8g2.drawBox(cx - 1, y + hh, 3, th);
  } else {
    u8g2.drawBox(cx - 1, y - hh - th, 3, th);
    u8g2.drawTriangle(cx, y, cx - hw, y - hh, cx + hw, y - hh);
  }
}

static void oledDrawLane(float watts, bool fresh) {
  bool idle = !fresh || (watts > -OLED_IDLE_W && watts < OLED_IDLE_W);
  if (idle) {
    // No flow: a static bar, so the lane still reads as "alive but
    // nothing moving" rather than as a dead pixel column.
    u8g2.drawBox(OLED_ARROW_CX - 4, 30, 9, 3);
    oledArrowDir = 0;
    return;
  }

  int8_t dir = watts < 0 ? -1 : +1;             // <0 discharging = LOAD = up
  if (dir != oledArrowDir) {
    oledArrowDir = dir;
    oledArrowPos = 0;                           // reset once on reversal
  }

  bool up = dir < 0;
  for (int k = 0; k < 2; k++) {
    int16_t p = (int16_t)((oledArrowPos + k * OLED_ARROW_GAP) % OLED_ARROW_WRAP);
    // Map the phase onto a tip position that starts fully off one
    // edge and ends fully off the other, so no arrow ever pops into
    // existence mid-lane.
    int16_t tip = up ? (int16_t)(OLED_HEIGHT + OLED_ARROW_H - p * (OLED_HEIGHT + 2 * OLED_ARROW_H) / OLED_ARROW_WRAP)
                     : (int16_t)(-OLED_ARROW_H + p * (OLED_HEIGHT + 2 * OLED_ARROW_H) / OLED_ARROW_WRAP);
    oledArrowAt(tip, up);
  }
}

// ---- region B: live power and current --------------------------

static void oledDrawPowerField(float value, float deadband, char unit,
                               int decimals, int16_t x, int16_t width, bool fresh) {
  char label[24];
  if (!fresh || !isfinite(value)) {
    snprintf(label, sizeof(label), "-- %c", unit);
  } else {
    float magnitude = fabsf(value);
    if (magnitude < deadband) magnitude = 0;
    snprintf(label, sizeof(label), "%.*f %c", magnitude == 0 ? 0 : decimals, magnitude, unit);
  }

  u8g2.setFont(FONT_TXT);
  int16_t textWidth = (int16_t)u8g2.getStrWidth(label);
  if (textWidth > width) {
    u8g2.setFont(FONT_SMALL);
    textWidth = (int16_t)u8g2.getStrWidth(label);
  }
  if (textWidth > width) {
    snprintf(label, sizeof(label), "%.1e %c", fabsf(value), unit);
    textWidth = (int16_t)u8g2.getStrWidth(label);
  }
  if (textWidth <= width) {
    u8g2.setClipWindow(x, OLED_B_Y0, x + width, OLED_B_Y1 + 1);
    u8g2.drawStr(x + (width - textWidth) / 2, OLED_B_BASELINE, label);
    u8g2.setMaxClipWindow();
  }
}

static void oledDrawPower(float watts, float amps, bool fresh) {
  u8g2.drawVLine(OLED_B_SEP_X, OLED_B_BASELINE - OLED_B_SEP_H + 1, OLED_B_SEP_H);
  oledDrawPowerField(watts, OLED_IDLE_W, 'W', 0, OLED_A_X0, OLED_B_SEP_X - OLED_A_X0, fresh);
  oledDrawPowerField(amps, OLED_B_IDLE_A, 'A', 1, OLED_B_SEP_X + 1,
                     OLED_LANE_DIVIDER_X - OLED_B_SEP_X - 1, fresh);
}

// ---- region A: top screens -------------------------------------

// SoC. Digits plus a percent sign, nothing else. The two are
// measured at runtime and centred as ONE block, so the pair is
// optically centred instead of the digits being centred and the
// percent hanging off the end; and both sit on the same baseline.
static void oledScreenSoc() {
  int soc = socStableVal;
  if (soc > 100) soc = 100;

  if (!bmsFresh() || soc < 0) {
    aCentre(FONT_SRC, "-- %", 36);              // never a stale number
    return;
  }

  // PART D. During the night alarm the percentage blinks at ~2 Hz
  // and the instruction sits under it. Same font, same geometry,
  // same top area -- only the visibility of the digits changes, and
  // the power row and arrow lane are untouched.
  if (nightAlarm) {
    bool on = ((millis() / NIGHT_BLINK_MS) & 1) == 0;
    if (on) {
      char d[6];
      snprintf(d, sizeof(d), "%d", soc);
      u8g2.setFont(FONT_PCT);
      const int16_t pw = (int16_t)u8g2.getStrWidth("%");
      u8g2.setFont(FONT_SOC_SM);
      int16_t dw = (int16_t)u8g2.getStrWidth(d);
      int16_t total = dw + OLED_SOC_GAP + pw;
      int16_t x = OLED_A_X0 + (OLED_A_W - total) / 2;
      if (x < OLED_A_X0) x = OLED_A_X0;
      u8g2.drawStr(x, 34, d);
      u8g2.setFont(FONT_PCT);
      u8g2.drawStr(x + dw + OLED_SOC_GAP, 34, "%");
    }
    u8g2.setFont(FONT_TXT);
    const char* m = "TURN OFF INVERTER";
    int16_t w = (int16_t)u8g2.getStrWidth(m);
    if (w > OLED_A_W) { u8g2.setFont(FONT_SMALL); w = (int16_t)u8g2.getStrWidth(m); }
    u8g2.drawStr(OLED_A_X0 + (OLED_A_W - w) / 2, 47, m);
    return;
  }

  char d[6];
  snprintf(d, sizeof(d), "%d", soc);

  u8g2.setFont(FONT_PCT);
  const int16_t pw = (int16_t)u8g2.getStrWidth("%");

  // Measure at the big face first; fall back to the narrower one
  // only if this particular reading will not fit. At the current
  // geometry "100" is 72 + 3 + 9 = 84 px inside a 110 px area, so
  // the fallback is a guard rather than a routine path -- but it
  // costs 600 bytes of flash and removes a whole class of "why is
  // the 1 clipped" bug if the area is ever narrowed.
  const uint8_t* face = FONT_SOC;
  u8g2.setFont(face);
  int16_t dw = (int16_t)u8g2.getStrWidth(d);
  if (dw + OLED_SOC_GAP + pw > OLED_A_W) {
    face = FONT_SOC_SM;
    u8g2.setFont(face);
    dw = (int16_t)u8g2.getStrWidth(d);
  }

  int16_t total = dw + OLED_SOC_GAP + pw;
  int16_t x = OLED_A_X0 + (OLED_A_W - total) / 2;
  if (x < OLED_A_X0) x = OLED_A_X0;

  u8g2.setFont(face);
  u8g2.drawStr(x, OLED_SOC_BASELINE, d);
  u8g2.setFont(FONT_PCT);
  u8g2.drawStr(x + dw + OLED_SOC_GAP, OLED_SOC_BASELINE, "%");
}

// Display CEB when the relay selects utility or a fresh power reading
// puts the pack in the same idle band as the arrow lane.
static void oledScreenTravel() {
  aCentre(FONT_SRC, "TRAVEL", 20);
  aCentre(FONT_SRC, "MODE", 39);
  aCentre(FONT_TXT, "ACTIVE", 49);
}

// Weather: 28x28 icon on the left, condition text on the right,
// split over two lines when it is two words.
static void oledScreenWx() {
  const unsigned char* bits;
  const char* l1;
  const char* l2 = nullptr;

  WxCond c = wxCondNow();
  if (c != WC_UNKNOWN) {
    bits = wxBits28(c);
    switch (c) {
      case WC_PARTLY:    l1 = "PARTLY"; l2 = "CLOUDY"; break;
      case WC_HEAVYRAIN: l1 = "HEAVY";  l2 = "RAIN";   break;
      case WC_STORM:     l1 = "STORM";                 break;
      case WC_SUNNY:     l1 = "SUNNY";                 break;
      case WC_CLOUDY:    l1 = "CLOUDY";                break;
      case WC_FOG:       l1 = "FOG";                   break;
      default:           l1 = "RAIN";                  break;
    }
  } else {
    WxIcon i = wxIconNow();
    bits = pvBits28(i);
    switch (i) {
      case WI_SUNNY:  l1 = "SUNNY";                break;
      case WI_PARTLY: l1 = "PARTLY"; l2 = "CLOUDY"; break;
      case WI_CLOUDY: l1 = "CLOUDY";               break;
      case WI_LOWSUN: l1 = "LOW";    l2 = "SOLAR";  break;
      default:        l1 = "--";                   break;
    }
  }

  // +2 px on every baseline against v1: the top area grew from 46 to
  // 50 px tall, and the content is re-centred in it rather than left
  // sitting high.
  if (bits) u8g2.drawXBMP(8, 11, 28, 28, bits);
  if (l2) {
    aFitted(44, 24, l1);
    aFitted(44, 38, l2);
  } else {
    aFitted(44, 32, l1);                         // one word: centred
  }
}

// Battery ETA. Two lines, big over small:
//
//     4h 20m          FULL
//      LEFT           15:40
//
// Every number comes from section 11e, which reads the same
// socStableVal and pvFilt/loadFilt the controller uses. Nothing is
// measured or recalculated here.
static void oledScreenEta() {
  EtaOut e = etaCompute();
  char l1[16], l2[12];

  switch (e.kind) {
    case ETA_FULL_NOW:
      snprintf(l1, sizeof(l1), "FULL");
      snprintf(l2, sizeof(l2), "NOW");
      break;
    case ETA_FULL:
      snprintf(l1, sizeof(l1), "FULL");
      snprintf(l2, sizeof(l2), "%02d:%02d", e.hh, e.mm);
      break;
    case ETA_EMPTY:
      if (e.hours > ETA_MAX_HOURS) {
        snprintf(l1, sizeof(l1), ">%dh", (int)ETA_MAX_HOURS);
      } else {
        // Clamped into a range the COMPILER can see, not just one we
        // know is true: without these bounds gcc must assume a full
        // int and warns that the field could overrun l1.
        int mins = (int)(e.hours * 60.0f + 0.5f);
        if (mins < 0) mins = 0;
        if (mins > ETA_MAX_HOURS * 60) mins = ETA_MAX_HOURS * 60;
        int hh = mins / 60, mm = mins % 60;
        if (hh > 99) hh = 99;
        if (mm > 59) mm = 59;
        // No space between the fields. "23h 59m" measures 109 px in
        // fub20 against a 108 px region A -- one pixel of overflow,
        // reachable any time the pack has more than ten hours left,
        // which overnight is most of the time. "23h59m" is 101 px and
        // keeps the large face in every case, which is worth more
        // than the space.
        if (hh > 0) snprintf(l1, sizeof(l1), "%dh%02dm", hh, mm);
        else        snprintf(l1, sizeof(l1), "%dm", mm);
      }
      snprintf(l2, sizeof(l2), "LEFT");
      break;
    default:
      // Below ETA_MIN_W, or no validated SoC. Say so rather than
      // dividing by a number that means nothing.
      snprintf(l1, sizeof(l1), "-- --");
      snprintf(l2, sizeof(l2), bmsFresh() ? "NO FLOW" : "NO DATA");
      break;
  }

  aCentre(FONT_SRC, l1, 28);
  u8g2.setFont(FONT_TXT);
  int16_t w = (int16_t)u8g2.getStrWidth(l2);
  u8g2.drawStr(OLED_A_X0 + (OLED_A_W - w) / 2, 44, l2);
}

// Tomorrow's outlook. Label, icon, condition, confidence.
//
//        TOMORROW
//   [icon]  MOSTLY SUN
//           GOOD SOLAR
//
// DISPLAY ONLY -- see the banner on section 11d. Nothing this
// screen shows has any bearing on what the relay does tonight.
static void oledScreenTom() {
  PredOut p = predTomorrow();

  u8g2.setFont(FONT_SMALL);
  int16_t w = (int16_t)u8g2.getStrWidth("TOMORROW");
  u8g2.drawStr(OLED_A_X0 + (OLED_A_W - w) / 2, 11, "TOMORROW");

  const unsigned char* bits = wxBits24((WxCond)p.cond);
  if (bits) u8g2.drawXBMP(10, 16, 24, 24, bits);

  // aFitted drops to the smaller face rather than letting a long
  // word such as "STRONG SOLAR" run into the arrow lane.
  aFitted(42, 32, predCondWord((WxCond)p.cond));
  aFitted(42, 44, predConfWord(p));
}

// ---- the rotation ----------------------------------------------
// OledScreen itself is declared in config.h; see the note there.
static OledScreen oledScreen = OS_SOC;
static uint32_t   oledUntil  = 0;
static uint32_t   oledNextFrame = 0;
static bool       oledFirst  = true;
static uint8_t    oledStep   = 0;     // index into the active cycle

// Normal cycles repeat SoC. Travel mode has its own shorter cycle.
static const OledScreen CYC_TRAVEL[] = { OS_SOC, OS_TRAVEL };
static const OledScreen CYC_DAY[]   = { OS_SOC, OS_WX, OS_SOC, OS_ETA };
static const OledScreen CYC_EVE[]   = { OS_SOC, OS_TOM, OS_SOC, OS_ETA };
static const OledScreen CYC_PLAIN[] = { OS_SOC, OS_ETA };

// Is the weather screen allowed right now? 06:00-14:00 local, and
// only when something can actually justify a label.
static bool oledWeatherDue() {
  struct tm tmv;
  if (!localNow(&tmv)) return false;
  if (tmv.tm_hour < OLED_WX_START_HOUR || tmv.tm_hour >= OLED_WX_END_HOUR) return false;
  return wxCondNow() != WC_UNKNOWN || wxIconNow() != WI_UNKNOWN;
}

// Is the outlook screen allowed? 18:00-23:59, and only when the
// history can actually produce a baseline.
static bool oledTomorrowDue() {
  struct tm tmv;
  if (!localNow(&tmv)) return false;
  if (tmv.tm_hour < OLED_TOM_START_HOUR || tmv.tm_hour >= OLED_TOM_END_HOUR) return false;
  return predTomorrow().ok;
}

static uint32_t oledScreenMs(OledScreen s) {
  switch (s) {
    case OS_TRAVEL: return OLED_TRAVEL_MS;
    case OS_WX:  return OLED_WX_MS;
    case OS_ETA: return OLED_ETA_MS;
    case OS_TOM: return OLED_TOM_MS;
    default:     return OLED_SOC_MS;
  }
}

// A screen with nothing to say is skipped rather than shown empty.
static bool oledScreenReady(OledScreen s) {
  if (s == OS_WX)  return oledWeatherDue();
  if (s == OS_TOM) return oledTomorrowDue();
  return true;                          // SoC, travel and ETA have a state
}

// Which cycle applies right now. Without a clock there is no window,
// so fall back to the plain one -- it contains only screens that do
// not depend on the time of day.
static void oledCycle(const OledScreen** out, uint8_t* n) {
  if (travelMode) {
    *out = CYC_TRAVEL;
    *n = sizeof(CYC_TRAVEL) / sizeof(CYC_TRAVEL[0]);
    return;
  }
  struct tm t;
  if (localNow(&t)) {
    int h = t.tm_hour;
    if (h >= OLED_WX_START_HOUR && h < OLED_WX_END_HOUR) {
      *out = CYC_DAY;   *n = sizeof(CYC_DAY) / sizeof(CYC_DAY[0]);   return;
    }
    if (h >= OLED_TOM_START_HOUR && h < OLED_TOM_END_HOUR) {
      *out = CYC_EVE;   *n = sizeof(CYC_EVE) / sizeof(CYC_EVE[0]);   return;
    }
  }
  *out = CYC_PLAIN; *n = sizeof(CYC_PLAIN) / sizeof(CYC_PLAIN[0]);
}

// Step to the next screen that has something to show. The cycle is
// re-read every advance, so crossing 14:00 or 18:00 takes effect at
// the next step rather than at the end of a cycle; oledStep is
// modulo'd against the NEW length so a shorter cycle cannot leave
// the index out of range.
static void oledAdvance(uint32_t now) {
  const OledScreen* cyc;
  uint8_t n;
  oledCycle(&cyc, &n);
  for (uint8_t tries = 0; tries < n; tries++) {
    oledStep = (uint8_t)((oledStep + 1) % n);
    OledScreen s = cyc[oledStep];
    if (oledScreenReady(s)) {
      oledScreen = s;
      oledUntil  = now + oledScreenMs(s);
      return;
    }
  }
  oledScreen = OS_SOC;                  // cannot happen: SoC is always ready
  oledUntil  = now + OLED_SOC_MS;
}

static void oledInit() {
#if OLED_ENABLE
  // Probe the address with Wire first. U8g2's begin() does not
  // report a missing panel, and the display must stay strictly
  // optional, so the detection has to happen here.
  Wire.begin(OLED_SDA_PIN, OLED_SCL_PIN, OLED_I2C_HZ);
  Wire.setTimeOut(50);                    // no bus-hang timeout by default
  Wire.beginTransmission(OLED_ADDR);
  if (Wire.endTransmission() != 0) {
    Serial.printf("J: OLED not found at 0x%02X (SDA %d SCL %d) - continuing without it\n",
                  OLED_ADDR, OLED_SDA_PIN, OLED_SCL_PIN);
    oledOk = false;
    return;
  }

  u8g2.setI2CAddress(OLED_ADDR << 1);     // U8g2 wants the 8-bit form
  u8g2.setBusClock(OLED_I2C_HZ);
  oledOk = u8g2.begin();
  // PART G. The panel is mounted upside down. u8g2 rotates the
  // FINISHED frame, so every coordinate in this file keeps its
  // meaning -- no region, font, baseline or animation value changes.
  u8g2.setDisplayRotation(OLED_ROTATION);
  if (!oledOk) {
    Serial.println("J: OLED begin() failed - continuing without it");
    return;
  }
  u8g2.setFontPosBaseline();
  u8g2.setDrawColor(1);
  u8g2.clearBuffer();
  u8g2.setFont(FONT_TXT);
  u8g2.drawStr(2, 30, "SolarPulse");
  u8g2.sendBuffer();
  Serial.printf("J: OLED ok at 0x%02X (SDA %d SCL %d), U8g2 full buffer\n",
                OLED_ADDR, OLED_SDA_PIN, OLED_SCL_PIN);
#endif
}

// One frame. Short, straight-line, and free of any network, BLE,
// filesystem or blocking call by construction -- everything it
// reads is a plain variable or a bmsGet() snapshot copy.
static void oledTick() {
#if OLED_ENABLE
  if (!oledOk) return;
  uint32_t now = millis();
  if (!oledFirst && (int32_t)(now - oledNextFrame) < 0) return;
  oledNextFrame = now + OLED_FRAME_MS;

  static bool wasTravel = false;
  const bool isTravel = travelMode;
  if (oledFirst || isTravel != wasTravel) {
    // Show the travel status immediately, or restart the normal cycle at SoC.
    oledStep = isTravel ? 1 : 0;
    oledScreen = isTravel ? OS_TRAVEL : OS_SOC;
    oledUntil = now + oledScreenMs(oledScreen);
    oledFirst = false;
    wasTravel = isTravel;
  } else if ((int32_t)(now - oledUntil) >= 0) {
    oledAdvance(now);
  }

  oledArrowPos = (uint8_t)((oledArrowPos + OLED_ARROW_STEP) % OLED_ARROW_WRAP);

  BmsData b = bmsGet();
  bool fresh = bmsSnapshotFresh(b);

  u8g2.clearBuffer();

  u8g2.setClipWindow(OLED_A_X0, OLED_A_Y0, OLED_A_X1 + 1, OLED_A_Y1 + 1);
  switch (oledScreen) {                        // region A
    case OS_TRAVEL: oledScreenTravel(); break;
    case OS_WX:  oledScreenWx();  break;
    case OS_ETA: oledScreenEta(); break;
    case OS_TOM: oledScreenTom(); break;
    default:     oledScreenSoc(); break;
  }

  u8g2.setMaxClipWindow();

  u8g2.drawHLine(OLED_A_X0, OLED_RULE_Y, OLED_RULE_W);
  u8g2.drawVLine(OLED_LANE_DIVIDER_X, 0, OLED_HEIGHT);

  oledDrawPower(b.packW, b.packI, fresh);               // power row
  oledDrawLane(b.packW, fresh);                         // arrow lane

  u8g2.sendBuffer();
#endif
}

// ============================================================
//  SECTION 15 - (removed in Patch 8)
//
//  The local web server, its API, Basic auth, the rate limiter, mDNS
//  and the PC-relay endpoints are gone: the device is standalone and
//  Firebase is its only interface. Remote light control in travel mode
//  arrives through Firebase /commands/house (HouseCmd.h, netTask).
// ============================================================

// ============================================================
//  SECTION 16 - NETWORK TASK
//
//  Everything that can block on the network lives here, off the
//  control path and far away from any BLE callback.
//
//  Patch 7. netTask owns the Wi-Fi driver: wifiStart(), wifiReconnect()
//  and wifiStationRestart() below are the ONLY callers of WiFi.mode(),
//  WiFi.begin(), esp_wifi_connect() and esp_wifi_disconnect() in the
//  firmware. Arduino auto-reconnect is off. NetSupervisor.h decides
//  WHEN to act (zombie detection, the step 1/2/3 ladder); this file
//  only carries the decision out. Travel mode no longer touches Wi-Fi
//  and the hourly WIFI_HEALTH_CHECK is gone: the supervisor checks the
//  link every pass and probes the gateway every NET_GW_PROBE_MS.
// ============================================================
static std::atomic<int> wifiDisconnectReason{-1};

static void wifiStationDisconnected(WiFiEvent_t, WiFiEventInfo_t info) {
  wifiDisconnectReason.store(info.wifi_sta_disconnected.reason);
}

static sp::NetSupervisorConfig netSupConfig() {
  sp::NetSupervisorConfig c;
  c.gwProbeMs         = NET_GW_PROBE_MS;
  c.zombieFails       = NET_ZOMBIE_FAILS;
  c.upstreamProbeMs   = NET_UPSTREAM_PROBE_MS;
  c.unverifiedGraceMs = NET_UNVERIFIED_GRACE_MS;
  c.verifyHoldMs      = NET_VERIFY_HOLD_MS;
  c.step1Ms           = NET_STEP1_MS;
  c.step1RepeatMs     = NET_STEP1_REPEAT_MS;
  c.step2Ms           = NET_STEP2_MS;
  c.step2GapMs[0]     = NET_STEP2_GAP1_MS;
  c.step2GapMs[1]     = NET_STEP2_GAP2_MS;
  c.step2GapMs[2]     = NET_STEP2_GAP3_MS;
  c.step2GapTailMs    = NET_STEP2_TAIL_MS;
  c.step3Ms           = NET_STEP3_MS;
  c.rebootRecheckMs   = 60000UL;
  c.joinTimeoutMs     = NET_JOIN_TIMEOUT_MS;
  c.relayStaleMs      = 300000UL;
  return c;
}
static sp::NetSupervisor netSup(netSupConfig());   // netTask only

static void joinMark(uint32_t now) {
  netSup.joinStarted(now);
  wifiJoinUntil = (now + NET_JOIN_TIMEOUT_MS) | 1;  // bleTask holds off meanwhile
}

static void coexApply(bool balanced) {
#if __has_include("esp_coexist.h")
  static int8_t cur = -1;
  const int8_t want = balanced ? 1 : 0;
  if (cur == want) return;
  cur = want;
  // NOTE: esp_coex_preference_set() is documented as deprecated in
  // ESP-IDF 5.x and aimed at classic BT. Its effect on BLE could not be
  // verified (the coexistence library is a binary); it is kept because
  // it is harmless and the call the earlier firmware relied on.
  esp_coex_preference_set(balanced ? ESP_COEX_PREFER_BALANCE : ESP_COEX_PREFER_BT);
  Serial.printf("[net] radio arbitration -> %s\n",
                balanced ? "BALANCED (Wi-Fi repair in progress)" : "PREFER BT (LAN healthy)");
  netLogPush(EV_COEX, want, 0);
#else
  (void)balanced;
#endif
}

// ---- the single Wi-Fi driver path -------------------------------------
enum class WifiPhase : uint8_t { Idle, ConnectAfterDisconnect, StartAfterOff };
static WifiPhase wifiPhase = WifiPhase::Idle;
static uint32_t  wifiPhaseAt = 0;
static bool      wifiEventRegistered = false;

static void wifiStart(uint32_t now) {
  // Credentials live in config.h; a recovery must not churn flash storage.
  WiFi.persistent(false);
  if (!WiFi.mode(WIFI_STA)) {
    Serial.println("[wifi] could not start Wi-Fi station");
    return;
  }
  if (!wifiEventRegistered) {
    WiFi.onEvent(wifiStationDisconnected, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
    wifiEventRegistered = true;
  }
  WiFi.setAutoReconnect(false);   // Patch 7: the supervisor owns every reconnect
  WiFi.setSleep(true);            // Leave radio time for the JK BMS (see header).
  Serial.printf("[wifi] connecting | SSID=%s\n", WIFI_SSID);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  joinMark(now);
}

static void wifiReconnect(uint32_t now, const char* why) {
  if (WiFi.STA.connected()) {
    // A zombie association: leave it first, connect on a later pass.
    const esp_err_t e = esp_wifi_disconnect();
    Serial.printf("[wifi] %s: leaving the association first | %s\n", why, esp_err_to_name(e));
    wifiPhase = WifiPhase::ConnectAfterDisconnect;
    wifiPhaseAt = now + 500;
  } else {
    const esp_err_t e = esp_wifi_connect();
    Serial.printf("[wifi] %s: reconnect | %s\n", why, esp_err_to_name(e));
    joinMark(now);
  }
}

static void wifiStationRestart(uint32_t now) {
  ++wifiStationRestarts;
  tlsDrop("Wi-Fi station restart");
  if (!WiFi.mode(WIFI_OFF)) Serial.println("[wifi] station stop failed");
  // Started again from wifiService() on a later pass, not after a delay.
  wifiPhase = WifiPhase::StartAfterOff;
  wifiPhaseAt = now + 500;
}

static void wifiService(uint32_t now) {
  if (wifiPhase == WifiPhase::Idle || (int32_t)(now - wifiPhaseAt) < 0) return;
  const WifiPhase p = wifiPhase;
  wifiPhase = WifiPhase::Idle;
  if (p == WifiPhase::ConnectAfterDisconnect) {
    const esp_err_t e = esp_wifi_connect();
    Serial.printf("[wifi] reconnect | %s\n", esp_err_to_name(e));
    joinMark(now);
  } else {
    wifiStart(now);
  }
}

// ---- probes -------------------------------------------------------------
// TCP connect with a timeout. 1 = the host answered (SYN-ACK or RST:
// either proves it is there), 0 = silence, -1 = no socket available.
static int tcpReach(const IPAddress& ip, uint16_t port, uint32_t timeoutMs) {
  const int s = lwip_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s < 0) return -1;
  const int fl = lwip_fcntl(s, F_GETFL, 0);
  lwip_fcntl(s, F_SETFL, fl | O_NONBLOCK);
  struct sockaddr_in a;
  memset(&a, 0, sizeof(a));
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = (uint32_t)ip;
  int result = 0;
  if (lwip_connect(s, (struct sockaddr*)&a, sizeof(a)) == 0) {
    result = 1;
  } else if (errno == EINPROGRESS) {
    fd_set wf;
    FD_ZERO(&wf);
    FD_SET(s, &wf);
    struct timeval tv;
    tv.tv_sec = timeoutMs / 1000;
    tv.tv_usec = (timeoutMs % 1000) * 1000;
    if (lwip_select(s + 1, nullptr, &wf, nullptr, &tv) > 0) {
      int err = 0;
      socklen_t len = sizeof(err);
      lwip_getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &len);
      result = (err == 0 || err == ECONNREFUSED) ? 1 : 0;
    }
  } else if (errno == ECONNREFUSED) {
    result = 1;
  }
  lwip_close(s);
  return result;
}

// L2: does the gateway answer? Port 80 (router admin page) then 53 (its
// DNS forwarder). Either an accept or a refusal counts.
static int gatewayProbe(const IPAddress& gw) {
  const int a = tcpReach(gw, 80, NET_PROBE_TIMEOUT_MS);
  if (a == 1) return 1;
  esp_task_wdt_reset();
  const int b = tcpReach(gw, 53, NET_PROBE_TIMEOUT_MS);
  if (b == 1) return 1;
  return (a < 0 && b < 0) ? -1 : 0;
}

// L3 + L4. Information only: an upstream fault never climbs the ladder.
static void upstreamProbe() {
  IPAddress answer;
  const bool dnsOk = WiFi.hostByName(FIREBASE_HOST, answer) == 1 && validIpv4(answer);
  esp_task_wdt_reset();
  const bool tcpOk = tcpReach(IPAddress(1, 1, 1, 1), 443, 1500) == 1;
  netSup.dnsResult(millis(), dnsOk);
  netSup.tcpResult(millis(), tcpOk);
  const NetworkCheck d = dnsOk ? NET_UP : NET_DOWN, t = tcpOk ? NET_UP : NET_DOWN;
  if (d != dnsCheck.load() || t != internetCheck.load()) {
    Serial.printf("[net] upstream: DNS %s, TCP 1.1.1.1:443 %s%s\n", dnsOk ? "up" : "DOWN", tcpOk ? "up" : "DOWN",
                  (dnsOk && tcpOk) ? "" : " - ISP/router WAN fault; LAN is fine, no Wi-Fi action taken");
    netLogPush(EV_UPSTREAM, (int16_t)((dnsOk ? 1 : 0) | (tcpOk ? 2 : 0)), 0);
  }
  dnsCheck = d;
  internetCheck = t;
}

static void onWifiUp(bool hasRoute) {
  Serial.printf("[wifi] LAN UP | IP=%s | RSSI=%d dBm\n",
                WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
  Serial.printf("[wifi] gateway=%s | subnet=%s | channel=%d\n",
                WiFi.gatewayIP().toString().c_str(), WiFi.subnetMask().toString().c_str(),
                (int)WiFi.channel());
  if (!hasRoute) {
    Serial.println("[wifi] local address ready; no default gateway");
    return;
  }
  // Keep both DHCP-provided DNS servers and add a third if the slot is empty.
  if (!validIpv4(WiFi.dnsIP(2))) WiFi.STA.dnsIP(2, IPAddress(1, 1, 1, 1));
  Serial.printf("[wifi] DNS servers=%s, %s, %s\n",
                WiFi.dnsIP(0).toString().c_str(), WiFi.dnsIP(1).toString().c_str(),
                WiFi.dnsIP(2).toString().c_str());
  (void)esp_sntp_get_sync_status();
  configTime(TZ_OFFSET_SEC, 0, NTP_1, NTP_2);
}

// ---- cloud ---------------------------------------------------------------
// Patch 8: one mode only. The device writes Firebase itself over one TLS
// session owned by netTask. "cloudMode" in /live keeps its key and now
// always reads "direct"; the web app's DEVICE chip reads "via":"device".
static const char* cloudModeKey() { return "direct"; }

// ---- Patch 8: remote light command, travel mode only (HouseCmd.h) -------
// netTask reads /commands/house on the shared TLS session and hands a
// well-formed, new record to loopTask through houseCmdQ. Every decision
// (session, expiry, BMS, low-battery cut) is made by travelTask() on
// loopTask, the only writer of the load relay. Nothing here moves a relay.
static void pollHouseCommand() {
  static char lastQueued[21] = "";
  static char body[640];                             // netTask only; off its stack
  if (!fbGet("/commands/house", body, sizeof(body))) return;
  if (strcmp(body, "null") == 0) return;
  sp::HouseCommand c;
  if (!sp::houseParse(body, strlen(body), &c)) {
    static uint32_t lastGripe = 0;
    if (!lastGripe || millis() - lastGripe > 600000UL) {
      lastGripe = millis() | 1;
      Serial.println("[house] /commands/house has an unexpected shape - ignored");
    }
    return;
  }
  if (strcmp(c.id, lastQueued) == 0) return;        // already handed over
  if (houseCmdQ && xQueueOverwrite(houseCmdQ, &c) == pdPASS) {
    strlcpy(lastQueued, c.id, sizeof(lastQueued));
    Serial.printf("[house] command %s received: mode %d\n", c.id, c.mode);
  }
}

static void netTask(void*) {
  esp_task_wdt_add(NULL);

  wifiStart(millis());
  netLogPush(EV_BOOT, (int16_t)bootReasonEx, 0);

  bool wifiWasUp = false, everUp = false, lanWasUp = false, wasZombie = false;
  IPAddress activeIp, activeGateway;
  uint32_t tWifiUp = 0, tLive = 0, tDaily = 0, tUp = 0, tDaySync = 0, tCmd = 0;
  uint32_t tHeap = 0, tOutageLog = 0, tRssi = 0, tPrune = 0, gwRetryAt = 0;
  uint32_t heapLowSince = 0, cloudSeen = 0;
  bool     cloudGateSaid = false;
  uint8_t  lastLadder = 0;
  int8_t   rssi = 0;
  uint8_t  channel = 0;
  time_t beforeNtp = 0;

  for (;;) {
    esp_task_wdt_reset();
    uint32_t now = millis();

    // ---- 1. driver events, and the second half of a two-phase action
    const int reason = wifiDisconnectReason.exchange(-1);
    if (reason >= 0) {
      netSup.disconnected(reason);
      Serial.printf("[wifi] disconnected: reason %d (%s)\n", reason, wifiReasonName(reason));
      netLogPush(EV_DISCONNECT, (int16_t)reason, 0);
    }
    wifiService(now);

    // ---- 2. L1 / L2 as the driver sees them
    const bool associated = WiFi.STA.connected();
    const IPAddress ip = associated && WiFi.STA.hasIP() ? WiFi.localIP() : IPAddress();
    const bool wifiUp = validIpv4(ip);
    const IPAddress gateway = wifiUp ? WiFi.gatewayIP() : IPAddress();
    const bool routeUp = wifiUp && validIpv4(gateway);
    wifiDefaultRoute = routeUp;
    netSup.observeLink(now, associated, routeUp);
    {
      // L5 (information only): Patch 8 feeds it the last successful
      // Firebase request instead of a relay poll.
      const uint32_t ok = cloudLastOkMs.load();
      if (ok && ok != cloudSeen) { cloudSeen = ok; netSup.relayPolled(ok); }
    }

    // A quick roam or DHCP change can replace the connection between polls.
    // Drop the TLS socket for the new interface address.
    const bool addressChanged = wifiUp && (ip != activeIp || gateway != activeGateway);
    if (wifiWasUp && (!wifiUp || reason >= 0 || addressChanged)) {
      tlsDrop("wifi link or address changed");
      dnsCheck = NET_UNKNOWN;
      internetCheck = NET_UNKNOWN;
      firebaseCheck = NET_UNKNOWN;
      firebaseRetryPending = false;
      wifiWasUp = false;
    }
    if (wifiUp && !wifiWasUp) {
      activeIp = ip;
      activeGateway = gateway;
      beforeNtp = nowEpoch();
      tWifiUp = now;
      onWifiUp(routeUp);
      wifiWasUp = true;
      everUp = true;
      netLogPush(EV_LINK_UP, (int16_t)WiFi.RSSI(), (int32_t)WiFi.channel());
    }

    // ---- 3. probes: at most one kind per pass
    if (routeUp) {
      const sp::NetProbe due = netSup.probeDue(now);
      if (due == sp::NetProbe::Gateway && (int32_t)(now - gwRetryAt) >= 0) {
        const int r = gatewayProbe(gateway);
        if (r < 0) {
          gwRetryAt = now + 5000;                // no socket: no verdict, try again shortly
        } else {
          netSup.gatewayResult(millis(), r == 1);
          if (r == 0) {
            Serial.printf("[net] gateway %s did not answer (TCP 80 and 53)\n", gateway.toString().c_str());
            netLogPush(EV_GW_FAIL, 0, 0);
          }
        }
        esp_task_wdt_reset();
      } else if (due == sp::NetProbe::Upstream && !bleBusy) {
        upstreamProbe();
        esp_task_wdt_reset();
      }
    }

    // ---- 4. the repair ladder: at most one action per pass
    now = millis();
    const sp::NetAction act = netSup.step(now);
    const unsigned long outS = (unsigned long)(netSup.outageMs(now) / 1000UL);
    switch (act) {
      case sp::NetAction::QuickRetry:
        Serial.println("[net] link lost - one immediate reconnect");
        netLogPush(EV_QUICK_RETRY, 0, 0);
        wifiReconnect(now, "quick retry");
        break;
      case sp::NetAction::SoftReconnect:
        Serial.printf("[net] STEP 1 after %lus: soft reconnect\n", outS);
        netLogPush(EV_SOFT_RECONNECT, 1, (int32_t)outS);
        wifiReconnect(now, "step 1");
        break;
      case sp::NetAction::StationRestart:
        Serial.printf("[net] STEP 2 after %lus: Wi-Fi station restart #%lu\n", outS,
                      (unsigned long)netSup.stationRestarts());
        netLogPush(EV_STATION_RESTART, 2, (int32_t)outS);
        wifiStationRestart(now);
        break;
      case sp::NetAction::Reboot:
        if (!rebootReqNet.load())
          Serial.printf("[net] STEP 3 after %lus: controlled reboot requested - waiting for the safe gate\n", outS);
        netLogPush(EV_REBOOT_REQUEST, 1, (int32_t)outS);
        rebootReqNet.store(true);
        break;
      default:
        break;
    }
    if (!netSup.rebootPending()) rebootReqNet.store(false);

    if (netSup.zombie() && !wasZombie) {
      Serial.printf("[net] ZOMBIE link: associated with %s but the gateway missed %u probes - outage from the first miss\n",
                    ip.toString().c_str(), (unsigned)NET_ZOMBIE_FAILS);
      netLogPush(EV_ZOMBIE, 0, 0);
    }
    wasZombie = netSup.zombie();
    if (netSup.lanUp() != lanWasUp) {
      lanWasUp = netSup.lanUp();
      if (lanWasUp) {
        Serial.printf("[net] LAN proven (%s) - outage over\n",
                      netSup.gatewayTrusted() ? "gateway answered" : "link held, router does not answer probes");
        netLogPush(EV_LAN_PROVEN, (int16_t)lastLadder, 0);
      }
    }
    if (netSup.outage() && now - tOutageLog >= NETWORK_DIAG_INTERVAL_MS) {
      tOutageLog = now;
      Serial.printf("[net] outage %lus | L1 %s L2 %s | ladder step %u | last reason %d (%s)\n", outS,
                    associated ? "up" : "down", triName((uint8_t)netSup.l2()), netSup.ladderStep(),
                    netSup.lastReason(), wifiReasonName(netSup.lastReason()));
    }
    lastLadder = netSup.ladderStep();

    // ---- 5. radio arbitration follows the supervisor
    coexApply(netSup.coexBalanced());

    // ---- 6. publish
    if (now - tRssi >= 1000UL) {
      tRssi = now;
      rssi = associated ? (int8_t)WiFi.RSSI() : 0;
      channel = associated ? (uint8_t)WiFi.channel() : 0;
    }
    WifiLinkState link;
    if (!associated)               link = everUp ? WifiLinkState::Reconnecting : WifiLinkState::Starting;
    else if (!routeUp)             link = WifiLinkState::Dhcp;
    else if (netSup.zombie())      link = WifiLinkState::Zombie;
    else if (netSup.lanUp())       link = WifiLinkState::Up;
    else                           link = WifiLinkState::Verifying;
    wifiLinkState.store(link);
    {
      NetStatus s;
      s.wifiState = (uint8_t)link;
      s.ladder = netSup.ladderStep();
      s.rssi = rssi;
      s.channel = channel;
      s.lastReason = (int16_t)netSup.lastReason();
      s.l1 = (uint8_t)netSup.l1(); s.l2 = (uint8_t)netSup.l2(); s.gw = (uint8_t)netSup.gateway();
      s.dns = (uint8_t)netSup.dns(); s.tcp = (uint8_t)netSup.tcp(); s.relay = (uint8_t)netSup.relay(now);
      s.zombie = netSup.zombie(); s.upstreamFault = netSup.upstreamFault();
      s.rebootPending = netSup.rebootPending() || rebootReqNet.load() || rebootReqHeap.load();
      s.coexBalanced = netSup.coexBalanced(); s.joining = netSup.joining(now);
      s.gwTrusted = netSup.gatewayTrusted();
      s.outageS = outS;
      s.softReconnects = netSup.softReconnects(); s.stationRestarts = netSup.stationRestarts();
      s.zombies = netSup.zombieCount(); s.disconnects = netSup.disconnects();
      s.rebootRequests = netSup.rebootRequests(); s.quickRetries = netSup.quickRetries();
      const uint32_t ra = netSup.relayAgeMs(now);
      s.relayAgeS = ra == 0xFFFFFFFFu ? 0xFFFFFFFFu : ra / 1000UL;
      portENTER_CRITICAL(&netStatMux);
      netStat = s;
      portEXIT_CRITICAL(&netStatMux);
    }

    // ---- 7. time
    if (wifiUp && esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED && timeReady()) {
      if (!ntpSynced && beforeNtp > 1000000000L) {
        int64_t correction = nowEpoch() - beforeNtp - (now - tWifiUp) / 1000UL;
        clockAdj = (correction > 86400 || correction < -86400) ? 0 : (int32_t)correction;
        Serial.printf("[time] clock corrected by %ld s\n", (long)clockAdj);
      }
      ntpSynced = true;
    }

    // ---- 8. the queue: acks, one maintenance step, the upload batch cache
    const bool queueMore = queueService(now);
    // Once per boot, after NTP: sweep daily.csv for rows of days that
    // have not ended (left by the old UTC-before-Wi-Fi bug).
    static bool earlyRowsSwept = false;
    if (ntpSynced && !earlyRowsSwept) fsPruneDue = true;
    if (fsPruneDue.load() && now - tPrune >= 60000UL) {
      tPrune = now;
      if (fsOk && xSemaphoreTake(fsLock, pdMS_TO_TICKS(1000)) == pdTRUE) {
        // today's date is read under the lock, so a midnight rollover
        // (which appends under the same lock) cannot fall in between
        const bool sweep = ntpSynced && !earlyRowsSwept;
        pruneDailyCsv(sweep ? dateStamp(nowEpoch()) : 0);
        pruneHistory();
        FS_UNLOCK();
        if (sweep) earlyRowsSwept = true;
        fsPruneDue = false;
      }
      esp_task_wdt_reset();
    }

    // ---- 9. cloud work. Hold every TLS handshake until the BMS link is
    // up (or the grace period expires) and while bleTask is walking the
    // GATT table: a flag, not a delay -- this task simply does no cloud
    // work on this pass, and neither task ever blocks on the other.
    //
    // Patch 8 order of importance, one TLS session for all of it:
    //   live snapshot > remote light command > backlog > day totals > forecast
    // Each request can block for up to the 8 s HTTP timeout, so the
    // watchdog is fed between them rather than once per iteration.
    const bool bmsGate = bmsGet().lastFrameMs != 0 || now >= CLOUD_START_GRACE_MS;
    if (bmsGate && !cloudGateSaid) {
      cloudGateSaid = true;
      Serial.printf("[cloud] direct Firebase writes enabled (%s), heap %lu, largest block %lu\n",
                    bmsGet().lastFrameMs ? "BMS link up" : "grace period expired",
                    (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMaxAllocHeap());
    }
    const bool clockReady = timeReady() || now - tWifiUp >= 10000UL;
    const bool cloudOk = netSup.lanUp() && clockReady && bmsGate && !bleBusy;
    const bool soon = livePushSoon.load() && now - tLive >= 1200UL;   // a command result
    if (cloudOk && (soon || now - tLive >= LIVE_PUSH_MS)) {
      tLive = now; livePushSoon = false; pushLive(); esp_task_wdt_reset();
    }
    if (cloudOk && travelMode && timeReady() && now - tCmd >= HOUSE_COMMAND_POLL_MS) {
      tCmd = now; pollHouseCommand(); esp_task_wdt_reset();
    }
    // Backlog: every UPLOAD_TRY_MS, faster while more than a batch waits.
    const uint32_t upEvery = queueStatGet().queued > (uint32_t)QUEUE_BATCH ? UPLOAD_FAST_MS : UPLOAD_TRY_MS;
    if (cloudOk && firebaseCheck == NET_UP && now - tUp >= upEvery) {
      tUp = now; uploadTask(); esp_task_wdt_reset();
    }
    if (cloudOk && firebaseCheck == NET_UP && now - tDaySync >= 30000UL) {
      tDaySync = now; syncPendingDaily(); esp_task_wdt_reset();
    }
    if (cloudOk && firebaseCheck == NET_UP && now - tDaily >= DAILY_PUSH_MS) {
      tDaily = now; pushDailyToday(); esp_task_wdt_reset();
    }
    // Forecast last. weatherFetch() closes the Firebase session before it
    // opens its own, so the two TLS sessions never coexist.
    if (cloudOk) {
      weatherTask();
      esp_task_wdt_reset();
    }

    // ---- 10. heap guard: largest free block under HEAP_GUARD_BLOCK for
    // HEAP_GUARD_MS asks for a gated HEAP_GUARD reboot.
    if (now - tHeap >= 10000UL) {
      tHeap = now;
      const uint32_t blk = ESP.getMaxAllocHeap();
      if (blk < HEAP_GUARD_BLOCK) {
        if (!heapLowSince) {
          heapLowSince = now | 1;
          Serial.printf("[heap] largest free block %lu B < %lu B - guard armed\n",
                        (unsigned long)blk, (unsigned long)HEAP_GUARD_BLOCK);
          netLogPush(EV_HEAP_LOW, 0, (int32_t)blk);
        } else if (now - heapLowSince >= HEAP_GUARD_MS && !rebootReqHeap.load()) {
          Serial.printf("[heap] largest block under %lu B for %lu min - controlled reboot requested (HEAP_GUARD)\n",
                        (unsigned long)HEAP_GUARD_BLOCK, (unsigned long)(HEAP_GUARD_MS / 60000UL));
          netLogPush(EV_REBOOT_REQUEST, 2, (int32_t)blk);
          rebootReqHeap.store(true);
        }
      } else {
        if (heapLowSince) Serial.printf("[heap] largest block back to %lu B - guard disarmed\n", (unsigned long)blk);
        heapLowSince = 0;
        rebootReqHeap.store(false);
      }
    }

    vTaskDelay(pdMS_TO_TICKS(queueMore ? 20 : 100));
  }
}

// ---- Patch 7 additions to /live (read by buildLiveJson on loopTask) ----
static int netRssi() { return netStatGet().rssi; }
static uint32_t queueQueued() { return queueStatGet().queued; }

// New keys only; every existing /live key keeps its name and meaning.
static int buildLiveExtra(char* out, size_t cap) {
  const NetStatus ns = netStatGet();
  const QueueStat qs = queueStatGet();
  const time_t now = nowEpoch();
  const float days = (qs.oldestT > 0 && timeReady() && now > qs.oldestT)
                     ? (float)(now - qs.oldestT) / 86400.0f : 0.0f;
  const char* gwOk = ns.gw == (uint8_t)sp::Tri::Up ? "true" : ns.gw == (uint8_t)sp::Tri::Down ? "false" : "null";
  const char* upstream = ns.upstreamFault ? "fault"
                       : (ns.dns == (uint8_t)sp::Tri::Up && ns.tcp == (uint8_t)sp::Tri::Up) ? "ok" : "unknown";
  return snprintf(out, cap,
    "\"queued\":%lu,\"queueBad\":%lu,\"queueDays\":%.2f,\"queueOldest\":%ld,"
    "\"queueUsage\":%lu,\"queueBudget\":%lu,\"queueThinned\":%lu,\"queueDropped\":%lu,"
    "\"todayMinSoc\":%u,\"cloudMode\":\"%s\",\"via\":\"device\","
    "\"net\":{\"wifiState\":\"%s\",\"ladderStep\":%u,\"rssi\":%d,\"channel\":%u,"
    "\"lastReason\":\"%s\",\"lastReasonCode\":%d,\"gatewayOk\":%s,\"lan\":\"%s\","
    "\"upstream\":\"%s\",\"relay\":\"%s\",\"outageS\":%lu,\"netRestarts\":%lu,"
    "\"softReconnects\":%lu,\"zombies\":%lu,\"autoReboots\":%lu,\"rebootPending\":%s,"
    "\"rebootBlock\":\"%s\",\"queueBad\":%lu},"
    // Patch 8: remote light control state (the web app reads these) and
    // the device's own cloud health (replaces the PC relay heartbeat).
    "\"controlVersion\":1,\"travelSession\":\"%s\",\"travelOverride\":\"%s\","
    "\"overrideUntil\":%lld,\"houseCmdId\":\"%s\",\"houseCmdStatus\":\"%s\","
    "\"fw\":\"patch8\",\"fbOk\":%lu,\"fbFail\":%lu,\"cloudAgeS\":%ld,\"bootCount\":%lu",
    (unsigned long)qs.queued, (unsigned long)qs.bad, days, (long)qs.oldestT,
    (unsigned long)qs.usage, (unsigned long)QUEUE_BUDGET_BYTES,
    (unsigned long)qs.downsampled, (unsigned long)qs.dropped,
    (unsigned)todayMinSoc, cloudModeKey(),
    wifiLinkName((WifiLinkState)ns.wifiState), ns.ladder, ns.rssi, ns.channel,
    wifiReasonName(ns.lastReason), ns.lastReason, gwOk, triName(ns.l2),
    upstream, triName(ns.relay), (unsigned long)ns.outageS,
    (unsigned long)ns.stationRestarts, (unsigned long)ns.softReconnects,
    (unsigned long)ns.zombies, (unsigned long)autoRebootCount,
    ns.rebootPending ? "true" : "false", rebootBlock, (unsigned long)qs.bad,
    travelSession,
    travelOverride == 1 ? "on" : travelOverride == 2 ? "off" : "auto",
    (long long)travelOverrideUntil, houseCmdId, houseCmdStatus,
    (unsigned long)fbOkCount, (unsigned long)fbFailCount,
    cloudLastOkMs.load() ? (long)((millis() - cloudLastOkMs.load()) / 1000UL) : -1L,
    (unsigned long)bootCount);
}

// ============================================================
//  SECTION 16b - RUNTIME DIAGNOSTICS  (reporting only)
//
//  None of this can move a relay, change a decision or touch a
//  counter. It exists so the next unexplained reset comes with
//  evidence instead of a guess.
// ============================================================
static void diagTick(uint32_t now) {
  // Soft watchdog: notice a stalled loop and SAY so, before the
  // hardware watchdog resets the board and takes the reason with it.
  if (loopLastMs && (uint32_t)(now - loopLastMs) > LOOP_STALL_MS)
    Serial.printf("[diag] MAIN LOOP STALLED %lu ms\n",
                  (unsigned long)(now - loopLastMs));
  loopLastMs = now;

  if ((uint32_t)(now - heapLastLog) < HEAP_LOG_MS) return;
  heapLastLog = now;

  stkHwm[0] = hBle ? (uint16_t)uxTaskGetStackHighWaterMark(hBle) : 0;
  stkHwm[1] = hNet ? (uint16_t)uxTaskGetStackHighWaterMark(hNet) : 0;
  stkHwm[2] = (uint16_t)uxTaskGetStackHighWaterMark(nullptr);
  static bool netStackWarned = false;
  if (hNet && stkHwm[1] < 1536 && !netStackWarned) {
    netStackWarned = true;
    Serial.printf("[diag] netTask stack headroom %u B < 1536 B - set NET_TASK_STACK 12288 in config.h\n", stkHwm[1]);
  }

  uint32_t freeNow = ESP.getFreeHeap();
  uint32_t minEver = ESP.getMinFreeHeap();
  uint32_t biggest = ESP.getMaxAllocHeap();
  if (minEver < heapMinEver) heapMinEver = minEver;

  Serial.printf("[diag] heap %lu free, %lu min-ever, %lu largest block, frag %lu%% | "
                "stack ble %u net %u loop %u | up %lus\n",
                (unsigned long)freeNow, (unsigned long)minEver,
                (unsigned long)biggest,
                freeNow ? (unsigned long)(100 - (biggest * 100 / freeNow)) : 0,
                hBle ? uxTaskGetStackHighWaterMark(hBle) : 0,
                hNet ? uxTaskGetStackHighWaterMark(hNet) : 0,
                uxTaskGetStackHighWaterMark(nullptr),
                (unsigned long)(millis() / 1000));

  // Remember this run's uptime so the next boot can report how long
  // the previous one lasted. One small write a minute is well within
  // the wear budget and it is the only way a watchdog reset can
  // report how long the board had been up.
  prefs.putUInt("upm", (unsigned)(millis() / 60000UL));
}

// ============================================================
//  SECTION 17 - SETUP / CONTROL LOOP
// ============================================================
void setup() {
  // Safe electrical state before anything else can take time:
  // both source relays open, load open, buzzer silent.
  //
  // Write each relay's de-energised level before enabling its output.
  // This keeps startup safe for either active-HIGH or active-LOW
  // relay modules and prevents an unintended coil pulse.
  relayCoil(RELAY_UTILITY_PIN, false);
  pinMode(RELAY_UTILITY_PIN, OUTPUT);
  // RELAY_SOLAR_PIN is -1 on the v5 changeover wiring; only configure
  // it if a second physical relay actually exists.
  if (RELAY_SOLAR_PIN >= 0) {
    relayCoil(RELAY_SOLAR_PIN, false);
    pinMode(RELAY_SOLAR_PIN, OUTPUT);
  }
  setSourceRelays(SRC_NONE);
  travelTask(true);                  // preload the de-energised load state
  if (BUZZER_PIN >= 0) {
    if (ledcAttach(BUZZER_PIN, 2000, BUZZER_LEDC_RES)) {
      ledcWrite(BUZZER_PIN, 0);
    }
  }
#if TRAVEL_SWITCH_ACTIVE_LOW
  pinMode(TRAVEL_SWITCH_PIN, INPUT_PULLUP);
#else
  pinMode(TRAVEL_SWITCH_PIN, INPUT_PULLDOWN);
#endif

  // ---- BOOT ORDER MATTERS HERE (config.h 8o) --------------------
  //
  // The source is re-applied BEFORE Serial waits for USB, before
  // LittleFS, before WiFi, before BLE and before any weather fetch.
  // Nothing below this block can be waited on: a reboot must not
  // leave the house transferring while the device waits for a
  // network or for the BMS to produce its first frame.
  bootReason   = esp_reset_reason();
  sysFault     = resetIsFault((uint8_t)bootReason);
  clockTrusted = resetKeepsClock((uint8_t)bootReason) && timeReady();

  tzApplyEarly();          // local dates from the first read, not after Wi-Fi

  bool nvsOk = prefs.begin("solar", false);
  if (nvsOk) {
    loadCounters();        // may restore an approximate clock
    saveCountersChanged(); // Patch 8: primes its copies of what NVS holds (writes nothing)
    resetLogLoad();
    panicLoad();           // last decoded panic, if any
    panicCapture();        // a NEW dump overrides it, then is erased
    sourceRestore();       // <-- relays re-applied within ms of boot
    // Patch 7: a gated reboot left its reason in NVS just before
    // esp_restart(); the ring records NET_RECOVERY / HEAP_GUARD instead
    // of a bare SW reset. Read after sourceRestore(), which comes first.
    const uint8_t rbr = prefs.getUChar("rbr", 0);
    if (rbr) prefs.remove("rbr");
    bootReasonEx = (bootReason == ESP_RST_SW && rbr) ? rbr : (uint8_t)bootReason;
    autoRebootCount = prefs.getUInt("arc", 0);
    bootCount = prefs.getUInt("boots", 0) + 1;
    prefs.putUInt("boots", bootCount);
    resetLogPush(bootReasonEx,
                 timeReady() ? dateStamp(nowEpoch()) : 0,
                 (uint16_t)(prefs.getUInt("upm", 0)));
    prefs.putUInt("upm", 0);
  } else {
    snprintf(srcRestoreMsg, sizeof(srcRestoreMsg),
             "SOURCE RESTORE: none - NVS unavailable - normal startup");
  }

  Serial.begin(115200);
  delay(2000);                       // one-off, lets USB serial enumerate
  Serial.println();
  Serial.println("=== SolarPulse v4 ===");
  if (!nvsOk) bootReasonEx = (uint8_t)bootReason;
  Serial.printf("A: boot reason %s%s\n", resetReasonName(bootReasonEx),
                sysFault ? "  <-- FAULT RESET" : "");
  if (bootReason == ESP_RST_BROWNOUT)
    Serial.println("A: *** BROWNOUT *** the 3.3 V rail collapsed. This is a HARDWARE "
                   "fault - relay coil or buzzer inrush, or an undersized supply. "
                   "Software cannot fix it; see WIRING.md.");
  Serial.println(srcRestoreMsg);
  if (panicPc) {
    Serial.printf("A: last panic in task '%s' at PC 0x%08lX\n",
                  panicTask, (unsigned long)panicPc);
    Serial.print("A: backtrace");
    for (uint8_t i = 0; i < panicBtN; i++) Serial.printf(" 0x%08lX", (unsigned long)panicBt[i]);
    Serial.println();
    Serial.println("A: decode with:  xtensa-esp32-elf-addr2line -pfiaC -e SolarPulse.ino.elf <addrs>");
  }
  Serial.println(nvsOk ? "B: NVS open" : "B: NVS failed, counters not saved");

  dataMux = xSemaphoreCreateMutex();
  fsLock  = xSemaphoreCreateMutex();
  liveLock = xSemaphoreCreateMutex();
  qLock    = xSemaphoreCreateMutex();

  pvHistLoad();                        // measured PV history from NVS
  wxLoad();                            // cached forecast, if any
  predBiasLoad();                      // learned forecast bias, if any
  Serial.printf("C: counters loaded, today %.1f Wh in / %.1f Wh out, daySynced %ld\n",
                todayChgWh, todayDisWh, (long)daySynced);

  if (!LittleFS.begin(true)) {
    Serial.println("D: LittleFS failed, offline queue disabled");
  } else {
    fsOk = true;
    if (!LittleFS.exists(HISTORY_DIR)) LittleFS.mkdir(HISTORY_DIR);
    // Patch 7: the queue store adopts the legacy /queue.jsonl and its
    // offset (/queue.pos, or NVS "qp" as the old firmware's fallback),
    // recovers any interrupted step from its journal and the sequence
    // floor from the head file, the newest record and NVS "qseq".
    qstore.begin(nvsOk ? prefs.getUInt("qseq", 0) : 0, nvsOk ? prefs.getUInt("qp", 0) : 0);
    qstore.setBadCount(nvsOk ? prefs.getUInt("qbad", 0) : 0);
    queuePublish();
    Serial.printf("D: LittleFS ok, %lu samples queued in %d segment(s)%s, next seq %lu, %lu quarantined, truncate %s\n",
                  (unsigned long)qstore.queued(), qstore.segments(),
                  qstore.legacyPresent() ? " + legacy file" : "", (unsigned long)qstore.nextSeq(),
                  (unsigned long)qstore.badCount(), qstore.truncateSupported() ? "ok" : "unsupported");
  }

  {
    // PART E. Read once here so the correct mode is active from the
    // first second after boot. Without this the first travelTask()
    // pass would run in normal mode for one debounce period and the
    // lights would visibly flick.
    travelMode = travelSwitchClosed();
    Serial.printf("E: travel switch GPIO %d reads %s\n",
                  TRAVEL_SWITCH_PIN, travelMode ? "CLOSED (travel mode)" : "open (normal)");
    houseLoad(nvsOk);      // Patch 8: web override + session survive a restart
  }

  NimBLEDevice::init("");                       // BLE before WiFi
  NimBLEDevice::setPowerLevel(ESP_PWR_LVL_P9);
  Serial.println("F: NimBLE init ok");

  // WiFi and BLE share one 2.4 GHz radio, time-sliced by the
  // coexistence arbiter. Bluetooth wins: the BMS link drops if it
  // misses its slots, a Firebase push can simply be retried.
#if __has_include("esp_coexist.h")
  esp_coex_preference_set(ESP_COEX_PREFER_BT);
  Serial.println("G: coexistence set to prefer BT");
#endif

  // Watchdog last, so a slow boot cannot trip it.
  esp_task_wdt_config_t wdtConfig = {};
  wdtConfig.timeout_ms = WDT_TIMEOUT_S * 1000UL;
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0
  wdtConfig.idle_core_mask |= 1U << 0;
#endif
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1
  wdtConfig.idle_core_mask |= 1U << 1;
#endif
  wdtConfig.trigger_panic = true;
  esp_err_t wdtResult = esp_task_wdt_init(&wdtConfig);
  if (wdtResult == ESP_ERR_INVALID_STATE) {
    wdtResult = esp_task_wdt_reconfigure(&wdtConfig);
  }
  if (wdtResult != ESP_OK) {
    Serial.printf("[wdt] configuration failed: %s\n", esp_err_to_name(wdtResult));
  }
  if (esp_task_wdt_status(NULL) != ESP_OK) {
    wdtResult = esp_task_wdt_add(NULL);         // this is loopTask
    if (wdtResult != ESP_OK) {
      Serial.printf("[wdt] loopTask registration failed: %s\n", esp_err_to_name(wdtResult));
    }
  }

  xTaskCreatePinnedToCore(bleTask, "ble", 4096, nullptr, 3, &hBle, 1);
  xTaskCreatePinnedToCore(netTask, "net", NET_TASK_STACK, nullptr, 1, &hNet, 1);

  // Display last: it is optional and must never delay the safety
  // hardware above. A missing panel just leaves oledOk false.
  oledInit();

  Serial.printf("I: setup complete, heap %lu\n", (unsigned long)ESP.getFreeHeap());
}

// ---- Patch 7: loopTask ticks -----------------------------------------

// Build the /api/live snapshot once a second. A reader holding the lock
// only makes this pass skip; it never waits.
static void liveSnapshotTick(uint32_t now) {
  static uint32_t last = 0;
  static bool overflowSaid = false;
  if (liveLen > 0 && now - last < LIVE_SNAPSHOT_MS) return;
  if (!liveLock || xSemaphoreTake(liveLock, 0) != pdTRUE) return;
  last = now;
  const int n = buildLiveJson(liveBuf, sizeof(liveBuf));
  if (n > 0 && n < (int)sizeof(liveBuf)) {
    liveLen = n;
  } else {
    liveLen = 0;
    if (!overflowSaid) {
      overflowSaid = true;
      Serial.printf("[live] snapshot needs %d bytes but LIVE_JSON_CAP is %u - /live not pushed\n",
                    n, (unsigned)sizeof(liveBuf));
    }
  }
  xSemaphoreGive(liveLock);
}

// Persist the queue's sequence floor at most every QUEUE_SEQ_NVS_MS.
// The head file and the newest record also carry it; NVS is the third
// copy, for a flash that lost both.
static void seqPersistTick(uint32_t now) {
  static uint32_t last = 0, saved = 0;
  if (!fsOk || now - last < QUEUE_SEQ_NVS_MS) return;
  last = now;
  const uint32_t s = qstore.nextSeq();      // only loopTask appends, so no lock needed to read it
  if (s != saved) { prefs.putUInt("qseq", s); saved = s; }
}

// The only caller of esp_restart(). netTask raises rebootReqNet (Wi-Fi
// ladder step 3, or the heap guard); this decides, through the gate in
// RebootGate.h, on the task that owns every relay, so nothing can move
// between the check and the restart. Re-evaluated once a minute while a
// request stands; netTask keeps repairing meanwhile.
static void rebootGateTick(uint32_t now) {
  static uint32_t lastCheck = 0;
  static bool checked = false;
  const bool reqHeap = rebootReqHeap.load();
  const bool req = reqHeap || rebootReqNet.load();
  if (!req) { checked = false; rebootBlock[0] = 0; return; }
  if (checked && now - lastCheck < 60000UL) return;
  checked = true;
  lastCheck = now;

  sp::GateInputs in;
  in.onPack = srcActual == SRC_SOLAR;
  const bool cebEnergised = CEB_RELAY_ENERGISE_TO_CONNECT ? (srcActual == SRC_UTILITY)
                                                          : (srcActual != SRC_UTILITY);
  in.cebCoilOff = !cebEnergised;
  in.changeover = inChangeover;
  const bool loadEnergised = LOAD_RELAY_ENERGISE_TO_CUT ? !lightOn : lightOn;
  in.loadCoilOff = RELAY_LOAD_PIN < 0 || !loadEnergised;
  in.soundActive = melody != nullptr || buzzMode != BUZZ_SILENT || fullCelebrating;
  in.alarmLatched = emergAlarm || nightAlarm.load();
  in.clockTrusted = timeReady();
  in.nowEpoch = (int64_t)nowEpoch();
  sp::RebootHistory hist;
  if (prefs.getBytesLength("arh") == sizeof(hist)) prefs.getBytes("arh", &hist, sizeof(hist));
  sp::GatePolicy pol;
  pol.minGapS = AUTO_REBOOT_MIN_GAP_S;
  pol.maxPerDay = AUTO_REBOOT_MAX_PER_DAY;
  const sp::GateVerdict v = sp::rebootGate(in, hist, pol);
  const uint8_t why = reqHeap ? RESET_HEAP_GUARD : RESET_NET_RECOVERY;

  if (v != sp::GateVerdict::Open) {
    snprintf(rebootBlock, sizeof(rebootBlock), "%s", sp::gateVerdictName(v));
    Serial.printf("[reboot] %s deferred: %s - repair continues, next check in 60 s\n",
                  resetReasonName(why), rebootBlock);
    netLogPush(EV_REBOOT_DEFER, (int16_t)v, why);
    return;
  }
  // Gate open. Persist what a restart would otherwise lose.
  if (!fsTryLock(LOOP_FS_WAIT_MS)) { checked = false; return; }   // next pass
  qstore.flush();
  FS_UNLOCK();
  saveCounters();
  prefs.putUInt("qseq", qstore.nextSeq());
  prefs.putUChar("rbr", why);
  sp::rebootRecord(hist, timeReady() ? in.nowEpoch : 0);
  prefs.putBytes("arh", &hist, sizeof(hist));
  prefs.putUInt("arc", ++autoRebootCount);
  netLogPush(EV_REBOOT_GO, why, 0);
  Serial.printf("[reboot] %s: gate open (on Pack, CEB and load coils de-energised, quiet) - restarting now\n",
                resetReasonName(why));
  Serial.flush();
  esp_restart();
}
// The control loop. Deterministic, non-blocking, and independent
// of both the network and the BMS link: relays and the buzzer keep
// doing the right thing even with everything else down.
void loop() {
  static uint32_t tCtl = 0, tLog = 0, tRoll = 0, tNvs = 0, tStat = 0;
  uint32_t now = millis();

  esp_task_wdt_reset();
  diagTick(now);

  if (now - tCtl >= CONTROL_TICK_MS) {
    tCtl = now;
    BmsData b = bmsGet();
    integrateEnergy(b);     // also updates the PV/load low-pass filters
    socUpdate(b, now);      // validates SoC BEFORE anything acts on it
    fullBatteryUpdate(b);
    etaUpdate(now);         // display-only rolling mean, no vote in anything
    solarDayUpdate(now);    // 8q: poor/normal day, input to the CEB hold only
    protectionUpdate(b);    // use the same frame as the SoC validator
    travelTask(false);      // the ONLY writer of RELAY_LOAD_PIN
    relayTask();
    utilityAccounting();
    lightsAccounting();     // lights runtime today, display only
    travelAccounting();     // travel-mode runtime today, display only
  }

  // Step the melody on every pass, after applying protection policy.
  buzzerTick();
  oledTick();               // rate-limited inside; no-op if absent

  if (now - tLog  >= OFFLINE_LOG_MS) { tLog  = now; logSample(); }
  else logFlush();          // a sample still waiting for the flash lock
  if (rollRetry || now - tRoll >= 10000) { tRoll = now; rolloverCheck(); }
  if (now - tNvs  >= COUNTER_SAVE_MS) { tNvs = now; saveCountersChanged(); }
  seqPersistTick(now);
  liveSnapshotTick(now);    // /api/live and pushLive() copy this
  rebootGateTick(now);      // the only path to esp_restart()

  if (now - tStat >= 10000) {
    tStat = now;
    BmsData b = bmsGet();
    Serial.printf("[stat] ble=%s(%lu) wifi=%s soc=%d%%(raw %u) %.2fV %.2fA pv=%.0fW src=%s%s%s q=%u heap=%lu\n",
                  bleStateName(bleState), (unsigned long)bleReconnects,
                  wifiLinkName(wifiLinkState.load()),
                  socStableVal, b.soc, b.packV, b.packI, pvFilt, srcName(srcActual),
                  travelMode ? " travel" : "", loadCut ? " LOAD-SHED" : "",
                  (unsigned)queueStatGet().queued, (unsigned long)ESP.getFreeHeap());
  }

  vTaskDelay(pdMS_TO_TICKS(20));
}
