#pragma once
// Placeholder. Overwritten by: python3 tools/train.py
#include <math.h>
#include "link_stats.h"

#define MODEL_TRAINED 0
static const float MODEL_W[NF] = {0};
static const float MODEL_B = 0;

// Probability that the next packet gets through. -1 when no model is trained.
inline float model_predict(const float* x) {
  if (!MODEL_TRAINED) return -1;
  float z = MODEL_B;
  for (int i = 0; i < NF; i++) z += MODEL_W[i] * x[i];
  return 1.0f / (1.0f + expf(-z));
}
