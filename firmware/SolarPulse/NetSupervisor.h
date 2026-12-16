#pragma once
/* ============================================================
 *  NetSupervisor - the ONE place that decides how to repair Wi-Fi.
 *
 *  Pure C++ (stdint only). No Arduino, no ESP-IDF, no clock of its
 *  own: netTask feeds it observations and millis(), and executes the
 *  single action it returns. That makes every decision reproducible
 *  in a host test with simulated time (tests/test_netsupervisor.cpp).
 *
 *  Layers, evaluated by netTask every NET_EVAL_MS:
 *    L1 associated to the AP
 *    L2 LAN: valid IPv4 + gateway, and the gateway ANSWERS a probe
 *    L3 DNS resolves FIREBASE_HOST                  (upstream, info)
 *    L4 TCP to a literal IP:443                     (upstream, info)
 *    L5 the PC relay polled /api/live recently      (info only)
 *
 *  Only L1/L2 can start the repair ladder. L3/L4 failing while L2 is
 *  healthy is an UPSTREAM fault (ISP, router WAN): logged, never
 *  repaired by reconnecting, never a reboot. L5 never does anything.
 *
 *  Zombie link: associated with an address, but the gateway stops
 *  answering. zombieFails consecutive failed probes, gwProbeMs apart,
 *  mark the link DOWN with the outage dated from the first failure.
 *  Armed only once this router has answered a probe at least once,
 *  so a router that silently drops our probe can never cause repairs.
 *
 *  Quick retry: the first disconnect EVENT of an outage gets one
 *  immediate reconnect (what the Arduino auto-reconnect used to do,
 *  now owned here). It is not a ladder step and does not repeat.
 *
 *  Ladder (all times measured from the start of the outage):
 *    step 1  >= step1Ms        soft reconnect, repeated every
 *                              step1RepeatMs, never while a join is
 *                              still in flight
 *    step 2  >= step2Ms        station restart, then again after
 *                              step2GapMs[0..2], then every
 *                              step2GapTailMs
 *    step 3  >= step3Ms        controlled reboot REQUEST. The caller
 *                              runs it through the safe gate; when the
 *                              gate defers, the request repeats every
 *                              rebootRecheckMs while step 2 continues.
 *
 *  While a new link is being proven (associated, address, not a zombie)
 *  the ladder holds for up to verifyHoldMs: a reconnect would only restart
 *  the proof.
 *
 *  The outage only ends when L2 is PROVEN (a gateway probe answered on
 *  the current association), or, on a router that never answers
 *  probes, after the link has held for unverifiedGraceMs. A link that
 *  re-associates and immediately goes zombie again therefore keeps
 *  climbing the ladder instead of restarting it from zero.
 * ============================================================ */
#include <stdint.h>

namespace sp {

enum class NetAction : uint8_t { None = 0, QuickRetry, SoftReconnect, StationRestart, Reboot };

inline const char* netActionName(NetAction a) {
  switch (a) {
    case NetAction::QuickRetry:     return "quick-retry";
    case NetAction::SoftReconnect:  return "soft-reconnect";
    case NetAction::StationRestart: return "station-restart";
    case NetAction::Reboot:         return "reboot";
    default:                        return "none";
  }
}
enum class NetProbe  : uint8_t { None = 0, Gateway, Upstream };
enum class Tri       : uint8_t { Unknown = 0, Up, Down };

struct NetSupervisorConfig {
  uint32_t gwProbeMs         = 20000;    // gateway probe spacing
  uint8_t  zombieFails       = 3;        // consecutive failures -> link down
  uint32_t upstreamProbeMs   = 60000;    // L3/L4 probe spacing while L2 is healthy
  uint32_t unverifiedGraceMs = 60000;    // see header: probe-less routers
  uint32_t verifyHoldMs      = 120000;   // no ladder action while a fresh link is being proven
  uint32_t step1Ms           = 30000;
  uint32_t step1RepeatMs     = 30000;
  uint32_t step2Ms           = 180000;
  uint32_t step2GapMs[3]     = {180000, 300000, 600000};
  uint32_t step2GapTailMs    = 600000;
  uint32_t step3Ms           = 1200000;
  uint32_t rebootRecheckMs   = 60000;
  uint32_t joinTimeoutMs     = 20000;    // a join with no result for this long is over
  uint32_t relayStaleMs      = 300000;   // L5
};

class NetSupervisor {
public:
  explicit NetSupervisor(const NetSupervisorConfig& c = NetSupervisorConfig()) : c_(c) {}

