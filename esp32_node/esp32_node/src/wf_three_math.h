#pragma once
// WasteFlow: pure math for three sequential ultrasonic sensors.
// Heuristic, not ground-truth bin volume. Invalid distance is -1 cm.
#include <math.h>
#include <stdint.h>

struct WfSpatialAggregate {
  float distanceCm;
  float fillPercent;
  float spreadPercent;
  uint8_t validCount;
  uint8_t highCount;
  bool reviewRequired;
  bool unevenFull;
};

inline float wfFill(float distanceCm) {
  float percent = (100.0f - distanceCm) * 100.0f / 80.0f;
  if (percent < 0.0f) percent = 0.0f;
  if (percent > 100.0f) percent = 100.0f;
  return roundf(percent * 10.0f) / 10.0f;
}

inline WfSpatialAggregate wfAggregate(const float distances[3]) {
  WfSpatialAggregate a = {-1.0f,-1.0f,-1.0f,0,0,false,false};
  float v[3] = {};
  float minFill = 101.0f, maxFill = -1.0f;
  for (int i = 0; i < 3; ++i) {
    float d = distances[i];
    if (!isfinite(d) || d < 2.0f || d > 400.0f) continue;
    v[a.validCount++] = d;
    const float f = wfFill(d);
    if (f >= 80.0f) ++a.highCount;
    if (f < minFill) minFill = f;
    if (f > maxFill) maxFill = f;
  }
  if (a.validCount < 2) return a;
  for (int i=0; i<a.validCount; ++i)
    for (int j=i+1; j<a.validCount; ++j)
      if (v[j] < v[i]) { float t = v[i]; v[i] = v[j]; v[j] = t; }
  a.distanceCm = a.validCount == 3 ? v[1] : (v[0] + v[1]) * 0.5f;
  a.distanceCm = roundf(a.distanceCm * 10.0f) / 10.0f;
  a.fillPercent = wfFill(a.distanceCm);
  a.spreadPercent = roundf((maxFill - minFill) * 10.0f) / 10.0f;
  a.unevenFull = a.highCount >= 2 && a.spreadPercent >= 40.0f;
  a.reviewRequired = a.highCount == 1 ||
    (a.highCount == 0 && a.spreadPercent >= 45.0f && maxFill >= 60.0f);
  return a;
}
