#pragma once
#include <Arduino.h>

struct AlbumArt {
  static constexpr size_t capacity = 12288;
  uint8_t jpeg[capacity];
  size_t size = 0;
  bool overflow = false;
  bool load(const char *path);
};