  // ---- observations -------------------------------------------------
  // Every pass. associated = L1. ipValid = usable IPv4 AND gateway.
  void observeLink(uint32_t now, bool associated, bool ipValid) {
    const bool linked = associated && ipValid;
    if (!started_) { started_ = true; outageSince_ = now; outage_ = true; }
    if (linked != linked_ || associated != assoc_) {
      // Any change of association or address starts a fresh link: its
      // gateway has to prove itself again, and a zombie verdict about
      // the previous association no longer applies.
      gwFails_ = 0;
      gwOkThisLink_ = false;
      zombie_ = false;
      gw_ = Tri::Unknown;
      lastGwProbe_ = 0; gwProbeDue_ = linked;   // probe a new link at once
      linkSince_ = linked ? now : 0;
      dns_ = Tri::Unknown; tcp_ = Tri::Unknown;
      lastUpProbe_ = 0; upProbeDue_ = linked;
      if (!linked && !outage_) { outage_ = true; outageSince_ = now; }
    }
    if (linked) joining_ = false;             // a join that produced an address is over
    assoc_ = associated;
    linked_ = linked;
    evaluate(now);
  }

  void joinStarted(uint32_t now) { joining_ = true; joinAt_ = now; }
  void joinFailed()              { joining_ = false; }

  void disconnected(int reason) {
    lastReason_ = reason; joining_ = false; ++disconnects_;
    if (!quickUsed_) quickDue_ = true;
  }

  void gatewayResult(uint32_t now, bool reachable) {
    lastGwProbe_ = now; gwProbeDue_ = false;
    gw_ = reachable ? Tri::Up : Tri::Down;
    if (reachable) {
      gwFails_ = 0;
      gwTrusted_ = true;
      gwOkThisLink_ = true;
      zombie_ = false;
    } else {
      if (gwFails_ == 0) gwFirstFail_ = now;
      if (gwFails_ < 255) ++gwFails_;
      if (gwTrusted_ && linked_ && gwFails_ >= c_.zombieFails && !zombie_) {
        zombie_ = true;
        ++zombies_;
        if (!outage_) { outage_ = true; outageSince_ = gwFirstFail_; }
      }
    }
    evaluate(now);
  }

  void dnsResult(uint32_t now, bool ok) { dns_ = ok ? Tri::Up : Tri::Down; lastUpProbe_ = now; upProbeDue_ = false; }
  void tcpResult(uint32_t now, bool ok) { tcp_ = ok ? Tri::Up : Tri::Down; lastUpProbe_ = now; upProbeDue_ = false; }
  void relayPolled(uint32_t now)        { relayAt_ = now; relaySeen_ = true; }

  // ---- decisions -----------------------------------------------------
  // Which probe netTask should run now (at most one kind per pass).
  // Upstream means: run the DNS lookup and the literal-IP TCP connect,
  // then report both through dnsResult() and tcpResult().
  NetProbe probeDue(uint32_t now) const {
    if (!linked_) return NetProbe::None;
    if (gwProbeDue_ || now - lastGwProbe_ >= c_.gwProbeMs) return NetProbe::Gateway;
    if (!l2Healthy_) return NetProbe::None;                 // upstream only on a proven LAN
    if (upProbeDue_ || now - lastUpProbe_ >= c_.upstreamProbeMs) return NetProbe::Upstream;
    return NetProbe::None;
  }

  // The repair ladder. Returns at most one action per call.
  NetAction step(uint32_t now) {
    evaluate(now);
    if (!outage_) { quickDue_ = false; return NetAction::None; }
    const uint32_t out = now - outageSince_;

    // Associated with an address and not (yet) a zombie: the link is
    // being proven (gateway probe, or the grace for routers that never
    // answer). Reconnecting now would only restart that proof, so hold
    // the ladder; the outage clock keeps running. Bounded, in case the
    // probe itself cannot run.
    if (linked_ && !zombie_ && now - linkSince_ < c_.verifyHoldMs) { quickDue_ = false; return NetAction::None; }

    if (quickDue_ && !joining(now)) {
      quickDue_ = false;
      quickUsed_ = true;
      ++quickRetries_;
      return NetAction::QuickRetry;
    }

    if (out >= c_.step3Ms) {
      if (!rebootPending_) { rebootPending_ = true; nextRebootAt_ = now; }
      ladder_ = 3;
      if ((int32_t)(now - nextRebootAt_) >= 0) {
        nextRebootAt_ = now + c_.rebootRecheckMs;
        ++rebootRequests_;
        return NetAction::Reboot;
      }
      // fall through: step 2 keeps running while the gate defers
    }
    if (out >= c_.step2Ms) {
      if (!restartArmed_) { restartArmed_ = true; nextRestartAt_ = outageSince_ + c_.step2Ms; }
      if ((int32_t)(now - nextRestartAt_) >= 0 && !joining(now)) {
        const uint32_t gap = restartIdx_ < 3 ? c_.step2GapMs[restartIdx_] : c_.step2GapTailMs;
        if (restartIdx_ < 255) ++restartIdx_;
        nextRestartAt_ = now + gap;
        if (ladder_ < 2) ladder_ = 2;
        ++restarts_;
        lastSoftAt_ = now;                     // the restart is also a fresh join
        return NetAction::StationRestart;
      }
    }
    if (out >= c_.step1Ms && !joining(now) &&
        (!softDone_ || now - lastSoftAt_ >= c_.step1RepeatMs)) {
      softDone_ = true;
      lastSoftAt_ = now;
      if (ladder_ < 1) ladder_ = 1;
      ++softReconnects_;
      return NetAction::SoftReconnect;
    }
    return NetAction::None;
  }

