// HouseCmd.h - Patch 8. Remote light control in TRAVEL MODE ONLY.
//
// The signed-in owner writes Firebase /commands/house from the web app:
//   {"id":"<20-char push key>","mode":0|1|2,"issuedAt":<server ms>,
//    "expiresAt":<ms>,"session":"<16 hex>"}
//   mode 0 = back to the schedule, 1 = lights ON, 2 = lights OFF.
// An ON/OFF override lasts only until the next scheduled travel event
// (lights-on or lights-off time), then the schedule takes over again.
//
// Pure functions only (no GPIO, no network, no Arduino types), so the
// host tests in tests/test_housecmd.cpp exercise exactly this code.
// The firmware decides; nothing here can override the low-battery cut.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>

namespace sp {

struct HouseCommand {
  char    id[21];        // Firebase push key, 20 chars
  char    session[17];   // travel session the dashboard saw, 16 hex
  int     mode;          // 0 schedule, 1 on, 2 off
  int64_t issuedMs;      // Firebase server time
  int64_t expiresMs;
};

enum HouseVerdict : uint8_t {
  HV_APPLIED = 0, HV_TRAVEL_OFF, HV_NO_CLOCK, HV_OLD_SESSION, HV_EXPIRED,
  HV_NO_BMS, HV_BATTERY, HV_DUPLICATE
};

// The text the web app shows ("Controller: <text>"); "applied" is success.
static inline const char* houseVerdictText(HouseVerdict v) {
  switch (v) {
    case HV_APPLIED:     return "applied";
    case HV_TRAVEL_OFF:  return "travel mode off";
    case HV_NO_CLOCK:    return "clock unavailable";
    case HV_OLD_SESSION: return "old travel session";
    case HV_EXPIRED:     return "command expired";
    case HV_NO_BMS:      return "BMS unavailable";
    case HV_BATTERY:     return "battery protection";
    case HV_DUPLICATE:   return "already applied";
  }
  return "rejected";
}

static inline bool houseScheduleActive(int minute, int on, int off) {
  if (on == off) return false;
  return on < off ? (minute >= on && minute < off) : (minute >= on || minute < off);
}

// Seconds from now until the next lights-on or lights-off event, 1..86400.
static inline int houseSecondsToEvent(int minute, int second, int on, int off) {
  int a = on * 60 - minute * 60 - second;
  int b = off * 60 - minute * 60 - second;
  if (a <= 0) a += 86400;
  if (b <= 0) b += 86400;
  return a < b ? a : b;
}

// The web app sets expiresAt = issuedAt + 45 s. Allow 5 s of clock skew
// ahead, refuse anything that lives longer than 60 s or is older than
// maxAgeS: a command can never be replayed later.
static inline bool houseCommandTimely(int64_t nowMs, int64_t issuedMs, int64_t expiresMs, int maxAgeS) {
  return issuedMs > 0 && issuedMs <= nowMs + 5000 && expiresMs > nowMs && expiresMs > issuedMs &&
         expiresMs - issuedMs <= 60000 && nowMs - issuedMs <= (int64_t)maxAgeS * 1000;
}

// ---- a tiny reader for the one flat JSON object Firebase returns ----
// Finds "key": and returns a pointer to the first value character.
static inline const char* houseJsonFind(const char* s, size_t n, const char* key) {
  const size_t kl = strlen(key);
  for (size_t i = 0; i + kl + 3 <= n; i++) {
    if (s[i] != '"' || memcmp(s + i + 1, key, kl) != 0 || s[i + 1 + kl] != '"') continue;
    size_t j = i + kl + 2;
    while (j < n && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n')) j++;
    if (j >= n || s[j] != ':') continue;
    j++;
    while (j < n && (s[j] == ' ' || s[j] == '\t' || s[j] == '\r' || s[j] == '\n')) j++;
    return j < n ? s + j : nullptr;
  }
  return nullptr;
}

// Copies a JSON string value of exactly want chars into out (want+1 bytes).
static inline bool houseJsonStr(const char* s, size_t n, const char* key, char* out, size_t want) {
  const char* p = houseJsonFind(s, n, key);
  if (!p || *p != '"') return false;
  const char* end = s + n;
  const char* q = p + 1;
  size_t k = 0;
  while (q < end && *q != '"') {
    if (*q == '\\' || k >= want) return false;
    out[k++] = *q++;
  }
  if (q >= end || k != want) return false;
  out[k] = 0;
  return true;
}

static inline bool houseJsonInt(const char* s, size_t n, const char* key, int64_t* out) {
  const char* p = houseJsonFind(s, n, key);
  if (!p) return false;
  const char* end = s + n;
  bool neg = false;
  if (p < end && *p == '-') { neg = true; p++; }
  if (p >= end || *p < '0' || *p > '9') return false;
  int64_t v = 0;
  int digits = 0;
  while (p < end && *p >= '0' && *p <= '9') {
    if (++digits > 16) return false;
    v = v * 10 + (*p - '0');
    p++;
  }
  if (p < end && *p == '.') {            // 1.7e12 never comes back, but 123.0 might
    p++;
    while (p < end && *p == '0') p++;
    if (p < end && *p >= '1' && *p <= '9') return false;
  }
  *out = neg ? -v : v;
  return true;
}

// Parses and validates the shape. False = ignore the record entirely.
static inline bool houseParse(const char* s, size_t n, HouseCommand* c) {
  if (!s || n < 20 || n > 600) return false;
  memset(c, 0, sizeof(*c));
  if (!houseJsonStr(s, n, "id", c->id, 20)) return false;
  for (int i = 0; i < 20; i++) {
    const char ch = c->id[i];
    const bool ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    ch == '-' || ch == '_';
    if (!ok) return false;
  }
  if (!houseJsonStr(s, n, "session", c->session, 16)) return false;
  for (int i = 0; i < 16; i++) {
    const char ch = c->session[i];
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  }
  int64_t mode = -1;
  if (!houseJsonInt(s, n, "mode", &mode) || mode < 0 || mode > 2) return false;
  c->mode = (int)mode;
  if (!houseJsonInt(s, n, "issuedAt", &c->issuedMs)) return false;
  if (!houseJsonInt(s, n, "expiresAt", &c->expiresMs)) return false;
  return true;
}

struct HouseInputs {
  bool travel;            // physical switch, debounced
  bool haveTime;          // valid local clock
  bool bmsOk;             // fresh BMS frame and a validated SoC
  bool loadCut;           // low-battery cut active
  int64_t nowMs;          // device epoch ms
  const char* session;    // current travel session
  const char* lastId;     // last command id processed (applied or refused)
  int maxAgeS;
};

// The order matters: a duplicate is recognised first so a restart can
// never re-run (or re-refuse) the same request.
static inline HouseVerdict houseDecide(const HouseCommand& c, const HouseInputs& in) {
  if (in.lastId && strcmp(c.id, in.lastId) == 0) return HV_DUPLICATE;
  if (!in.travel)   return HV_TRAVEL_OFF;
  if (!in.haveTime) return HV_NO_CLOCK;
  if (!in.session || strcmp(c.session, in.session) != 0) return HV_OLD_SESSION;
  if (!houseCommandTimely(in.nowMs, c.issuedMs, c.expiresMs, in.maxAgeS)) return HV_EXPIRED;
  if (!in.bmsOk) return HV_NO_BMS;
  if (in.loadCut && c.mode == 1) return HV_BATTERY;
  return HV_APPLIED;
}

// The lights decision in travel mode. Low-battery cut beats everything.
// override: 0 none, 1 on, 2 off.
static inline bool houseTravelWant(bool scheduled, bool pirHold, int override_, bool loadCut) {
  bool want = scheduled || pirHold;
  if (override_ == 1) want = true;
  else if (override_ == 2) want = false;
  if (loadCut) want = false;
  return want;
}

}  // namespace sp
