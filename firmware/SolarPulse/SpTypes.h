// SpTypes.h - Patch 7 types used in SolarPulse.ino function signatures.
//
// They live in a header because the Arduino builder writes a prototype
// for every sketch function near the top of the .ino; a type that is
// first declared further down the file would be unknown there.
#pragma once
#include <stdint.h>

// Network status as netTask publishes it (copied out under netStatMux).
struct NetStatus {
  uint8_t  wifiState = 0;                 // WifiLinkState
  uint8_t  ladder = 0;
  int8_t   rssi = 0;
  uint8_t  channel = 0;
  int16_t  lastReason = -1;
  uint8_t  l1 = 0, l2 = 0, gw = 0, dns = 0, tcp = 0, relay = 0;   // sp::Tri
  bool     zombie = false, upstreamFault = false, rebootPending = false;
  bool     coexBalanced = false, joining = false, gwTrusted = false;
  uint32_t outageS = 0;
  uint32_t softReconnects = 0, stationRestarts = 0, zombies = 0, disconnects = 0;
  uint32_t rebootRequests = 0, quickRetries = 0;
  uint32_t relayAgeS = 0xFFFFFFFFu;
};

// Published copy of the store's counters, for any task to read.
// Written by whichever task just changed the store, with fsLock held.
struct QueueStat {
  uint32_t queued = 0, bad = 0, downsampled = 0, dropped = 0, migrated = 0;
  uint32_t ioErrors = 0, acked = 0, nextSeq = 0, headSeq = 0, gen = 0;
  uint32_t usage = 0;
  uint16_t segments = 0;
  bool     legacy = false, busy = false, truncOk = false;
  int32_t  oldestT = 0;           // t of the next record to upload, 0 = none known
};

// Local API endpoints, for per-endpoint rate limiting.
enum ApiEp : uint8_t { EP_LIVE, EP_HEALTH, EP_QUEUE, EP_ACK, EP_RELAY, EP_HISTORY, EP_DAILY,
                       EP_MONTHLY, EP_CONFIG, EP_UPLOAD, EP_NETLOG, EP_PIR, EP_DEBUG, EP_N };
