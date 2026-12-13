//Dieser Code übersetzt die Tonspur in einen Satz von Merkmalen, die das ML-Modell verwenden kann
#include "rain_engine.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "rain_model.h"

#if RF_N_AUDIO != 2 * RF_NBANDS + 9 && RF_N_AUDIO != 2 * RF_NBANDS + 8
#error "Unexpected number of audio features"
#endif
#define FULL_FEATURES (2 * RF_NBANDS + 9)

static const double EPS = 1e-12;
static const float PCT_10 = 0.10f;
static const float PCT_50 = 0.50f;
static const float PCT_90 = 0.90f;

static float hannWindow[RF_FRAME];
static double hannPower;
static float fftRe[RF_FRAME];
static float fftIm[RF_FRAME];
static float twiddleCos[RF_FRAME / 2];
static float twiddleSin[RF_FRAME / 2];
static uint16_t bitReverse[RF_FRAME];
static bool tablesReady = false;

static float bandDb[RF_WINDOW_FRAMES][RF_NBANDS];
static double bandPowerSum[RF_WINDOW_FRAMES];
static float levelDb[RF_WINDOW_FRAMES];
static float highDb[RF_WINDOW_FRAMES];
static int frameCount = 0;

static void prepareTables() {
  if (tablesReady) return;
  hannPower = 0;
  for (int n = 0; n < RF_FRAME; n++) {
    double w = 0.5 - 0.5 * cos(2.0 * M_PI * n / RF_FRAME);
    hannWindow[n] = (float)w;
    hannPower += w * w;
  }
  for (int k = 0; k < RF_FRAME / 2; k++) {
    twiddleCos[k] = (float)cos(2.0 * M_PI * k / RF_FRAME);
    twiddleSin[k] = (float)-sin(2.0 * M_PI * k / RF_FRAME);
  }
  int bits = 0;
  while ((1 << bits) < RF_FRAME) bits++;
  for (int i = 0; i < RF_FRAME; i++) {
    int r = 0;
    for (int b = 0; b < bits; b++) {
      if (i & (1 << b)) r |= 1 << (bits - 1 - b);
    }
    bitReverse[i] = (uint16_t)r;
  }
  tablesReady = true;
}
static void fft() {
  for (int i = 0; i < RF_FRAME; i++) {
    int j = bitReverse[i];
    if (j > i) {
      float t = fftRe[i]; fftRe[i] = fftRe[j]; fftRe[j] = t;
      t = fftIm[i]; fftIm[i] = fftIm[j]; fftIm[j] = t;
    }
  }
  for (int size = 2; size <= RF_FRAME; size *= 2) {
    int half = size / 2;
    int step = RF_FRAME / size;
    for (int start = 0; start < RF_FRAME; start += size) {
      for (int k = 0; k < half; k++) {
        float wr = twiddleCos[k * step];
        float wi = twiddleSin[k * step];
        int a = start + k;
        int b = a + half;
        float tr = fftRe[b] * wr - fftIm[b] * wi;
        float ti = fftRe[b] * wi + fftIm[b] * wr;
        fftRe[b] = fftRe[a] - tr;
        fftIm[b] = fftIm[a] - ti;
        fftRe[a] += tr;
        fftIm[a] += ti;
      }
    }
  }
}
int rain_frame_size() { return RF_FRAME; }
int rain_window_frames() { return RF_WINDOW_FRAMES; }
int rain_sample_rate() { return RF_FS; }
void rain_window_start() {
  prepareTables();
  frameCount = 0;
}

void rain_window_add_frame(const float *samples) {
  if (frameCount >= RF_WINDOW_FRAMES) return;

  double mean = 0;
  for (int n = 0; n < RF_FRAME; n++) mean += samples[n];
  mean /= RF_FRAME;

  for (int n = 0; n < RF_FRAME; n++) {
    fftRe[n] = (float)((samples[n] - mean) * hannWindow[n]);
    fftIm[n] = 0;
  }
  fft();

  double sumPower = 0, sumBins = 0;
  double sumHighPower = 0, sumHighBins = 0;
  double sumBandPower = 0;

  for (int b = 0; b < RF_NBANDS; b++) {
    int lo = RF_BIN_LO[b];
    int hi = RF_BIN_HI[b];
    double bandSum = 0;
    for (int k = lo; k < hi; k++) {
      bandSum += (double)fftRe[k] * fftRe[k] + (double)fftIm[k] * fftIm[k];
    }
    int bins = hi - lo;
    double power = bandSum / hannPower / bins;
    bandDb[frameCount][b] = (float)(10.0 * log10(power + EPS));
    sumBandPower += power;
    sumPower += power * bins;
    sumBins += bins;
    if (b >= RF_HI_START) {
      sumHighPower += power * bins;
      sumHighBins += bins;
    }
  }

  bandPowerSum[frameCount] = sumBandPower;
  levelDb[frameCount] = (float)(10.0 * log10(sumPower / sumBins + EPS));
  highDb[frameCount] = (float)(10.0 * log10(sumHighPower / sumHighBins + EPS));
  frameCount++;
}