  // ---- state for reporting -------------------------------------------
  bool     joining(uint32_t now) const { return joining_ && now - joinAt_ < c_.joinTimeoutMs; }
  bool     lanUp() const          { return l2Healthy_; }
  bool     outage() const         { return outage_; }
  uint32_t outageMs(uint32_t now) const { return outage_ ? now - outageSince_ : 0; }
  uint8_t  ladderStep() const     { return outage_ ? ladder_ : 0; }
  bool     zombie() const         { return zombie_; }
  bool     upstreamFault() const  { return l2Healthy_ && (dns_ == Tri::Down || tcp_ == Tri::Down); }
  bool     coexBalanced() const   { return outage_ && ladder_ >= 1; }
  bool     rebootPending() const  { return outage_ && rebootPending_; }
  Tri      l1() const { return assoc_ ? Tri::Up : Tri::Down; }
  Tri      l2() const { return !linked_ ? Tri::Down : l2Healthy_ ? Tri::Up : zombie_ ? Tri::Down : Tri::Unknown; }
  Tri      gateway() const { return gw_; }
  Tri      dns() const { return dns_; }
  Tri      tcp() const { return tcp_; }
  Tri      relay(uint32_t now) const {
    return !relaySeen_ ? Tri::Unknown : (now - relayAt_ < c_.relayStaleMs ? Tri::Up : Tri::Down);
  }
  uint32_t relayAgeMs(uint32_t now) const { return relaySeen_ ? now - relayAt_ : 0xFFFFFFFFu; }
  int      lastReason() const     { return lastReason_; }
  bool     gatewayTrusted() const { return gwTrusted_; }
  uint32_t softReconnects() const { return softReconnects_; }
  uint32_t stationRestarts() const{ return restarts_; }
  uint32_t rebootRequests() const { return rebootRequests_; }
  uint32_t zombieCount() const    { return zombies_; }
  uint32_t disconnects() const    { return disconnects_; }
  uint32_t quickRetries() const   { return quickRetries_; }

private:
  void evaluate(uint32_t now) {
    const bool proven = linked_ && !zombie_ &&
                        (gwOkThisLink_ || (!gwTrusted_ && now - linkSince_ >= c_.unverifiedGraceMs));
    l2Healthy_ = proven;
    if (proven && outage_) {
      outage_ = false;
      ladder_ = 0;
      softDone_ = false;
      restartArmed_ = false;
      restartIdx_ = 0;
      rebootPending_ = false;
      quickUsed_ = false;
      quickDue_ = false;
    }
    if (!proven && !outage_ && (!linked_ || zombie_)) {
      outage_ = true;
      outageSince_ = zombie_ ? gwFirstFail_ : now;
    }
  }

  NetSupervisorConfig c_;
  bool started_ = false;
  bool assoc_ = false, linked_ = false, l2Healthy_ = false;
  bool outage_ = false;
  uint32_t outageSince_ = 0, linkSince_ = 0;
  bool joining_ = false; uint32_t joinAt_ = 0;
  // gateway / zombie
  Tri gw_ = Tri::Unknown;
  bool gwTrusted_ = false, gwOkThisLink_ = false, zombie_ = false, gwProbeDue_ = false;
  uint8_t gwFails_ = 0; uint32_t gwFirstFail_ = 0, lastGwProbe_ = 0;
  // upstream
  Tri dns_ = Tri::Unknown, tcp_ = Tri::Unknown;
  bool upProbeDue_ = false; uint32_t lastUpProbe_ = 0;
  // relay (L5)
  bool relaySeen_ = false; uint32_t relayAt_ = 0;
  // ladder
  uint8_t ladder_ = 0;
  bool softDone_ = false; uint32_t lastSoftAt_ = 0;
  bool restartArmed_ = false; uint8_t restartIdx_ = 0; uint32_t nextRestartAt_ = 0;
  bool rebootPending_ = false; uint32_t nextRebootAt_ = 0;
  bool quickDue_ = false, quickUsed_ = false;
  // counters
  int lastReason_ = -1;
  uint32_t softReconnects_ = 0, restarts_ = 0, rebootRequests_ = 0, zombies_ = 0, disconnects_ = 0;
  uint32_t quickRetries_ = 0;
};

}  // namespace sp
