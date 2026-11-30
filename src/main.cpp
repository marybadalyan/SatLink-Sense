// SatLink-Sense minimal firmware.
//   GROUND : sends DATA to SAT-2 via SAT-1, waits for ACK, retries, logs one CSV line per send.
//   SAT1   : relays both ways with store-and-forward queues; also measures its hop to SAT-2,
//            logs CSV and runs the delivery model on-board.
//   SAT2   : receives DATA, tracks sequence gaps, sends ACK back.
//
// Serial commands (any node):  c <condition> | s <session> | p <tx dBm 2..20> | h (CSV header)
//                              m (show MAC) | x (ground: pause/resume)

#include <Arduino.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_arduino_version.h>
#include "config.h"
#include "protocol.h"
#include "link_stats.h"
#include "model.h"

static const char* ROLE_NAME[] = {"GROUND", "SAT1", "SAT2"};

// ---------------------------------------------------------------- session tags
static char gCondition[24] = "clear";
static char gSession[32]   = "none";
static float gTxDbm        = 20;

// ---------------------------------------------------------------- radio callbacks -> loop
struct RxItem { Packet pkt; uint8_t from[6]; int8_t rssi; };
static QueueHandle_t rxQ;
static volatile bool txDone = false, txOk = false;

static void handleRaw(const uint8_t* mac, const uint8_t* data, int len, int rssi) {
  if (len != sizeof(Packet)) return;
  RxItem it;
  memcpy(&it.pkt, data, sizeof(Packet));
  memcpy(it.from, mac, 6);
  it.rssi = rssi;
  xQueueSend(rxQ, &it, 0);
}

#if ESP_ARDUINO_VERSION_MAJOR >= 3
static void onRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
  handleRaw(info->src_addr, data, len, info->rx_ctrl->rssi);
}
#else
// Core 2.x doesn't give RSSI to the ESP-NOW callback: sniff it in promiscuous mode.
static volatile int8_t gSniffRssi = -100;
static void sniff(void* buf, wifi_promiscuous_pkt_type_t type) {
  if (type != WIFI_PKT_MGMT) return;
  auto* p = (const wifi_promiscuous_pkt_t*)buf;
  const uint8_t* addr2 = p->payload + 10;  // transmitter address
  if (!memcmp(addr2, MAC_GROUND, 6) || !memcmp(addr2, MAC_SAT1, 6) || !memcmp(addr2, MAC_SAT2, 6))
    gSniffRssi = p->rx_ctrl.rssi;
}
static void onRecv(const uint8_t* mac, const uint8_t* data, int len) {
  handleRaw(mac, data, len, gSniffRssi);
}
#endif

// Signature of the send callback changed across IDF versions; let the compiler pick.
template <typename T>
static void onSent(T, esp_now_send_status_t status) {
  txOk = (status == ESP_NOW_SEND_SUCCESS);
  txDone = true;
}

// ---------------------------------------------------------------- store-and-forward outbox
struct Outbox {
  const uint8_t* mac;
  uint8_t maxTries;              // 0 = keep trying until TTL (store-and-forward)
  Packet q[OUTBOX_CAP];
  uint32_t at[OUTBOX_CAP];
  uint8_t head = 0, n = 0, tries = 0;
  uint32_t nextTry = 0;

  Outbox(const uint8_t* m, uint8_t t) : mac(m), maxTries(t) {}
  Packet& front() { return q[head]; }
  void pop() { head = (head + 1) % OUTBOX_CAP; n--; tries = 0; nextTry = 0; }
  void push(const Packet& p) {
    for (int i = 0; i < n; i++) {  // drop duplicates (ground retries of the same seq)
      const Packet& e = q[(head + i) % OUTBOX_CAP];
      if (e.type == p.type && e.seq == p.seq && e.boot == p.boot) return;
    }
    if (n == OUTBOX_CAP) { pop(); Serial.println("# outbox full, dropped oldest"); }
    int i = (head + n) % OUTBOX_CAP;
    q[i] = p; at[i] = millis(); n++;
  }
  void expire() {
    while (n && millis() - at[head] > OUTBOX_TTL_MS) { pop(); Serial.println("# outbox TTL drop"); }
  }
};

// ---------------------------------------------------------------- per-send tracker + CSV
struct Tracker {
  LinkStats st;
  bool inflight = false, resolved = false, lastOk = false;
  uint32_t seq = 0, t0 = 0;
  uint8_t attempt = 0;
  float x[NF];
  float pModel = -1;

  void begin(uint32_t s, uint8_t att) {
    if (inflight) resolve(false, 0, false);
    seq = s; attempt = att; t0 = millis(); inflight = true;
    if (att > 1) st.retriesTotal++;
    st.snapshot(gTxDbm, x);          // features = state BEFORE this send (no leakage)
    pModel = model_predict(x);
  }
  void onMac(bool ok) {
    st.addMac(ok);
    if (!ok) resolve(false, 0, false);  // nobody heard it, no point waiting for ACK
  }
  void onAck(uint32_t s, int gap) {
    if (!inflight || s != seq) return;   // late ACK (e.g. delivered from a store-and-forward queue)
    st.addGap(gap);
    resolve(true, millis() - t0, true);
  }
  void tick() { if (inflight && millis() - t0 > ACK_TIMEOUT_MS) resolve(false, 0, true); }

