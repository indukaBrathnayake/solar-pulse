#pragma once
/* ============================================================
 *  QueueStore - the offline sample queue that cannot jam.
 *
 *  Pure C++ over a tiny filesystem interface (QueueFs), so the same
 *  code runs on the ESP32 (POSIX calls on /littlefs) and in a host
 *  test with an in-memory filesystem that can "lose power" before any
 *  operation (tests/test_queue.cpp).
 *
 *  LAYOUT
 *    /q/NNNNNNNN.jsonl   segment, full resolution, <= segMax bytes
 *    /q/NNNNNNNN.ds      segment already downsampled (keep 1 in keepEvery)
 *    /q/head             "H <L|S> <id> <offset> <seq>"  first unacked line
 *    /q/journal          one in-flight multi-step operation, for recovery
 *    /queue.jsonl        LEGACY single-file queue from earlier firmware,
 *    /queue.pos          and its byte offset. Drained first, migrated into
 *                        segments from its END when space is needed.
 *    /queue.bad          quarantined lines: "<epoch>\t<reason>\t<line>"
 *
 *  Segment ids are 8 decimal digits so name order == id order == age.
 *  New segments count UP from NEW_BASE. Chunks migrated out of the
 *  legacy file count DOWN from NEW_BASE-1, because they are older.
 *  The newest segment is the append target and is never downsampled
 *  or deleted, so ids never go backwards.
 *
 *  LINES are the existing sample JSON with one key added at the end:
 *    {"t":...,"v":...,...,"approx":false,"q":12345}
 *  q is a sequence number that only ever increases (recovered at boot
 *  from the head file, the last line on flash and an NVS floor).
 *
 *  CRASH SAFETY. Every filesystem call is atomic on LittleFS (a file
 *  write commits at close, rename replaces atomically). Multi-step work
 *  (downsampling one segment, migrating one legacy chunk) writes a
 *  journal first and finishes with a rename, so a reset at ANY step
 *  either leaves the old data in place or completes the step at boot.
 *  Nothing is ever lost and nothing acknowledged is presented again.
 *
 *  THREADING. Not internally locked. The firmware calls every method
 *  with its FS mutex held: append() from loopTask, everything else
 *  from netTask, one bounded step at a time.
 * ============================================================ */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

namespace sp {

class QueueFs {
public:
  virtual ~QueueFs() {}
  virtual long size(const char* path) = 0;                                  // -1 if missing
  virtual long read(const char* path, long off, char* buf, long n) = 0;     // bytes, -1 on error
  virtual bool append(const char* path, const char* data, long n) = 0;
  virtual bool writeFile(const char* path, const char* data, long n) = 0;   // create/replace
  virtual bool rename(const char* from, const char* to) = 0;                // atomic replace
  virtual bool remove(const char* path) = 0;                                // true if now absent
  virtual bool truncate(const char* path, long len) = 0;
  virtual bool mkdir(const char* path) = 0;
  typedef void (*ListFn)(void* ctx, const char* name, long size);
  virtual int  list(const char* dir, ListFn fn, void* ctx) = 0;             // entries, -1 on error
  virtual long freeBytes() = 0;                                             // -1 unknown
};

struct QueueConfig {
  const char* dir       = "/q";
  const char* legacy    = "/queue.jsonl";
  const char* legacyPos = "/queue.pos";
  const char* bad       = "/queue.bad";
  uint32_t segMax    = 16384;    // bytes per full-resolution segment
  uint32_t budget    = 327680;   // block-rounded bytes for all queued data
  uint32_t fsReserve = 0;        // free space floor; below it act as over budget
  uint32_t badMax    = 32768;    // /queue.bad rotates to /queue.bad.1 beyond this
  uint32_t blockSize = 4096;     // LittleFS block, for space accounting
  uint8_t  keepEvery = 5;        // downsampling keeps 1 sample in this many
};

enum QBad : uint8_t { QB_NONE = 0, QB_UNPARSEABLE, QB_TOO_LONG, QB_NO_CLOCK, QB_REJECTED, QB_INVALID };

inline const char* qbadName(uint8_t r) {
  switch (r) {
    case QB_UNPARSEABLE: return "unparseable";
    case QB_TOO_LONG:    return "too-long";
    case QB_NO_CLOCK:    return "no-clock";
    case QB_REJECTED:    return "cloud-rejected";
    case QB_INVALID:     return "relay-invalid";
    default:             return "none";
  }
}

static const int QB_MAX_LINES = 32;     // hard ceiling for QUEUE_BATCH
static const int QLINE_MAX    = 255;    // longest acceptable record line

struct QueueBatch {
  uint32_t gen = 0;            // store generation the batch was read at
  bool     legacy = false;
  uint32_t fileId = 0;
  uint32_t from = 0, to = 0;   // byte range in that file
  uint16_t lines = 0;          // lines in [from, to): records, skipped and bad
  uint16_t items = 0;          // records emitted into the items text
  uint32_t seqFrom = 0, seqTo = 0;     // q of the first / last emitted record (0 = none)
  uint32_t lineEnd[QB_MAX_LINES];
  uint32_t lineQ[QB_MAX_LINES];
  int16_t  lineItem[QB_MAX_LINES];     // index into items, -1 if not emitted
  uint8_t  lineBad[QB_MAX_LINES];      // QBad
};

// ---- text helpers: our own flat records only --------------------------
namespace qtext {

inline bool isDigit(char c) { return c >= '0' && c <= '9'; }

// Strict validator for one flat JSON object of "key":scalar pairs, the
// only shape buildSampleJson() ever writes. Anything else is poison.
inline bool flatJsonValid(const char* s, int n) {
  int i = 0;
  auto ws = [&]() { while (i < n && (s[i] == ' ' || s[i] == '\t')) i++; };
  for (int k = 0; k < n; k++) if ((unsigned char)s[k] < 0x20 || (unsigned char)s[k] > 0x7E) return false;
  ws();
  if (i >= n || s[i] != '{') return false;
  i++; ws();
  if (i < n && s[i] == '}') { i++; ws(); return i == n; }
  for (;;) {
    ws();
    if (i >= n || s[i] != '"') return false;
    i++;
    int ks = i;
    while (i < n && s[i] != '"') {
      char c = s[i];
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || isDigit(c) || c == '_')) return false;
      i++;
    }
    if (i >= n || i == ks) return false;
    i++; ws();
    if (i >= n || s[i] != ':') return false;
    i++; ws();
    if (i >= n) return false;
    if (s[i] == '"') {                                  // plain string, no escapes
      i++;
      while (i < n && s[i] != '"') { if (s[i] == '\\') return false; i++; }
      if (i >= n) return false;
      i++;
    } else if (s[i] == 't' || s[i] == 'f' || s[i] == 'n') {
      const char* w = s[i] == 't' ? "true" : s[i] == 'f' ? "false" : "null";
      int L = (int)strlen(w);
      if (i + L > n || strncmp(s + i, w, L) != 0) return false;
      i += L;
    } else {                                            // number
      if (s[i] == '-') i++;
      if (i >= n || !isDigit(s[i])) return false;
      while (i < n && isDigit(s[i])) i++;
      if (i < n && s[i] == '.') { i++; if (i >= n || !isDigit(s[i])) return false; while (i < n && isDigit(s[i])) i++; }
      if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++; if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        if (i >= n || !isDigit(s[i])) return false;
        while (i < n && isDigit(s[i])) i++;
      }
    }
    ws();
    if (i < n && s[i] == ',') { i++; continue; }
    if (i < n && s[i] == '}') { i++; ws(); return i == n; }
    return false;
  }
}

