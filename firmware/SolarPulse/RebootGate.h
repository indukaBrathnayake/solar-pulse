#pragma once
/* ============================================================
 *  RebootGate - may the controller restart itself right now?
 *
 *  Pure C++ (stdint only), host tested in tests/test_netsupervisor.cpp.
 *  Used by the NetSupervisor's step 3 and by the heap guard. Nothing
 *  else in the firmware calls esp_restart().
 *
 *  A reset floats GPIO25 and GPIO27 until setup() drives them again.
 *  On CEB that de-energises the changeover (house -> pack) and then
 *  sourceRestore() puts it back on CEB: two transfers, which is the
 *  chatter Patch 4 removed. With the load relay energised (lights cut)
 *  a reset briefly restores the lights. So ALL of these must hold:
 *
 *    - on Pack: srcActual == SOLAR, CEB coil de-energised,
 *      no changeover / dead-time in progress
 *    - load relay coil de-energised
 *    - no alarm latched and no melody playing
 *    - >= minGapS since the last automatic reboot
 *    - fewer than maxPerDay automatic reboots in the last 24 h
 *
 *  Otherwise the verdict names the FIRST condition that failed, the
 *  caller logs it, keeps running step 2 and asks again a minute later.
 *
 *  History is three epochs (the last three automatic reboots), kept by
 *  the caller in NVS. When the clock is not trusted the gate assumes
 *  every remembered reboot is recent, so it can only become stricter.
 * ============================================================ */
#include <stdint.h>

namespace sp {

enum class GateVerdict : uint8_t {
  Open = 0, NotOnPack, Changeover, LoadCut, Sound, TooSoon, DailyCap
};

inline const char* gateVerdictName(GateVerdict v) {
  switch (v) {
    case GateVerdict::Open:       return "open";
    case GateVerdict::NotOnPack:  return "house on CEB";
    case GateVerdict::Changeover: return "changeover in progress";
    case GateVerdict::LoadCut:    return "load relay energised";
    case GateVerdict::Sound:      return "alarm or melody active";
    case GateVerdict::TooSoon:    return "less than 60 min since last auto reboot";
    case GateVerdict::DailyCap:   return "3 auto reboots in the last 24 h";
  }
  return "?";
}

struct GateInputs {
  bool onPack;          // srcActual == SRC_SOLAR
  bool cebCoilOff;      // GPIO25 commanded de-energised
  bool changeover;      // inChangeover (break-before-make dead time)
  bool loadCoilOff;     // GPIO27 commanded de-energised
  bool soundActive;     // melody playing or buzzer mode not silent
  bool alarmLatched;    // emergency / night / load-cut alarm latched
  bool clockTrusted;    // nowEpoch is real time
  int64_t nowEpoch;     // seconds
};

struct RebootHistory {
  int64_t epoch[3] = {0, 0, 0};   // most recent first, 0 = empty
};

struct GatePolicy {
  uint32_t minGapS   = 3600;
  uint8_t  maxPerDay = 3;
};

inline GateVerdict rebootGate(const GateInputs& in, const RebootHistory& h,
                              const GatePolicy& p = GatePolicy()) {
  if (!in.onPack || !in.cebCoilOff) return GateVerdict::NotOnPack;
  if (in.changeover)                return GateVerdict::Changeover;
  if (!in.loadCoilOff)              return GateVerdict::LoadCut;
  if (in.soundActive || in.alarmLatched) return GateVerdict::Sound;

  uint8_t recent = 0;
  for (int i = 0; i < 3; i++) {
    if (!h.epoch[i]) continue;
    const bool known = in.clockTrusted && in.nowEpoch >= h.epoch[i];
    const int64_t age = known ? in.nowEpoch - h.epoch[i] : 0;   // unknown -> treat as just now
    if (i == 0 && age < (int64_t)p.minGapS) return GateVerdict::TooSoon;
    if (age < 86400) ++recent;
  }
  if (recent >= p.maxPerDay) return GateVerdict::DailyCap;
  return GateVerdict::Open;
}

inline void rebootRecord(RebootHistory& h, int64_t nowEpoch) {
  h.epoch[2] = h.epoch[1];
  h.epoch[1] = h.epoch[0];
  h.epoch[0] = nowEpoch > 0 ? nowEpoch : 1;   // 1 = "happened, time unknown"
}

}  // namespace sp