static void sortFloats(float *values, int count) {
  for (int i = 1; i < count; i++) {
    float v = values[i];
    int j = i - 1;
    while (j >= 0 && values[j] > v) {
      values[j + 1] = values[j];
      j--;
    }
    values[j + 1] = v;
  }
}

static float pick(const float *sorted, int count, float q) {
  return sorted[(int)(q * (count - 1) + 0.5f)];
}

static void meanAndStd(const float *values, int count, int stride, double &mean, double &stdDev) {
  double sum = 0;
  for (int i = 0; i < count; i++) sum += values[i * stride];
  mean = sum / count;
  double squares = 0;
  for (int i = 0; i < count; i++) {
    double d = values[i * stride] - mean;
    squares += d * d;
  }
  stdDev = sqrt(squares / count);
}
bool rain_window_finish(float *features) {
  const int F = frameCount;
  if (F < 2) return false;
  float all[FULL_FEATURES];
  int out = 0;
  for (int b = 0; b < RF_NBANDS; b++) {
    double mean, stdDev;
    meanAndStd(&bandDb[0][b], F, RF_NBANDS, mean, stdDev);
    all[b] = (float)mean;
    all[RF_NBANDS + b] = (float)stdDev;
  }
  out = 2 * RF_NBANDS;
  double mean, stdDev;
  meanAndStd(levelDb, F, 1, mean, stdDev);
  all[out++] = (float)mean;
  all[out++] = (float)stdDev;
  int onsets = 0;
  for (int i = 1; i < F; i++) {
    if (highDb[i] - highDb[i - 1] >= RF_ONSET_DB) onsets++;
  }
  double flatSum = 0;
  for (int f = 0; f < F; f++) {
    double meanDb = 0;
    for (int b = 0; b < RF_NBANDS; b++) meanDb += bandDb[f][b];
    meanDb /= RF_NBANDS;
    flatSum += meanDb - 10.0 * log10(bandPowerSum[f] / RF_NBANDS + EPS);
  }
  sortFloats(levelDb, F);
  all[out++] = pick(levelDb, F, PCT_10);
  all[out++] = pick(levelDb, F, PCT_90);
  sortFloats(highDb, F);
  all[out++] = pick(highDb, F, PCT_10);
  all[out++] = pick(highDb, F, PCT_50);
  all[out++] = pick(highDb, F, PCT_90);
  all[out++] = (float)(flatSum / F);
  double duration = (double)F * RF_FRAME / RF_FS;
  all[out++] = (float)(onsets / duration);
  for (int i = 0; i < RF_N_AUDIO; i++) features[i] = all[i];
  return true;
}
int rain_feature_count() { return RF_N_FEATURES; }
const char *rain_feature_name(int index) {
  static char name[16];
  if (index < 0 || index >= RF_N_FEATURES) return "?";

  if (index < RF_NBANDS) {
    snprintf(name, sizeof(name), "band_mean_%d", index);
    return name;
  }
  if (index < 2 * RF_NBANDS) {
    snprintf(name, sizeof(name), "band_std_%d", index - RF_NBANDS);
    return name;
  }

  static const char *const rest[] = {
    "lvl_mean", "lvl_std", "lvl_p10", "lvl_p90",
    "hi_p10", "hi_p50", "hi_p90", "flat_mean", "onset_rate",
  };
  return rest[index - 2 * RF_NBANDS];
}
float rain_model_probability(const float *features) {
  return rain_model_prob(features);
}
void rain_filter_reset(RainFilter &filter) {
  filter.value = 0.0f;
  filter.raining = false;
}
bool rain_filter_step(RainFilter &filter, float probability) {
  float alpha = probability > filter.value ? RF_ALPHA_UP : RF_ALPHA_DOWN;
  filter.value += alpha * (probability - filter.value);

  bool before = filter.raining;

  if (!filter.raining && filter.value >= RF_THR_ON) {
    filter.raining = true;
  } else if (filter.raining && filter.value < RF_THR_OFF) {
    filter.raining = false;
  }

  return filter.raining != before;
}
float rain_threshold_on() { return RF_THR_ON; }
float rain_threshold_off() { return RF_THR_OFF; }