// Value of an integer field: "key":123. Returns false if absent.
inline bool fieldLong(const char* s, int n, const char* key, long long* out, int* valStart = nullptr, int* valEnd = nullptr) {
  char pat[24];
  int pl = snprintf(pat, sizeof(pat), "\"%s\":", key);
  if (pl <= 0 || pl >= (int)sizeof(pat)) return false;
  for (int i = 0; i + pl <= n; i++) {
    if (memcmp(s + i, pat, pl) != 0) continue;
    int j = i + pl;
    int st = j;
    bool neg = false;
    if (j < n && s[j] == '-') { neg = true; j++; }
    if (j >= n || !isDigit(s[j])) return false;
    long long v = 0;
    while (j < n && isDigit(s[j])) { v = v * 10 + (s[j] - '0'); if (v > 1000000000000LL) return false; j++; }
    if (j < n && s[j] == '.') return false;             // not an integer
    *out = neg ? -v : v;
    if (valStart) *valStart = st;
    if (valEnd) *valEnd = j;
    return true;
  }
  return false;
}

inline bool contains(const char* s, int n, const char* needle) {
  int L = (int)strlen(needle);
  for (int i = 0; i + L <= n; i++) if (memcmp(s + i, needle, L) == 0) return true;
  return false;
}

}  // namespace qtext

class QueueStore {
public:
  static const uint32_t NEW_BASE = 50000000UL;
  static const int MAX_SEGS = 96;
  static const int BUF = 4096;            // one maintenance chunk
  static const int CARRY = QLINE_MAX + 1;

  struct Seg { uint32_t id; uint32_t size; uint16_t lines; uint8_t ds; };

  enum class Ack : uint8_t { Ok = 0, Stale, Busy, Io };

  QueueStore(QueueFs& fs, const QueueConfig& c) : fs_(fs), c_(c) {}

  // ---- boot ------------------------------------------------------------
  // seqFloor: last sequence persisted in NVS. legacyPosFallback: the old
  // firmware's committed offset if /queue.pos is missing (it kept a copy
  // in NVS).
  bool begin(uint32_t seqFloor, uint32_t legacyPosFallback) {
    fs_.mkdir(c_.dir);
    recoverJournal();
    scan();
    legacySize_ = fs_.size(c_.legacy);
    legacyPresent_ = legacySize_ >= 0;
    if (!legacyPresent_) legacySize_ = 0;

    uint32_t seqFromHead = 0;
    if (!readHead(&seqFromHead, &seqHigh_)) {
      // First boot after the upgrade: adopt the old firmware's offset.
      headLegacy_ = legacyPresent_;
      headId_ = 0;
      headOff_ = 0;
      if (legacyPresent_) {
        long p = readLegacyPos();
        headOff_ = p >= 0 ? (uint32_t)p : legacyPosFallback;
      }
      writeHead();
    }
    if (!headLegacy_ && legacyPresent_) {           // consumed earlier; finish the removal
      fs_.remove(c_.legacy); fs_.remove(c_.legacyPos);
      legacyPresent_ = false; legacySize_ = 0;
    }
    if (headLegacy_ && !legacyPresent_) { headLegacy_ = false; headId_ = 0; headOff_ = 0; }
    if (headLegacy_ && (long)headOff_ > legacySize_) headOff_ = (uint32_t)legacySize_;
    if (!headLegacy_) {
      // Segments older than the head were acknowledged; a reset came
      // between the acknowledgement and their deletion.
      while (nSegs_ > 0 && segs_[0].id < headId_ && nSegs_ > 1) { removeSegFile(segs_[0]); eraseSeg(0); }
      int hi = findSeg(headId_);
      if (hi >= 0 && headOff_ > segs_[hi].size) headOff_ = segs_[hi].size;
    }
    countAll();
    tailTorn_ = tailIsTorn();
    uint32_t tailQ = lastSeqOnFlash();
    nextSeq_ = seqFloor;
    if (seqFromHead > nextSeq_) nextSeq_ = seqFromHead;
    if (tailQ + 1 > nextSeq_) nextSeq_ = tailQ + 1;
    if (nextSeq_ == 0) nextSeq_ = 1;
    truncateOk_ = probeTruncate();
    normalizeHead();
    writeHead();                                    // persist the recovered sequence floor
    gen_++;
    return true;
  }

