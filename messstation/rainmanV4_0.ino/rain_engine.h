//stellt die Methoden zur Verfügung, die der Arduino-Code nutzt
#pragma once
#include <stdint.h>
#include <stdbool.h>
int rain_frame_size();
int rain_window_frames();
int rain_sample_rate();
void rain_window_start();
void rain_window_add_frame(const float *samples);
bool rain_window_finish(float *features);
int rain_feature_count();
const char *rain_feature_name(int index);
float rain_model_probability(const float *features);
struct RainFilter {
  float value;
  bool raining;
};
void rain_filter_reset(RainFilter &filter);
bool rain_filter_step(RainFilter &filter, float probability);
float rain_threshold_on();
float rain_threshold_off();