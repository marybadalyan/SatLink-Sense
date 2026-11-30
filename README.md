# SatLink-Sense

A simulated satellite network on ESP32s. Three boards talk over ESP-NOW: a **ground station**, a relay satellite **SAT-1**, and an end satellite **SAT-2**. Every send is measured (RSSI, RTT, jitter, gaps, retries, failures), logged as one CSV row, and used to train a small model that predicts **whether the next packet will get through**. The trained model then runs on SAT-1.

```
 ┌──────────┐   DATA    ┌──────────┐   DATA    ┌──────────┐
 │  GROUND  │ ────────▶ │  SAT-1   │ ────────▶ │  SAT-2   │
 │ (sender) │ ◀──────── │ (relay + │ ◀──────── │ (target) │
 └──────────┘    ACK    │  model)  │    ACK    └──────────┘

 tools/logger.py ──▶ data/*.csv ──▶ tools/train.py ──▶ include/model.h ──▶ reflash SAT-1
```

> **Status:** minimal base implementation for demos and as a starting point. One firmware file and two Python scripts. See [Limitations](#limitations--next-steps).

---

## Checklist → code

| # | Requirement | Where |
|---|---|---|
| 1 | Ground station sends messages over ESP-NOW | `groundTick()` in [src/main.cpp](src/main.cpp) |
| 1 | SAT-1 forwards to SAT-2 | `handlePacket()`, SAT-1 branch |
| 1 | ACKs come back | SAT-2 builds an ACK → SAT-1 relays it → ground `Tracker::onAck()` |
| 1 | Store-and-forward when a node is offline | `struct Outbox` (queue + backoff + TTL) |
| 2 | RSSI and its trend | `LinkStats::addRssi()`, `rssiTrend()` in [include/link_stats.h](include/link_stats.h) |
| 2 | Round-trip time and jitter | `LinkStats::addRtt()` |
| 2 | Sequence gaps, retries, failed sends | SAT-2 computes `gap`; `retriesTotal`, `sendFailTotal` |
| 2 | Success rate over last 10 messages | `LinkStats::succ10()` |
| 3 | One CSV line per send | `Tracker::resolve()` prints `CSV,...`; [tools/logger.py](tools/logger.py) saves it |
| 3 | Tag each session with its condition | `logger.py --condition ...` |
| 3 | Force failures (low TX power, distance) | `p <dBm>` command / `--tx-dbm`; move the boards apart |
| 4 | Train on PC, beat a simple rule | [tools/train.py](tools/train.py) |
| 4 | Run it on the satellite | Generated [include/model.h](include/model.h), called in `Tracker::begin()` on SAT-1 |

## Repository layout

```
platformio.ini          one firmware, three build envs: ground / sat1 / sat2
include/config.h        MAC addresses, Wi-Fi channel, timeouts, queue sizes
include/protocol.h      the on-air Packet struct
include/link_stats.h    rolling link metrics + feature vector (order shared with train.py)
include/model.h         model weights (placeholder until train.py overwrites it)
src/main.cpp            radio, routing, store-and-forward, tracking, CSV output, serial commands
tools/logger.py         serial port → data/<session>_<condition>.csv
tools/train.py          baselines + logistic regression → include/model.h
```

---

## Setup

**You need:** 3 × ESP32 dev boards (`esp32dev`; change `board` in `platformio.ini` for S3/C3), USB cables, [PlatformIO](https://platformio.org/), and Python 3 with `pip install pyserial numpy`.

Works on Arduino-ESP32 **core 2.x** (default `platform = espressif32`) and **core 3.x**:

| | Core 2.x | Core 3.x |
|---|---|---|
| RSSI | Promiscuous sniffer reads RSSI of frames from the 3 known MACs | `esp_now_recv_info_t->rx_ctrl->rssi` |
| Send callback | `(const uint8_t* mac, status)` | `(const wifi_tx_info_t*, status)` on IDF ≥ 5.5 |

The send callback is a template (`onSent<T>`), so the compiler matches whichever signature the SDK wants.

### 1. Get the MAC addresses

Each board prints its MAC on boot (`# GROUND MAC 24:6F:28:AB:CD:01`). Flash any role, open `pio device monitor`, note it, and label the board. Typing `m` prints it again.

### 2. Configure [include/config.h](include/config.h)

```c
static const uint8_t MAC_GROUND[6] = {0x24, 0x6F, 0x28, 0xAB, 0xCD, 0x01};
static const uint8_t MAC_SAT1[6]   = {...};
static const uint8_t MAC_SAT2[6]   = {...};
#define WIFI_CHANNEL 1   // must match on all three
```

| Setting | Default | Meaning |
|---|---|---|
| `SEND_INTERVAL_MS` | 250 | Pause after a message finishes before the next one |
| `ACK_TIMEOUT_MS` | 400 | Wait for an ACK before counting a failure |
| `MAX_RETRIES` | 3 | Ground re-sends per message (up to 4 attempts) |
| `RETRY_DELAY_MS` | 50 | Pause before a retry |
| `OUTBOX_CAP` | 32 | Store-and-forward queue length per neighbour |
| `OUTBOX_BACKOFF_MS` | 500 | Relay waits this long before retrying an unreachable neighbour |
| `OUTBOX_TTL_MS` | 60000 | Stored packets older than this are dropped |

### 3. Flash the roles

```bash
pio device list
pio run -e ground -t upload --upload-port <ground-port>
pio run -e sat1   -t upload --upload-port <sat1-port>
pio run -e sat2   -t upload --upload-port <sat2-port>
```

*Arduino IDE:* copy `src/main.cpp` into a sketch folder as `.ino`, put the `include/*.h` files next to it, and set `#define ROLE` in `config.h` before uploading to each board.

### 4. Check it works

SAT-2 prints one line per received message:

```
# rx seq=42 rssi=-51 gap=0 hops=1 'hello sat 42'
```

GROUND and SAT-1 print `CSV,...` rows plus a heartbeat every 5 s:

```
# SAT1 rssi=-62 trend=-2.4 rtt=4 jitter=0.8 succ10=70% fails=12 queue=0/3
```

(`queue=a/b` is the store-and-forward backlog toward ground / toward SAT-2.)

### Serial commands (any node)

| Command | Example | Effect |
|---|---|---|
| `c <name>` | `c wall` | Condition tag written into every CSV row |
| `s <id>` | `s 20261130-1400` | Session ID written into every CSV row |
| `p <dBm>` | `p 2` | TX power, 2–20 dBm. Low values force failures |
| `h` | | Print the CSV header (`HDR,...`) |
| `m` | | Print this board's MAC |
| `x` | | Ground only: pause or resume sending |

Output prefixes: `HDR,` = header, `CSV,` = one send record, `#` = human-readable status.

---

## How it works

### Roles

All boards run the same firmware. The `ROLE` build flag selects behaviour.

| Role | Sends | Tracks which link | Logs CSV | Runs model |
|---|---|---|---|---|
| GROUND | DATA → SAT-1 | End-to-end (ground → SAT-2 → ground) | ✔ | ✔ |
| SAT1 | DATA → SAT-2, ACK → ground | Its hop to SAT-2 | ✔ | ✔ **(the on-satellite model)** |
| SAT2 | ACK → SAT-1 | none (computes sequence gaps) | | |

Ground and SAT-2 are not ESP-NOW peers, so everything must go through the relay.

### Firmware structure

```
   ESP-NOW callbacks (Wi-Fi task)               loop()
 ┌──────────────────────────────┐   ┌──────────────────────────────────────────┐
 │ onRecv  → copy into rxQ ─────┼──▶│ handlePacket(): route / ACK / track      │
 │ onSent  → txDone, txOk ──────┼──▶│ serviceTx(): one frame on air at a time  │
 └──────────────────────────────┘   │   └ Outbox per neighbour (store & fwd)   │
                                    │ Tracker = LinkStats + the in-flight send │
                                    │   └ prints one CSV row per attempt       │
                                    │ groundTick() (ground ARQ), handleSerial()│
                                    └──────────────────────────────────────────┘
```

Callbacks only copy data or set flags. All logic runs in `loop()`, which avoids races and watchdog resets.

### Packet ([include/protocol.h](include/protocol.h), 37 bytes, packed)

| Field | Type | Meaning |
|---|---|---|
| `type` | u8 | 1 = DATA, 2 = ACK |
| `src`, `dst` | u8 | Origin / final destination role (0 ground, 1 SAT-1, 2 SAT-2) |
| `hops` | u8 | Incremented by each relay |
| `boot` | u16 | Random per ground boot, so SAT-2 resets gap tracking when the ground restarts |
| `seq` | u32 | Message number. Retries reuse it |
| `gap` | i16 | ACK only: messages SAT-2 missed just before this one |
| `rssi_dst` | i8 | ACK only: RSSI SAT-2 measured |
| `payload` | char[24] | e.g. `hello sat 42` |

Packets of any other length are dropped. If you change the struct, reflash all three boards.

### Message flow

```
GROUND                    SAT-1                     SAT-2
  │ DATA seq=7 ──────────▶ │ DATA seq=7 ───────────▶ │ gap = 7 − 6 − 1 = 0
  │                        │ ◀──── ACK seq=7 gap=0   │
  │ ◀────────── ACK seq=7  │ (SAT-1 logs hop row)    │
  │ (ground logs e2e row)
```

**Ground ARQ (stop-and-wait).** One message in flight. On ACK, wait `SEND_INTERVAL_MS` and send the next `seq`. On timeout or MAC failure, retry the same `seq` after `RETRY_DELAY_MS`. After `MAX_RETRIES` retries, give up and move on; SAT-2 will report the missing seq as a gap.

**Store-and-forward.** ESP-NOW unicast gets a link-layer ack from the neighbour's radio. If the neighbour is off or out of range, the send callback reports failure. Relays (SAT-1, SAT-2) then **keep the packet** in that neighbour's `Outbox` and retry every `OUTBOX_BACKOFF_MS` until it goes through or ages out (`OUTBOX_TTL_MS`). Duplicates (ground retries of the same seq) aren't queued twice. SAT-1 has separate queues per direction, so ACKs keep flowing to the ground while SAT-2 is down. The ground doesn't store anything; its outbox gives up after one MAC failure and its own retry loop takes over.

```
SAT-2 off:   GROUND ─DATA 8─▶ SAT-1 ─X  (keeps 8, retries every 500 ms)
             ground retries, gives up, sends 9, 10 …  SAT-1 queue: [8, 9, 10 …]
SAT-2 back:  SAT-1 drains its queue ─▶ SAT-2 gets 8, 9, 10 … and ACKs them (late ACKs, ground ignores)
```

**Two kinds of acknowledgement:** the *MAC ack* covers one hop and is done by radio hardware (`mac_ok` column). The *application ACK* comes from SAT-2 and covers the whole path (`delivered` column).

---

## Link-health metrics ([include/link_stats.h](include/link_stats.h))

Each tracking node measures **its** link. GROUND measures end-to-end and reads RSSI from SAT-1's frames. SAT-1 measures its hop and reads RSSI from SAT-2's frames.

| Metric | Definition |
|---|---|
| `rssi` | dBm of the last frame received from the next hop (−100 before anything is heard). ESP-NOW only gives RSSI on receive, so the reverse direction stands in for the forward one |
| `rssi_trend` | `ema_fast − ema_slow` with α = 0.5 and 0.1. Negative means the signal is getting weaker |
| `rtt` / `rtt_last` | ms from `esp_now_send` to the matching ACK. `-1` for failed sends |
| `jitter` | RFC 3550 style: `jitter += (|rtt − prev_rtt| − jitter) / 16` |
| `gap` | Missing messages before the last ACKed one, as reported by SAT-2 |
| `attempt` | 1 = first try, 2+ = retry of the same message |
| `consec_fail` | Failures in a row since the last success |
| `succ10` | Fraction delivered over the last 10 sends (10-bit shift register + popcount) |
| `macfail10` | Fraction of MAC-layer send failures over the last 10 transmissions |
| `*_total` | Running counters: send failures, retries, gaps |

---

## Data collection

### One row per send attempt

A message that needed 3 tries produces 3 rows (`delivered = 0, 0, 1`). Features are snapshotted **before** the send, so they can't leak the outcome.

| Column | Kind | Description |
|---|---|---|
| `ms` | meta | Board uptime when the row was resolved |
| `node` | meta | `GROUND` or `SAT1` |
| `session`, `condition` | meta | Set by the logger |
| `seq`, `attempt` | meta | Message number, attempt number |
| `rssi … tx_dbm` | **features** | The 9 model inputs (see metrics table) + current TX power |
| `p_model` | prediction | Model's P(delivered) for this send; `-1` until a model is trained |
| `delivered` | **label** | 1 if the ACK arrived within `ACK_TIMEOUT_MS` |
| `rtt` | outcome | ms, or `-1` |
| `mac_ok` | outcome | 0 if the neighbour's radio never acknowledged the frame |
| `send_fail_total`, `retries_total`, `gap_total` | counters | Running totals |

### Logging a session

```bash
python3 tools/logger.py --port <port> --condition wall --minutes 5
python3 tools/logger.py --port <port> --condition far --tx-dbm 2 --minutes 5
```

The logger resets the board, sends the session ID, condition, optional TX power and `h`, then writes `data/<YYYYMMDD-HHMMSS>_<condition>.csv` and shows the delivery rate live. Plug it into **SAT1** to collect data for the on-satellite model, or into **GROUND** for end-to-end data.

### Conditions

| Tag | How to create it | What it should show |
|---|---|---|
| `clear` | Boards ~2–5 m apart, line of sight | Baseline: high RSSI, ~100% delivery |
| `wall` | A wall or closed door between SAT-1 and SAT-2 | RSSI drops 5–15 dB, occasional loss |
| `body` | Stand between the boards or hold one against you | Fluctuating RSSI, bursts of loss |
| `water` | Container of water between or around a board | Strong attenuation at 2.4 GHz |
| `interference` | Microwave running, or heavy Wi-Fi traffic on the same channel | Rising jitter, MAC failures with OK RSSI |
| `far` | Move SAT-2 away until delivery drops | Low RSSI, negative trend while walking |
| `node_off` | Unplug SAT-2 mid-session, plug back in | MAC failures, store-and-forward queue fills then drains |
| `low_power` | `--tx-dbm 2` | Forced failures at short range |

**Suggested plan:** 5 min per condition, at least two sessions per condition on different occasions, and some mixed sessions (walk away and back, block then unblock). Transitions are where prediction is interesting: a link that's always good or always dead is trivial to predict.

---

## Model 1: will the packet get through?

**Task:** binary classification. Given the link state just before a send, predict `delivered`.

**Inputs (9):** `rssi, rssi_trend, rtt_last, jitter, gap, consec_fail, succ10, macfail10, tx_dbm`. The order is defined in `FEATURE_NAMES` (C) and `FEATURES` (Python) and must stay in sync.

```bash
python3 tools/train.py --node SAT1     # train on SAT-1 rows (what the satellite sees)
python3 tools/train.py                 # or on everything in data/
```

What `train.py` does:

1. **Split per session, chronologically:** first 70% of each session is train, last 30% is test. A random split would leak: neighbouring packets are nearly identical.
2. **Baselines** on the test set:
   - always predict "delivered"
   - "last packet was OK" (`consec_fail == 0`)
   - `succ10 >= 0.5`
   - best RSSI threshold (chosen on train)
3. **Logistic regression** with standardized features, class weighting (failures are rare), L2 regularization, plain gradient descent in numpy.
4. **Report** accuracy, **balanced accuracy** (the headline metric, because "always delivered" gets high raw accuracy) and **caught-failures** (true negative rate), then say whether the model beats the RSSI rule.
5. **Export:** folds the scaler into the weights and writes `include/model.h`.

**On the satellite:** reflash SAT-1 (`pio run -e sat1 -t upload`). Before each forward to SAT-2, `Tracker::begin()` calls `model_predict(features)`, which is 9 multiply-adds and an `expf`, a few microseconds. The probability is logged in the `p_model` column, so you can measure on-device accuracy straight from the next session's CSV.

**Ideas for using the prediction:** hold packets in the queue when `p < 0.3` instead of wasting airtime, raise TX power when it drops, or warn the ground before the link dies.

---

## Demo script (~5 minutes)

1. **Network up:** three boards on the table, monitors on SAT-2 (`# rx` lines) and SAT-1 (heartbeat). Point out `hops=1` and `gap=0`.
2. **Metrics live:** cover SAT-2 with your hand or walk it away. SAT-1's heartbeat shows RSSI falling, negative trend, `succ10` dropping.
3. **Store-and-forward:** unplug SAT-2. The SAT-1 queue count climbs (`queue=0/N`). Plug it back in: the queue drains and SAT-2 prints the backlog in order.
4. **Forced failure:** type `p 2` on SAT-1, show losses, then `p 20` to recover.
5. **Data:** open a CSV from `data/` and show one row per send with its condition tag.
6. **Model:** run `python3 tools/train.py --node SAT1` and show the baseline vs model table and the feature weights. Show the generated `include/model.h`, then point at the `p_model` column changing live on the reflashed SAT-1.

---

## Limitations / next steps

- **Single message in flight** at the ground (stop-and-wait). A sliding window would give more throughput and more realistic queueing.
- **Static routing and hard-coded MACs.** No discovery, no route changes.
- **RSSI only from received frames.** It goes stale when nothing arrives, which is exactly when the link is dead. Adding an "RSSI age" feature would help.
- **Late ACKs are ignored** for tracking. A store-and-forward delivery shows as failed attempts at the ground even though the data eventually arrived.
- **Superseded attempts:** if SAT-1 starts a new tracked send before the previous one resolved, the old one is logged as failed with `mac_ok=0`.
- **`model.h` is shared** by GROUND and SAT1. Train with `--node SAT1` when deploying on SAT-1, because end-to-end RTTs are larger than hop RTTs.
- **The model only predicts.** It doesn't yet change what the satellite does.
- **No encryption or authentication** on ESP-NOW.
- **Timing has 1 ms resolution** (`millis()`). Use `micros()` for finer RTT and jitter.
- Next models (per the project description): link-problem detection / classifying *why* the link is bad (wall vs body vs interference) from the same CSVs, using `condition` as the label.