  // ---- append (loopTask) -------------------------------------------------
  // rec is one complete JSON object, no newline. q is added here.
  bool append(const char* rec, int n, uint32_t* qOut = nullptr) {
    if (n < 2 || rec[n - 1] != '}' || n > QLINE_MAX - 16) return false;
    char line[QLINE_MAX + 2];
    const uint32_t q = nextSeq_;
    int len = snprintf(line, sizeof(line), "%.*s,\"q\":%lu}\n", n - 1, rec, (unsigned long)q);
    if (len <= 0 || len >= (int)sizeof(line)) return false;
    Seg* t = nSegs_ ? &segs_[nSegs_ - 1] : nullptr;
    // A torn last line (power cut mid-write) is never glued to a new record:
    // the next record starts a fresh segment and the fragment is quarantined.
    if (!t || t->ds || t->id < NEW_BASE || tailTorn_ || t->size + (uint32_t)len > c_.segMax) {
      if (nSegs_ >= MAX_SEGS) return false;          // maintenance must free a slot first
      uint32_t id = (t && t->id >= NEW_BASE) ? t->id + 1 : NEW_BASE;
      if (id <= lastNewId_) id = lastNewId_ + 1;
      Seg s; s.id = id; s.size = 0; s.lines = 0; s.ds = 0;
      segs_[nSegs_++] = s;
      t = &segs_[nSegs_ - 1];
      lastNewId_ = id;
      tailTorn_ = false;
    }
    char path[40];
    segPath(*t, path, sizeof(path));
    if (!fs_.append(path, line, len)) {
      ++ioErrors_;
      long sz = fs_.size(path);                      // a short write may still have landed
      if (sz > 0 && (uint32_t)sz != t->size) { t->size = (uint32_t)sz; tailTorn_ = true; }
      else if (t->size == 0) { nSegs_--; }           // never created
      return false;
    }
    t->size += (uint32_t)len;
    t->lines++;
    nextSeq_ = q + 1;
    if (qOut) *qOut = q;
    return true;
  }

  // Raw line, no validation and no sequence number. Fault injection
  // (NET_FAULT_INJECT) and tests use it to plant a poison record.
  bool appendRaw(const char* text, int n) {
    Seg* t = nSegs_ ? &segs_[nSegs_ - 1] : nullptr;
    if (!t || t->ds || t->id < NEW_BASE) return false;
    char path[40]; segPath(*t, path, sizeof(path));
    if (!fs_.append(path, text, n)) return false;
    t->size += (uint32_t)n;
    for (int i = 0; i < n; i++) if (text[i] == '\n') t->lines++;
    return true;
  }

  // ---- read the next batch (netTask) -----------------------------------------
  // Writes the emitted records, comma separated, into items[0..cap).
  // Returns false only on an I/O error.
  bool peek(QueueBatch& b, int maxLines, long clockAdj, char* items, int cap, int* itemsLen) {
    normalizeHead();
    b = QueueBatch();
    b.gen = gen_;
    b.legacy = headLegacy_;
    b.fileId = headId_;
    b.from = b.to = headOff_;
    *itemsLen = 0;
    if (cap > 0) items[0] = 0;
    if (maxLines > QB_MAX_LINES) maxLines = QB_MAX_LINES;
    char path[40];
    long fsize;
    if (!headFile(path, sizeof(path), &fsize)) return true;      // nothing queued
    uint32_t pos = headOff_;
    int used = 0;
    while (b.lines < maxLines && pos < (uint32_t)fsize) {
      long want = (long)fsize - (long)pos;
      if (want > BUF) want = BUF;
      long got = fs_.read(path, pos, buf_, want);
      if (got <= 0) { ++ioErrors_; return false; }
      if (!memchr(buf_, '\n', got) && pos + (uint32_t)got < (uint32_t)fsize) {
        // 4 kB without a newline is not a record: quarantine it as one line.
        long skip = skipToNewline(path, pos, fsize);
        if (skip <= 0) { ++ioErrors_; return false; }
        pos += (uint32_t)skip;
        addLine(b, pos, 0, QB_TOO_LONG, -1);
        continue;
      }
      long i = 0;
      bool full = false;
      while (i < got && b.lines < maxLines) {
        char* nl = (char*)memchr(buf_ + i, '\n', got - i);
        long lineLen, consume;
        if (nl) { lineLen = nl - (buf_ + i); consume = lineLen + 1; }
        else if (pos + (uint32_t)got >= (uint32_t)fsize) { lineLen = got - i; consume = lineLen; }  // torn tail
        else break;                                                  // re-read from this line
        const uint32_t end = pos + (uint32_t)(i + consume);
        if (!emitLine(b, buf_ + i, (int)lineLen, end, clockAdj, items, cap, &used)) { full = true; break; }
        i += consume;
      }
      pos += (uint32_t)i;
      if (full || i == 0) break;
    }
    b.to = b.lines ? b.lineEnd[b.lines - 1] : b.from;
    *itemsLen = used;
    return true;
  }

  // ---- acknowledge a batch the relay stored in Firebase (netTask) -------------
  // k: lines to consume from the front of the batch. itemReason[i] (may be
  // null) is a QBad code for item i that the relay refused.
  Ack ack(const QueueBatch& b, uint16_t k, const uint8_t* itemReason, uint16_t nItems, int64_t nowEpoch) {
    if (b.gen != gen_ || b.legacy != headLegacy_ || b.fileId != headId_ || b.from != headOff_)
      return Ack::Stale;
    if (migActive_ || (dsActive_ && !headLegacy_ && dsId_ == headId_)) return Ack::Busy;
    if (k > b.lines) k = b.lines;
    if (k == 0) return Ack::Ok;
    char path[40]; long fsize;
    if (!headFile(path, sizeof(path), &fsize)) return Ack::Stale;
    // Quarantine first: a reset after this but before the head moves
    // re-presents the batch and the line may be quarantined twice, which
    // is harmless; the reverse order could lose it.
    for (uint16_t i = 0; i < k; i++) {
      uint8_t why = b.lineBad[i];
      if (!why && b.lineItem[i] >= 0 && itemReason && b.lineItem[i] < (int)nItems) why = itemReason[b.lineItem[i]];
      if (why == QB_NONE || why == QB_NO_CLOCK) continue;
      const uint32_t st = i ? b.lineEnd[i - 1] : b.from;
      quarantine(path, st, b.lineEnd[i], why, nowEpoch);
    }
    uint32_t lastQ = 0;
    for (uint16_t i = 0; i < k; i++) if (b.lineQ[i]) lastQ = b.lineQ[i];
    headOff_ = b.lineEnd[k - 1];
    if (headLegacy_) { legacyRemain_ = legacyRemain_ >= k ? legacyRemain_ - k : 0; }
    else headSkip_ += k;
    if (lastQ && lastQ + 1 > seqHigh_) seqHigh_ = lastQ + 1;
    acked_ += k;
    gen_++;
    normalizeHead();
    writeHead();
    return Ack::Ok;
  }

