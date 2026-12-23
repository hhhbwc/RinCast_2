// How loud a stream was, for the ten-second audio lines: pure text from a peak, so the lines
// can say "-inf" for sound that never came and "-6.0" for sound at half scale.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdio>

namespace rv {

// Decibels below full scale of a 16-bit peak (32768 is full scale), written into `text`.
// "-inf" when the peak is 0, which is a ten-second window without a sound.
inline const char* PeakDbText(int peak16, char* text, size_t size) {
    if (peak16 <= 0) {
        std::snprintf(text, size, "-inf");
        return text;
    }
    // Rounded to the decimal that is printed, so a hair below full scale reads "0.0" and never
    // "-0.0".
    double db = std::round(200.0 * std::log10(double(peak16) / 32768.0)) / 10.0;
    if (db == 0.0) db = 0.0;
    std::snprintf(text, size, "%.1f", db);
    return text;
}

}  // namespace rv
