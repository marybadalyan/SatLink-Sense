#!/usr/bin/env python3
"""Model 1: will the next packet get through?

Trains logistic regression on data/*.csv, compares it to simple rules on held-out data,
and writes include/model.h so the satellite can run it.

    python3 tools/train.py                 # all CSVs in data/
    python3 tools/train.py --node SAT1     # only rows logged by SAT1 (recommended if deploying on SAT1)

Needs only numpy.
"""
import argparse
import csv
import glob
import pathlib

import numpy as np

# Must match FEATURE_NAMES in include/link_stats.h
FEATURES = ["rssi", "rssi_trend", "rtt_last", "jitter", "gap",
            "consec_fail", "succ10", "macfail10", "tx_dbm"]

ap = argparse.ArgumentParser()
ap.add_argument("--data", default="data/*.csv")
ap.add_argument("--node", default=None, help="GROUND or SAT1")
ap.add_argument("--out", default="include/model.h")
args = ap.parse_args()

# ---------------------------------------------------------------- load
rows = []
for fn in sorted(glob.glob(args.data)):
    with open(fn) as f:
        rows += [r for r in csv.DictReader(f) if not args.node or r["node"] == args.node]
if not rows:
    raise SystemExit("no data, run tools/logger.py first")

# Split chronologically INSIDE each session: first 70% train, last 30% test.
# (Random splitting leaks: neighbouring packets are nearly identical.)
train, test = [], []
sessions = {}
for r in rows:
    sessions.setdefault(r["session"], []).append(r)
for sess in sessions.values():
    cut = int(len(sess) * 0.7)
    train += sess[:cut]
    test += sess[cut:]


def xy(rs):
    X = np.array([[float(r[k]) for k in FEATURES] for r in rs])
    y = np.array([int(r["delivered"]) for r in rs])
    return X, y


Xtr, ytr = xy(train)
Xte, yte = xy(test)
print(f"{len(sessions)} sessions | train {len(ytr)} | test {len(yte)} | "
      f"delivery rate {ytr.mean():.2f} / {yte.mean():.2f}")


# ---------------------------------------------------------------- metrics
def report(name, pred, y):
    pred = pred.astype(int)
    acc = (pred == y).mean()
    tpr = (pred[y == 1] == 1).mean() if (y == 1).any() else float("nan")
    tnr = (pred[y == 0] == 0).mean() if (y == 0).any() else float("nan")
    bal = np.nanmean([tpr, tnr])
    print(f"  {name:<28} acc {acc:.3f}  balanced {bal:.3f}  "
          f"caught-failures {tnr:.3f}")
    return bal


# ---------------------------------------------------------------- baselines
print("\nbaselines (test set):")
report("always 'delivered'", np.ones_like(yte), yte)
report("last packet ok (consec_fail==0)", Xte[:, FEATURES.index("consec_fail")] == 0, yte)
report("succ10 >= 0.5", Xte[:, FEATURES.index("succ10")] >= 0.5, yte)

# best RSSI threshold chosen on TRAIN, evaluated on test
rssi_i = FEATURES.index("rssi")
best_t, best_b = -100, -1
for t in range(-100, -30):
    p = Xtr[:, rssi_i] >= t
    tpr = p[ytr == 1].mean() if (ytr == 1).any() else 0
    tnr = (~p[ytr == 0]).mean() if (ytr == 0).any() else 0
    if (tpr + tnr) / 2 > best_b:
        best_b, best_t = (tpr + tnr) / 2, t
rule_bal = report(f"rssi >= {best_t}", Xte[:, rssi_i] >= best_t, yte)

# ================================================================ THE MODEL
class DeliveryModel:
    """Model 1: logistic regression, P(delivered | link state before the send).

        p = sigmoid(w · standardize(x) + b)

    Chosen because it is tiny on the MCU (9 multiply-adds + one expf), its weights
    are readable (which link metric matters most), and it trains in pure numpy.
    """

    def __init__(self, lr=0.1, epochs=3000, l2=1e-3):
        self.lr, self.epochs, self.l2 = lr, epochs, l2

    def fit(self, X, y):
        # standardize so gradient descent behaves (folded back out in export())
        self.mu, self.sd = X.mean(0), X.std(0)
        self.sd[self.sd == 0] = 1
        Z = (X - self.mu) / self.sd
        # class weights: failures are rare, make them count as much as successes
        w_pos = len(y) / (2 * max(y.sum(), 1))
        w_neg = len(y) / (2 * max((1 - y).sum(), 1))
        sw = np.where(y == 1, w_pos, w_neg)
        self.w, self.b = np.zeros(X.shape[1]), 0.0
        for _ in range(self.epochs):              # gradient descent on weighted log-loss + L2
            p = self._sigmoid(Z @ self.w + self.b)
            g = sw * (p - y)
            self.w -= self.lr * (Z.T @ g / len(y) + self.l2 * self.w)
            self.b -= self.lr * g.mean()
        return self

    def predict_proba(self, X):
        return self._sigmoid(((X - self.mu) / self.sd) @ self.w + self.b)

    def predict(self, X, threshold=0.5):
        return self.predict_proba(X) >= threshold

    def export(self):
        """Weights/bias for RAW (unscaled) features, as used on the ESP32."""
        w_raw = self.w / self.sd
        b_raw = self.b - (self.w * self.mu / self.sd).sum()
        return w_raw, b_raw

    @staticmethod
    def _sigmoid(z):
        return 1 / (1 + np.exp(-z))


model = DeliveryModel().fit(Xtr, ytr)

print("\nmodel (test set):")
model_bal = report("logistic regression", model.predict(Xte), yte)
print(f"\n{'BEATS' if model_bal > rule_bal else 'does NOT beat'} the RSSI rule "
      f"({model_bal:.3f} vs {rule_bal:.3f} balanced accuracy)")

print("\nfeature weights (standardized, + means 'more likely delivered'):")
for k, v in sorted(zip(FEATURES, model.w), key=lambda kv: -abs(kv[1])):
    print(f"  {k:<12} {v:+.3f}")

# ---------------------------------------------------------------- export for the MCU
w_raw, b_raw = model.export()
pathlib.Path(args.out).write_text(f"""#pragma once
// Generated by tools/train.py, do not edit by hand.
// Trained on {len(ytr)} sends, test balanced accuracy {model_bal:.3f} (RSSI rule {rule_bal:.3f}).
#include <math.h>
#include "link_stats.h"

#define MODEL_TRAINED 1
static const float MODEL_W[NF] = {{{", ".join(f"{v:.6g}f" for v in w_raw)}}};
static const float MODEL_B = {b_raw:.6g}f;

// Probability that the next packet gets through.
inline float model_predict(const float* x) {{
  float z = MODEL_B;
  for (int i = 0; i < NF; i++) z += MODEL_W[i] * x[i];
  return 1.0f / (1.0f + expf(-z));
}}
""")
print(f"\nwrote {args.out}: reflash SAT1 (pio run -e sat1 -t upload) to run it on the satellite")