  // ---- maintenance: ONE bounded step (netTask) ---------------------------------
  // Each call does at most one chunk of I/O. Returns true if more work
  // is pending, so the caller can come back soon instead of in a second.
  bool maintain(int64_t nowEpoch) {
    (void)nowEpoch;
    if (dsActive_) return dsStep();
    if (migActive_) return migStep();
    normalizeHead();
    long bs = fs_.size(c_.bad);
    if (bs > (long)c_.badMax) {
      char old[48]; snprintf(old, sizeof(old), "%s.1", c_.bad);
      fs_.rename(c_.bad, old);
    }
    if (!pressure()) { passActive_ = false; return false; }
    ++pressureSteps_;
    if (legacyPresent_ && truncateOk_ && legacySize_ > (long)headOff_) { migStart(); return true; }
    if (!passActive_) {                                    // plan a pass over the oldest half
      passActive_ = true;
      uint64_t total = usage(), acc = 0;
      passLimitId_ = 0;
      for (int i = 0; i + 1 < nSegs_; i++) {
        acc += blocks(segs_[i].size);
        passLimitId_ = segs_[i].id;
        if (acc * 2 >= total) break;
      }
    }
    for (int i = 0; i + 1 < nSegs_; i++) {
      if (segs_[i].id > passLimitId_) break;
      if (!segs_[i].ds && segs_[i].size > 0) { dsStart(i); return true; }
    }
    // The whole oldest half is already at 1-in-keepEvery: give up the
    // oldest segment. This is the only way data is ever discarded.
    passActive_ = false;
    if (nSegs_ > 1) { dropOldest(); return true; }
    return false;
  }

  // Persist the head now (clean shutdown). Normally written on every ack.
  void flush() { writeHead(); }

  // ---- stats -----------------------------------------------------------------
  uint32_t queued() const {
    uint32_t n = headLegacy_ ? legacyRemain_ : 0;
    for (int i = 0; i < nSegs_; i++) n += segs_[i].lines;
    if (!headLegacy_ && n >= headSkip_) n -= headSkip_;
    return n;
  }
  uint64_t usage() const {
    uint64_t u = legacyPresent_ ? blocks((uint32_t)legacySize_) : 0;
    for (int i = 0; i < nSegs_; i++) u += blocks(segs_[i].size);
    return u;
  }
  uint32_t nextSeq() const      { return nextSeq_; }
  uint32_t headSeq() const      { return seqHigh_; }
  uint32_t gen() const          { return gen_; }
  uint32_t headOffset() const   { return headOff_; }
  uint32_t headFileId() const   { return headLegacy_ ? 0 : headId_; }
  bool     headIsLegacy() const { return headLegacy_; }
  bool     legacyPresent() const{ return legacyPresent_; }
  uint32_t badCount() const     { return badCount_; }
  uint32_t downsampled() const  { return downsampled_; }
  uint32_t dropped() const      { return dropped_; }
  uint32_t migrated() const     { return migratedChunks_; }
  uint32_t ioErrors() const     { return ioErrors_; }
  uint32_t acked() const        { return acked_; }
  int      segments() const     { return nSegs_; }
  bool     busy() const         { return dsActive_ || migActive_; }
  bool     truncateSupported() const { return truncateOk_; }
  void     setBadCount(uint32_t n) { badCount_ = n; }

private:
  // ---- naming ----------------------------------------------------------------
  void segPath(const Seg& s, char* out, int cap) const {
    snprintf(out, cap, "%s/%08lu.%s", c_.dir, (unsigned long)s.id, s.ds ? "ds" : "jsonl");
  }
  void segPathKind(uint32_t id, bool ds, char* out, int cap) const {
    snprintf(out, cap, "%s/%08lu.%s", c_.dir, (unsigned long)id, ds ? "ds" : "jsonl");
  }
  void sub(const char* leaf, char* out, int cap) const { snprintf(out, cap, "%s/%s", c_.dir, leaf); }
  uint64_t blocks(uint32_t sz) const { return ((uint64_t)sz + c_.blockSize - 1) / c_.blockSize * c_.blockSize; }

  // ---- segment table -----------------------------------------------------------
  int findSeg(uint32_t id) const {
    for (int i = 0; i < nSegs_; i++) if (segs_[i].id == id) return i;
    return -1;
  }
  void insertSeg(const Seg& s) {
    if (nSegs_ >= MAX_SEGS) return;
    int i = nSegs_;
    while (i > 0 && segs_[i - 1].id > s.id) { segs_[i] = segs_[i - 1]; i--; }
    segs_[i] = s;
    nSegs_++;
  }
  void eraseSeg(int idx) {
    for (int i = idx; i + 1 < nSegs_; i++) segs_[i] = segs_[i + 1];
    nSegs_--;
  }
  void removeSegFile(const Seg& s) { char p[40]; segPath(s, p, sizeof(p)); fs_.remove(p); }