  void resolve(bool ok, float rtt, bool macOk) {
    if (!inflight) return;
    inflight = false; resolved = true; lastOk = ok;
    st.addOutcome(ok);
    if (ok) st.addRtt(rtt);
    Serial.printf("CSV,%lu,%s,%s,%s,%lu,%u", millis(), ROLE_NAME[ROLE], gSession, gCondition,
                  (unsigned long)seq, attempt);
    for (int i = 0; i < NF; i++) Serial.printf(",%.2f", x[i]);
    Serial.printf(",%.3f,%d,%.1f,%d,%lu,%lu,%lu\n", pModel, ok ? 1 : 0, ok ? rtt : -1.0f,
                  macOk ? 1 : 0, (unsigned long)st.sendFailTotal, (unsigned long)st.retriesTotal,
                  (unsigned long)st.gapTotal);
  }
};

static void printHeader() {
  Serial.print("HDR,ms,node,session,condition,seq,attempt");
  for (int i = 0; i < NF; i++) Serial.printf(",%s", FEATURE_NAMES[i]);
  Serial.println(",p_model,delivered,rtt,mac_ok,send_fail_total,retries_total,gap_total");
}

// ---------------------------------------------------------------- node state
// Ground gives up after 1 MAC failure (its own retry loop handles it); relays store-and-forward.
static Outbox toGround(MAC_GROUND, 0), toSat1(MAC_SAT1, (ROLE == ROLE_GROUND) ? 1 : 0), toSat2(MAC_SAT2, 0);
static Outbox* outboxes[3] = {nullptr, nullptr, nullptr};
static Outbox* txOwner = nullptr;
static uint32_t txStart = 0;
static Tracker trk;                 // GROUND: end-to-end link. SAT1: hop to SAT-2.
static Outbox* trackedOutbox = nullptr;

// ground
static uint16_t gBoot;
static uint32_t gSeq = 0, gNextSend = 0;
static uint8_t gAttempt = 0;
static bool gRunning = true;
// sat2
static uint16_t s2Boot = 0;
static uint32_t s2LastSeq = 0;

static void addPeer(const uint8_t* mac) {
  esp_now_peer_info_t p = {};
  memcpy(p.peer_addr, mac, 6);
  p.channel = WIFI_CHANNEL;
  p.ifidx = WIFI_IF_STA;
  p.encrypt = false;
  if (esp_now_add_peer(&p) != ESP_OK) Serial.println("# add_peer failed");
}

static void setTxPower(float dbm) {
  gTxDbm = constrain(dbm, 2, 20);
  esp_wifi_set_max_tx_power((int8_t)(gTxDbm * 4));  // units of 0.25 dBm
  Serial.printf("# tx power %.1f dBm\n", gTxDbm);
}

// One frame on air at a time; outboxes take turns.
static void serviceTx() {
  uint32_t now = millis();
  if (txOwner) {
    if (!txDone && now - txStart < 100) return;
    bool ok = txDone && txOk;
    Outbox& ob = *txOwner;
    txOwner = nullptr;
    if (&ob == trackedOutbox && ob.front().type == PKT_DATA) trk.onMac(ok);
    if (ok) ob.pop();
    else {
      ob.tries++;
      if (ob.maxTries && ob.tries >= ob.maxTries) ob.pop();
      else ob.nextTry = now + OUTBOX_BACKOFF_MS;   // peer offline? keep it, try later
    }
  }
  for (Outbox* ob : outboxes) {
    if (!ob) continue;
    ob->expire();
    if (!ob->n || now < ob->nextTry) continue;
    Packet& p = ob->front();
    if (ob == trackedOutbox && p.type == PKT_DATA)
      trk.begin(p.seq, ROLE == ROLE_GROUND ? gAttempt : ob->tries + 1);
    txDone = false; txOwner = ob; txStart = now;
    if (esp_now_send(ob->mac, (const uint8_t*)&p, sizeof(Packet)) != ESP_OK) { txDone = true; txOk = false; }
    return;
  }
}

