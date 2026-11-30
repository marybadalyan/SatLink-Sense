#pragma once
#include <math.h>
#include <stdint.h>

// Feature order is shared with tools/train.py and include/model.h. Keep in sync.
#define NF 9
static const char* FEATURE_NAMES[NF] = {
  "rssi", "rssi_trend", "rtt_last", "jitter", "gap",
  "consec_fail", "succ10", "macfail10", "tx_dbm"};

// Rolling health of one link (the "next hop" as seen from this node).
struct LinkStats {
  float rssi = -100, emaFast = NAN, emaSlow = NAN;
  float lastRtt = 0, jitter = 0;
  bool  haveRtt = false;
  int   lastGap = 0;
  uint16_t okBits = 0;  uint8_t okN = 0;    // last 10 delivery outcomes
  uint16_t macBits = 0; uint8_t macN = 0;   // last 10 MAC-layer send results (1 = fail)
  uint8_t  consecFail = 0;
  uint32_t sendFailTotal = 0, retriesTotal = 0, gapTotal = 0;

  void addRssi(int r) {
    rssi = r;
    emaFast = isnan(emaFast) ? r : 0.5f * r + 0.5f * emaFast;
    emaSlow = isnan(emaSlow) ? r : 0.1f * r + 0.9f * emaSlow;
  }
  // + = improving, - = getting worse
  float rssiTrend() const { return isnan(emaFast) ? 0 : emaFast - emaSlow; }

  void addRtt(float rtt) {
    if (haveRtt) jitter += (fabsf(rtt - lastRtt) - jitter) / 16.0f;  // RFC 3550 style
    lastRtt = rtt;
    haveRtt = true;
  }
  void addGap(int g) { lastGap = g; if (g > 0) gapTotal += g; }

  void addOutcome(bool ok) {
    okBits = (okBits << 1) | (ok ? 1 : 0);
    if (okN < 10) okN++;
    consecFail = ok ? 0 : (consecFail < 255 ? consecFail + 1 : 255);
  }
  void addMac(bool ok) {
    macBits = (macBits << 1) | (ok ? 0 : 1);
    if (macN < 10) macN++;
    if (!ok) sendFailTotal++;
  }
  static int popcount10(uint16_t b) { return __builtin_popcount(b & 0x3FF); }
  float succ10() const { return okN ? (float)popcount10(okBits) / okN : 1.0f; }
  float macFail10() const { return macN ? (float)popcount10(macBits) / macN : 0.0f; }

  void snapshot(float txDbm, float* x) const {
    x[0] = rssi;        x[1] = rssiTrend(); x[2] = lastRtt;
    x[3] = jitter;      x[4] = lastGap;     x[5] = consecFail;
    x[6] = succ10();    x[7] = macFail10(); x[8] = txDbm;
  }
};