  // Directory entries are only recorded while the listing is open;
  // files to delete (temporaries, superseded .jsonl) are removed after
  // it closes, so the directory is never modified under an iterator.
  struct ScanCtx { QueueStore* self; char doomed[8][24]; int nDoomed; };
  static void scanCb(void* ctx, const char* name, long size) {
    ScanCtx* sc = (ScanCtx*)ctx;
    QueueStore* q = sc->self;
    const size_t nl = strlen(name);
    auto doom = [&](const char* n) { if (sc->nDoomed < 8) snprintf(sc->doomed[sc->nDoomed++], 24, "%s", n); };
    if (nl && name[nl - 1] == '~') { doom(name); return; }       // interrupted writeFile()
    const char* dot = strchr(name, '.');
    if (!dot || dot - name != 8) return;
    for (int i = 0; i < 8; i++) if (!qtext::isDigit(name[i])) return;
    uint32_t id = (uint32_t)strtoul(name, nullptr, 10);
    const char* ext = dot + 1;
    if (strcmp(ext, "tmp") == 0) { doom(name); return; }
    bool ds = strcmp(ext, "ds") == 0;
    if (!ds && strcmp(ext, "jsonl") != 0) return;
    char other[24];
    int at = q->findSeg(id);
    if (at >= 0) {                                  // both kinds present: the .ds is newer
      snprintf(other, sizeof(other), "%08lu.jsonl", (unsigned long)id);
      doom(other);
      if (ds) { q->segs_[at].ds = 1; q->segs_[at].size = size > 0 ? (uint32_t)size : 0; }
      return;
    }
    Seg s; s.id = id; s.size = size > 0 ? (uint32_t)size : 0; s.lines = 0; s.ds = ds ? 1 : 0;
    q->insertSeg(s);
    if (id >= NEW_BASE && id > q->lastNewId_) q->lastNewId_ = id;
  }
  void scan() {
    nSegs_ = 0;
    ScanCtx ctx;
    ctx.self = this;
    ctx.nDoomed = 0;
    fs_.list(c_.dir, &QueueStore::scanCb, &ctx);
    for (int i = 0; i < ctx.nDoomed; i++) {
      char p[48]; snprintf(p, sizeof(p), "%s/%s", c_.dir, ctx.doomed[i]);
      fs_.remove(p);
    }
  }
  // ---- head ----------------------------------------------------------------------
  // "H <L|S> <id> <offset> <nextSeq> [<ackedSeq>]"
  bool readHead(uint32_t* seqOut, uint32_t* ackedOut) {
    char p[40]; sub("head", p, sizeof(p));
    char t[80];
    long n = fs_.read(p, 0, t, sizeof(t) - 1);
    if (n <= 0) return false;
    t[n] = 0;
    char kind = 0; unsigned long id = 0, off = 0, seq = 0, acked = 0;
    int f = sscanf(t, "H %c %lu %lu %lu %lu", &kind, &id, &off, &seq, &acked);
    if (f < 4) return false;
    if (kind != 'L' && kind != 'S') return false;
    headLegacy_ = kind == 'L';
    headId_ = headLegacy_ ? 0 : (uint32_t)id;
    headOff_ = (uint32_t)off;
    *seqOut = (uint32_t)seq;
    if (ackedOut) *ackedOut = f >= 5 ? (uint32_t)acked : 0;
    if ((uint32_t)seq > headSeqFloor_) headSeqFloor_ = (uint32_t)seq;
    return true;
  }
  // The head file also carries the sequence floor (never below any q
  // already handed out), so a reset can never reuse a sequence number.
  void writeHead() {
    char p[40]; sub("head", p, sizeof(p));
    char t[80];
    uint32_t seq = nextSeq_ > headSeqFloor_ ? nextSeq_ : headSeqFloor_;
    int n = snprintf(t, sizeof(t), "H %c %lu %lu %lu %lu\n", headLegacy_ ? 'L' : 'S',
                     (unsigned long)headId_, (unsigned long)headOff_, (unsigned long)seq, (unsigned long)seqHigh_);
    if (!fs_.writeFile(p, t, n)) ++ioErrors_;
    if (headLegacy_) {                       // keep the old firmware's view in step
      char v[16]; int m = snprintf(v, sizeof(v), "%lu", (unsigned long)headOff_);
      fs_.writeFile(c_.legacyPos, v, m);
    }
  }
  long readLegacyPos() {
    char t[24];
    long n = fs_.read(c_.legacyPos, 0, t, sizeof(t) - 1);
    if (n <= 0) return -1;
    t[n] = 0;
    char* e = nullptr;
    unsigned long v = strtoul(t, &e, 10);
    if (e == t) return -1;
    return (long)v;
  }

  // Path and size of the file the head points into. False if nothing queued.
  bool headFile(char* path, int cap, long* fsize) {
    if (headLegacy_) {
      if (!legacyPresent_) return false;
      snprintf(path, cap, "%s", c_.legacy);
      *fsize = legacySize_;
      return headOff_ < (uint32_t)legacySize_;
    }
    int hi = findSeg(headId_);
    if (hi < 0) return false;
    segPath(segs_[hi], path, cap);
    *fsize = segs_[hi].size;
    return headOff_ < segs_[hi].size;
  }

  // Move the head past fully consumed files. Deletes them.
  void normalizeHead() {
    bool changed = false;
    for (int guard = 0; guard < MAX_SEGS + 2; guard++) {
      if (headLegacy_) {
        if (legacyPresent_ && headOff_ < (uint32_t)legacySize_) break;
        if (migActive_) break;                        // migration owns the legacy file
        if (legacyPresent_) { fs_.remove(c_.legacy); fs_.remove(c_.legacyPos); legacyPresent_ = false; legacySize_ = 0; }
        legacyRemain_ = 0;
        headLegacy_ = false; headId_ = nSegs_ ? segs_[0].id : 0; headOff_ = 0; headSkip_ = 0;
        changed = true;
        continue;
      }
      int hi = findSeg(headId_);
      if (hi < 0) {
        int nx = -1;
        for (int i = 0; i < nSegs_; i++) if (segs_[i].id > headId_) { nx = i; break; }
        if (nx < 0) break;                            // empty queue: head waits for the next segment
        headId_ = segs_[nx].id; headOff_ = 0; headSkip_ = 0; changed = true;
        continue;
      }
      if (headOff_ >= segs_[hi].size && hi + 1 < nSegs_) {
        if (dsActive_ && dsId_ == segs_[hi].id) break;
        removeSegFile(segs_[hi]);
        eraseSeg(hi);
        headId_ = segs_[hi].id; headOff_ = 0; headSkip_ = 0; changed = true;
        continue;
      }
      break;
    }
    if (changed) { gen_++; writeHead(); }
  }