static void handlePacket(RxItem& it) {
  Packet& p = it.pkt;
  bool fromSat2 = !memcmp(it.from, MAC_SAT2, 6);
  bool fromSat1 = !memcmp(it.from, MAC_SAT1, 6);

  if (ROLE == ROLE_GROUND) {
    if (fromSat1) trk.st.addRssi(it.rssi);
    if (p.type == PKT_ACK && p.boot == gBoot) trk.onAck(p.seq, p.gap);
  }
  else if (ROLE == ROLE_SAT1) {
    if (fromSat2) trk.st.addRssi(it.rssi);
    p.hops++;
    if (p.type == PKT_DATA && p.dst == ROLE_SAT2) toSat2.push(p);
    if (p.type == PKT_ACK && p.dst == ROLE_GROUND) { trk.onAck(p.seq, p.gap); toGround.push(p); }
  }
  else if (ROLE == ROLE_SAT2 && p.type == PKT_DATA) {
    int gap = 0;
    if (p.boot != s2Boot) { s2Boot = p.boot; s2LastSeq = p.seq - 1; }  // ground rebooted
    if (p.seq > s2LastSeq) { gap = p.seq - s2LastSeq - 1; s2LastSeq = p.seq; }
    Serial.printf("# rx seq=%lu rssi=%d gap=%d hops=%u '%s'\n", (unsigned long)p.seq, it.rssi, gap, p.hops, p.payload);
    Packet a = {};
    a.type = PKT_ACK; a.src = ROLE_SAT2; a.dst = ROLE_GROUND;
    a.boot = p.boot; a.seq = p.seq; a.gap = gap; a.rssi_dst = it.rssi;
    toSat1.push(a);
  }
}

static void groundTick() {
  trk.tick();
  if (trk.resolved) {                       // decide what to do after each send attempt
    trk.resolved = false;
    if (trk.lastOk || gAttempt > MAX_RETRIES) { gAttempt = 0; gNextSend = millis() + SEND_INTERVAL_MS; }
    else gNextSend = millis() + RETRY_DELAY_MS;
  }
  if (!gRunning || trk.inflight || toSat1.n || millis() < gNextSend) return;
  if (gAttempt == 0) gSeq++;
  gAttempt++;
  Packet p = {};
  p.type = PKT_DATA; p.src = ROLE_GROUND; p.dst = ROLE_SAT2;
  p.boot = gBoot; p.seq = gSeq;
  snprintf(p.payload, sizeof(p.payload), "hello sat %lu", (unsigned long)gSeq);
  toSat1.push(p);
  gNextSend = UINT32_MAX;  // wait for resolve
}

static void handleSerial() {
  static char buf[64];
  static uint8_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { if (n < sizeof(buf) - 1) buf[n++] = c; continue; }
    buf[n] = 0; n = 0;
    const char* arg = buf[1] == ' ' ? buf + 2 : "";
    switch (buf[0]) {
      case 'c': strlcpy(gCondition, arg, sizeof(gCondition)); Serial.printf("# condition=%s\n", gCondition); break;
      case 's': strlcpy(gSession, arg, sizeof(gSession)); Serial.printf("# session=%s\n", gSession); break;
      case 'p': setTxPower(atof(arg)); break;
      case 'h': printHeader(); break;
      case 'm': Serial.printf("# %s MAC %s\n", ROLE_NAME[ROLE], WiFi.macAddress().c_str()); break;
      case 'x': gRunning = !gRunning; Serial.printf("# running=%d\n", gRunning); break;
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  rxQ = xQueueCreate(16, sizeof(RxItem));

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  esp_wifi_set_promiscuous(false);
#else
  esp_wifi_set_promiscuous_rx_cb(sniff);
#endif
  Serial.printf("# %s MAC %s\n", ROLE_NAME[ROLE], WiFi.macAddress().c_str());

  if (esp_now_init() != ESP_OK) { Serial.println("# esp_now_init failed"); while (true) delay(1000); }
  esp_now_register_recv_cb(onRecv);
  esp_now_register_send_cb(onSent);

  if (ROLE == ROLE_GROUND) {
    addPeer(MAC_SAT1);
    outboxes[0] = &toSat1; trackedOutbox = &toSat1;
    gBoot = esp_random();
  } else if (ROLE == ROLE_SAT1) {
    addPeer(MAC_GROUND); addPeer(MAC_SAT2);
    outboxes[0] = &toGround; outboxes[1] = &toSat2; trackedOutbox = &toSat2;
  } else {
    addPeer(MAC_SAT1);
    outboxes[0] = &toSat1;
  }
  setTxPower(20);
  printHeader();
}

void loop() {
  handleSerial();
  RxItem it;
  while (xQueueReceive(rxQ, &it, 0) == pdTRUE) handlePacket(it);
  if (ROLE == ROLE_GROUND) groundTick();
  if (ROLE == ROLE_SAT1) { trk.tick(); trk.resolved = false; }
  serviceTx();

  static uint32_t lastStat = 0;   // human-readable heartbeat
  if (millis() - lastStat > 5000) {
    lastStat = millis();
    if (ROLE != ROLE_SAT2)
      Serial.printf("# %s rssi=%.0f trend=%.1f rtt=%.0f jitter=%.1f succ10=%.0f%% fails=%lu queue=%u/%u\n",
                    ROLE_NAME[ROLE], trk.st.rssi, trk.st.rssiTrend(), trk.st.lastRtt, trk.st.jitter,
                    trk.st.succ10() * 100, (unsigned long)trk.st.sendFailTotal, toGround.n, toSat2.n);
  }
}