  // ---- counting --------------------------------------------------------------------
  long countLines(const char* path, long from, long to) {
    long n = 0;
    for (long pos = from; pos < to;) {
      long want = to - pos; if (want > BUF) want = BUF;
      long got = fs_.read(path, pos, buf_, want);
      if (got <= 0) break;
      for (long i = 0; i < got; i++) if (buf_[i] == '\n') n++;
      pos += got;
    }
    return n;
  }
  void countAll() {
    char p[40];
    legacyRemain_ = 0;
    if (legacyPresent_ && headLegacy_) legacyRemain_ = (uint32_t)countLines(c_.legacy, headOff_, legacySize_);
    headSkip_ = 0;
    for (int i = 0; i < nSegs_; i++) {
      segPath(segs_[i], p, sizeof(p));
      segs_[i].lines = (uint16_t)countLines(p, 0, segs_[i].size);
      if (!headLegacy_ && segs_[i].id == headId_) headSkip_ = (uint32_t)countLines(p, 0, headOff_);
    }
  }
  bool tailIsTorn() {
    if (!nSegs_) return false;
    const Seg& s = segs_[nSegs_ - 1];
    if (s.size == 0) return false;
    char p[40]; segPath(s, p, sizeof(p));
    char last = 0;
    return fs_.read(p, (long)s.size - 1, &last, 1) == 1 && last != '\n';
  }
  uint32_t lastSeqOnFlash() {
    for (int s = nSegs_ - 1; s >= 0; s--) {
      if (segs_[s].size == 0) continue;
      char p[40]; segPath(segs_[s], p, sizeof(p));
      long sz = segs_[s].size;
      long from = sz > CARRY * 2 ? sz - CARRY * 2 : 0;
      long got = fs_.read(p, from, buf_, sz - from);
      if (got <= 0) continue;
      // last COMPLETE line: a torn tail (no newline) may end in a cut-off
      // "q":12 of "q":124, which would hand out sequence numbers again
      long end = got;
      while (end > 0 && buf_[end - 1] != '\n') end--;
      while (end > 0 && (buf_[end - 1] == '\n' || buf_[end - 1] == '\r')) end--;
      long st = end;
      while (st > 0 && buf_[st - 1] != '\n') st--;
      long long q = 0;
      if (end > st && qtext::fieldLong(buf_ + st, (int)(end - st), "q", &q) && q > 0) return (uint32_t)q;
    }
    return seqHigh_ ? seqHigh_ - 1 : 0;
  }

  // ---- batch line handling ---------------------------------------------------------------
  void addLine(QueueBatch& b, uint32_t end, uint32_t q, uint8_t bad, int item) {
    b.lineEnd[b.lines] = end;
    b.lineQ[b.lines] = q;
    b.lineBad[b.lines] = bad;
    b.lineItem[b.lines] = (int16_t)item;
    b.lines++;
  }
  long skipToNewline(const char* path, uint32_t pos, long fsize) {
    long off = 0;
    while ((long)pos + off < fsize) {
      long want = fsize - (long)pos - off; if (want > BUF) want = BUF;
      long got = fs_.read(path, (long)pos + off, buf_, want);
      if (got <= 0) { ++ioErrors_; return -1; }
      char* nl = (char*)memchr(buf_, '\n', got);
      if (nl) return off + (nl - buf_) + 1;
      off += got;
    }
    return off;
  }
  // false = items buffer is full; the line was NOT consumed
  bool emitLine(QueueBatch& b, const char* s, int n, uint32_t end, long clockAdj,
                char* items, int cap, int* used) {
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == ' ')) n--;
    long long q = 0;
    if (n > QLINE_MAX) { addLine(b, end, 0, QB_TOO_LONG, -1); return true; }
    if (n < 10) { addLine(b, end, 0, QB_NO_CLOCK, -1); return true; }      // old firmware's silent skip
    if (!qtext::flatJsonValid(s, n)) { addLine(b, end, 0, QB_UNPARSEABLE, -1); return true; }
    long long t = 0; int ts = 0, te = 0;
    if (!qtext::fieldLong(s, n, "t", &t, &ts, &te)) { addLine(b, end, 0, QB_UNPARSEABLE, -1); return true; }
    int qs = 0, qe = 0;
    const bool hasQ = qtext::fieldLong(s, n, "q", &q, &qs, &qe);
    // Items leave the device in the locked sample format: the store's own
    // ",\"q\":N" suffix is cut here (the sequence goes out in the batch's
    // separate "q" array), and an approximate time gets clockAdj added.
    int cut0 = -1, cut1 = -1;
    if (hasQ && qs >= 5 && memcmp(s + qs - 5, ",\"q\":", 5) == 0) { cut0 = qs - 5; cut1 = qe; }
    const bool adj = clockAdj && qtext::contains(s, n, "\"approx\":true");
    if (adj) t += clockAdj;
    char tmp[QLINE_MAX + 24];
    const char* out = s; int outLen = n;
    if (adj || cut0 >= 0) {
      int ra[2], rb[2]; bool rt[2]; int nr = 0;
      if (adj) { ra[nr] = ts; rb[nr] = te; rt[nr] = true; nr++; }
      if (cut0 >= 0 && (!adj || cut1 <= ts || cut0 >= te)) { ra[nr] = cut0; rb[nr] = cut1; rt[nr] = false; nr++; }
      if (nr == 2 && ra[1] < ra[0]) {
        int x = ra[0]; ra[0] = ra[1]; ra[1] = x; x = rb[0]; rb[0] = rb[1]; rb[1] = x;
        bool y = rt[0]; rt[0] = rt[1]; rt[1] = y;
      }
      int m = 0, pos = 0; bool ok = true;
      for (int r = 0; r <= nr && ok; r++) {
        const int a = r < nr ? ra[r] : n;
        if (a - pos > 0) {
          if (m + (a - pos) >= (int)sizeof(tmp)) { ok = false; break; }
          memcpy(tmp + m, s + pos, a - pos); m += a - pos;
        }
        if (r == nr) break;
        if (rt[r]) {
          int w = snprintf(tmp + m, sizeof(tmp) - m, "%lld", t);
          if (w <= 0 || w >= (int)sizeof(tmp) - m) { ok = false; break; }
          m += w;
        }
        pos = rb[r];
      }
      if (ok && m > 0) { out = tmp; outLen = m; }
    }
    if (t < 1700000000LL) { addLine(b, end, (uint32_t)q, QB_NO_CLOCK, -1); return true; }
    const int need = outLen + (b.items ? 1 : 0);
    if (*used + need + 1 > cap) {
      if (b.items == 0) { addLine(b, end, (uint32_t)q, QB_TOO_LONG, -1); return true; }  // can never fit
      return false;
    }
    if (b.items) items[(*used)++] = ',';
    memcpy(items + *used, out, outLen);
    *used += outLen;
    items[*used] = 0;
    addLine(b, end, (uint32_t)q, QB_NONE, b.items);
    if (q) { if (!b.seqFrom) b.seqFrom = (uint32_t)q; b.seqTo = (uint32_t)q; }
    b.items++;
    return true;
  }

  void quarantine(const char* path, uint32_t st, uint32_t en, uint8_t why, int64_t nowEpoch) {
    char hdr[48];
    int h = snprintf(hdr, sizeof(hdr), "%lld\t%s\t", (long long)nowEpoch, qbadName(why));
    long len = (long)en - (long)st;
    if (len > 200) len = 200;                        // a bounded excerpt is enough evidence
    char line[48 + 202];
    memcpy(line, hdr, h);
    long got = len > 0 ? fs_.read(path, st, line + h, len) : 0;
    if (got < 0) got = 0;
    while (got > 0 && (line[h + got - 1] == '\n' || line[h + got - 1] == '\r')) got--;
    line[h + got] = '\n';
    fs_.append(c_.bad, line, h + got + 1);
    ++badCount_;
  }

  // ---- space ------------------------------------------------------------------------
  bool pressure() {
    if (usage() > c_.budget) return true;
    if (c_.fsReserve) { long f = fs_.freeBytes(); if (f >= 0 && (uint32_t)f < c_.fsReserve) return true; }
    if (nSegs_ >= MAX_SEGS - 2) return true;
    return false;
  }
  void dropOldest() {
    Seg s = segs_[0];
    uint32_t lost = s.lines;
    if (!headLegacy_ && headId_ == s.id) { lost = s.lines > headSkip_ ? s.lines - headSkip_ : 0; headSkip_ = 0; }
    removeSegFile(s);
    eraseSeg(0);
    dropped_ += lost;
    if (!headLegacy_ && headId_ == s.id) { headId_ = nSegs_ ? segs_[0].id : 0; headOff_ = 0; }
    gen_++;
    writeHead();
  }

  // ---- journal -----------------------------------------------------------------------
  void writeJournal(const char* text) { char p[40]; sub("journal", p, sizeof(p)); fs_.writeFile(p, text, (long)strlen(text)); }
  void clearJournal() { char p[40]; sub("journal", p, sizeof(p)); fs_.remove(p); }
  void recoverJournal() {
    char p[40]; sub("journal", p, sizeof(p));
    char t[80];
    long n = fs_.read(p, 0, t, sizeof(t) - 1);
    if (n <= 0) return;
    t[n] = 0;
    char kind = 0; unsigned long id = 0, a = 0, b = 0;
    int f = sscanf(t, "%c %lu %lu %lu", &kind, &id, &a, &b);
    char tmp[40]; snprintf(tmp, sizeof(tmp), "%s/%08lu.tmp", c_.dir, id);
    if (kind == 'D' && f >= 2) {
      char ds[40], js[40];
      segPathKind((uint32_t)id, true, ds, sizeof(ds));
      segPathKind((uint32_t)id, false, js, sizeof(js));
      if (fs_.size(ds) >= 0) {
        fs_.remove(js);
        // The .ds holds only lines from the head on (acks to this
        // segment are refused while it is downsampled), so the head
        // restarts at offset 0 of the new file.
        uint32_t seq = 0, acked = 0;
        if (readHead(&seq, &acked) && !headLegacy_ && headId_ == (uint32_t)id && headOff_ != 0) {
          headOff_ = 0; seqHigh_ = acked; writeHead();
        }
      } else {
        fs_.remove(tmp);
      }
    } else if (kind == 'M' && f >= 4) {
      char js[40]; segPathKind((uint32_t)id, false, js, sizeof(js));
      if (fs_.size(js) >= 0) {
        long ls = fs_.size(c_.legacy);
        if (ls > (long)a) fs_.truncate(c_.legacy, (long)a);
      } else {
        fs_.remove(tmp);
      }
    }
    fs_.remove(p);
  }

  // ---- downsampling one segment ---------------------------------------------------------
  void dsStart(int idx) {
    const Seg& s = segs_[idx];
    dsId_ = s.id;
    dsPos_ = (!headLegacy_ && headId_ == s.id) ? headOff_ : 0;
    dsSeen_ = dsKept_ = 0;
    char tmp[40]; snprintf(tmp, sizeof(tmp), "%s/%08lu.tmp", c_.dir, (unsigned long)dsId_);
    fs_.remove(tmp);
    fs_.writeFile(tmp, "", 0);
    char j[32]; snprintf(j, sizeof(j), "D %lu\n", (unsigned long)dsId_);
    writeJournal(j);
    dsActive_ = true;
  }
  bool dsStep() {
    int idx = findSeg(dsId_);
    char tmp[40]; snprintf(tmp, sizeof(tmp), "%s/%08lu.tmp", c_.dir, (unsigned long)dsId_);
    if (idx < 0) { fs_.remove(tmp); clearJournal(); dsActive_ = false; return true; }
    Seg& s = segs_[idx];
    char src[40]; segPath(s, src, sizeof(src));
    if (dsPos_ < s.size) {
      long want = (long)s.size - (long)dsPos_; if (want > BUF) want = BUF;
      long got = fs_.read(src, dsPos_, buf_, want);
      if (got <= 0) { ++ioErrors_; return true; }
      // Kept lines are compacted to the front of buf_ in place (o <= i
      // always), so no second 4 kB buffer is needed on netTask's stack.
      long o = 0, i = 0;
      const uint32_t seen0 = dsSeen_, kept0 = dsKept_;
      while (i < got) {
        char* nl = (char*)memchr(buf_ + i, '\n', got - i);
        long L;
        if (nl) L = nl - (buf_ + i) + 1;
        else if (dsPos_ + got >= s.size) L = got - i;           // torn tail
        else if (i == 0) { L = got; }                           // garbage without newline: drop
        else break;
        bool keep = (dsSeen_ % c_.keepEvery) == 0 && L <= QLINE_MAX + 1 && L > 1 && buf_[i + L - 1] == '\n';
        if (keep) { if (o != i) memmove(buf_ + o, buf_ + i, L); o += L; dsKept_++; }
        dsSeen_++;
        i += L;
      }
      if (o > 0 && !fs_.append(tmp, buf_, o)) {                   // retried next step from dsPos_
        dsSeen_ = seen0; dsKept_ = kept0; ++ioErrors_; return true;
      }
      dsPos_ += (uint32_t)i;
      return true;
    }
    // finish: the .ds replaces the .jsonl atomically, then the head moves
    char dsn[40]; segPathKind(dsId_, true, dsn, sizeof(dsn));
    if (!fs_.rename(tmp, dsn)) { ++ioErrors_; return true; }
    char js[40]; segPathKind(dsId_, false, js, sizeof(js));
    fs_.remove(js);
    const bool wasHead = !headLegacy_ && headId_ == dsId_;
    const uint32_t before = wasHead ? (s.lines > headSkip_ ? s.lines - headSkip_ : 0) : s.lines;
    long nsz = fs_.size(dsn);
    s.size = nsz > 0 ? (uint32_t)nsz : 0;
    s.ds = 1;
    s.lines = (uint16_t)dsKept_;
    downsampled_ += before > dsKept_ ? before - dsKept_ : 0;
    if (wasHead) { headOff_ = 0; headSkip_ = 0; }
    gen_++;
    writeHead();
    clearJournal();
    dsActive_ = false;
    return true;
  }

  // ---- migrating the legacy file into segments, from its end --------------------------
  bool probeTruncate() {
    char p[40]; sub("trunc.chk", p, sizeof(p));
    if (!fs_.writeFile(p, "ab", 2)) return false;
    bool ok = fs_.truncate(p, 1) && fs_.size(p) == 1;
    fs_.remove(p);
    return ok;
  }
  void migStart() {
    const long end = legacySize_;
    long start = (end - (long)headOff_ <= (long)c_.segMax) ? (long)headOff_ : end - (long)c_.segMax;
    if (start > (long)headOff_) {                     // align to the start of a line
      long w0 = start - CARRY > (long)headOff_ ? start - CARRY : (long)headOff_;
      long got = fs_.read(c_.legacy, w0, buf_, start - w0);
      long k = got > 0 ? got : 0;
      while (k > 0 && buf_[k - 1] != '\n') k--;
      start = k > 0 ? w0 + k : (long)headOff_;
    }
    uint32_t low = NEW_BASE;
    for (int i = 0; i < nSegs_; i++) if (segs_[i].id < low) low = segs_[i].id;
    migId_ = low - 1;
    migStart_ = (uint32_t)start; migEnd_ = (uint32_t)end; migPos_ = migStart_; migLines_ = 0;
    char tmp[40]; snprintf(tmp, sizeof(tmp), "%s/%08lu.tmp", c_.dir, (unsigned long)migId_);
    fs_.remove(tmp);
    fs_.writeFile(tmp, "", 0);
    char j[64]; snprintf(j, sizeof(j), "M %lu %lu %lu\n", (unsigned long)migId_, (unsigned long)migStart_, (unsigned long)migEnd_);
    writeJournal(j);
    migActive_ = true;
  }
  bool migStep() {
    char tmp[40]; snprintf(tmp, sizeof(tmp), "%s/%08lu.tmp", c_.dir, (unsigned long)migId_);
    if (migPos_ < migEnd_) {
      long want = (long)migEnd_ - (long)migPos_; if (want > BUF) want = BUF;
      long got = fs_.read(c_.legacy, migPos_, buf_, want);
      if (got <= 0) { ++ioErrors_; return true; }
      if (!fs_.append(tmp, buf_, got)) { ++ioErrors_; return true; }
      for (long i = 0; i < got; i++) if (buf_[i] == '\n') migLines_++;
      migPos_ += (uint32_t)got;
      return true;
    }
    char js[40]; segPathKind(migId_, false, js, sizeof(js));
    if (!fs_.rename(tmp, js)) { ++ioErrors_; return true; }
    Seg s; s.id = migId_; s.size = migEnd_ - migStart_; s.lines = (uint16_t)migLines_; s.ds = 0;
    insertSeg(s);
    legacyRemain_ = legacyRemain_ >= migLines_ ? legacyRemain_ - migLines_ : 0;
    if (migStart_ <= headOff_) {                       // the last chunk: legacy is empty now
      headLegacy_ = false; headId_ = migId_; headOff_ = 0; headSkip_ = 0;
      writeHead();
      fs_.remove(c_.legacy); fs_.remove(c_.legacyPos);
      legacyPresent_ = false; legacySize_ = 0; legacyRemain_ = 0;
    } else {
      if (!fs_.truncate(c_.legacy, migStart_)) { ++ioErrors_; truncateOk_ = false; }
      legacySize_ = migStart_;
    }
    clearJournal();
    migActive_ = false;
    migratedChunks_++;
    gen_++;
    return true;
  }

  QueueFs& fs_;
  QueueConfig c_;
  Seg segs_[MAX_SEGS];
  int nSegs_ = 0;
  char buf_[BUF + CARRY];
  // head
  bool headLegacy_ = false;
  uint32_t headId_ = 0, headOff_ = 0, headSkip_ = 0;
  // legacy
  bool legacyPresent_ = false;
  long legacySize_ = 0;
  uint32_t legacyRemain_ = 0;
  // sequence
  uint32_t nextSeq_ = 1, seqHigh_ = 0, lastNewId_ = 0, headSeqFloor_ = 0;
  bool tailTorn_ = false;
  uint32_t gen_ = 0;
  // maintenance state
  bool passActive_ = false; uint32_t passLimitId_ = 0;
  bool dsActive_ = false; uint32_t dsId_ = 0, dsPos_ = 0, dsSeen_ = 0, dsKept_ = 0;
  bool migActive_ = false; uint32_t migId_ = 0, migStart_ = 0, migEnd_ = 0, migPos_ = 0, migLines_ = 0;
  bool truncateOk_ = false;
  // counters
  uint32_t badCount_ = 0, downsampled_ = 0, dropped_ = 0, migratedChunks_ = 0;
  uint32_t ioErrors_ = 0, acked_ = 0, pressureSteps_ = 0;
};

}  // namespace sp
