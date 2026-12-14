#include "Ld2450Decoder.h"

namespace {
// The module reports speed in cm/s. Everything downstream -- the MQTT payloads,
// the dashboards, the struct comment -- says m/s (it used to say m/s and mean
// km/h, a factor of 100), so the conversion happens here and nowhere else.
constexpr float kCmPerSecondToMetresPerSecond = 0.01f;
}  // namespace

int16_t Ld2450Decoder::decodeCoordinate(uint8_t lowByte, uint8_t highByte) {
    int16_t coordinate = (highByte & 0x7F) << 8 | lowByte;
    if ((highByte & 0x80) == 0) coordinate = -coordinate;
    return coordinate;
}

int16_t Ld2450Decoder::decodeSpeed(uint8_t lowByte, uint8_t highByte) {
    int16_t speed = (highByte & 0x7F) << 8 | lowByte;
    if ((highByte & 0x80) == 0) speed = -speed;
    return speed;
}

void Ld2450Decoder::finishFrame(std::vector<Ld2450Target>& out) {
    frames_++;
    lastTargetCount_ = 0;
    for (int i = 0; i < TARGETS; i++) {
        const uint8_t* t = targetData_ + i * TARGET_BYTES;
        const int16_t x = decodeCoordinate(t[0], t[1]);
        const int16_t y = decodeCoordinate(t[2], t[3]);
        const int16_t v = decodeSpeed(t[4], t[5]);

        // An empty slot is all zeroes. Testing x alone threw away a target
        // standing on the centre line (x == 0, y == 3 m), which is exactly where
        // someone walks when they come straight at the radar.
        if (x == 0 && y == 0) continue;

        if (x < -kMaxMillimetres || x > kMaxMillimetres ||
            y < -kMaxMillimetres || y > kMaxMillimetres ||
            v < -kMaxCmPerSecond   || v > kMaxCmPerSecond) {
            implausible_++;
            continue;
        }

        out.push_back(Ld2450Target{x / 1000.0f, y / 1000.0f,
                                   static_cast<float>(v) * kCmPerSecondToMetresPerSecond, i});
        lastTargetCount_++;
    }
}

bool Ld2450Decoder::feed(uint8_t byteValue, std::vector<Ld2450Target>& out) {
    switch (state_) {
        case SEARCH_FOR_START:
            if ((startSeqCount_ == 0 && byteValue == 0xAA) ||
                (startSeqCount_ == 1 && byteValue == 0xFF) ||
                (startSeqCount_ == 2 && byteValue == 0x03) ||
                (startSeqCount_ == 3 && byteValue == 0x00)) {
                startSeqCount_++;
            } else {
                // 0xAA starts again rather than being consumed, so a header
                // that ran into another header still recovers.
                startSeqCount_ = (byteValue == 0xAA) ? 1 : 0;
            }
            if (startSeqCount_ == 4) {
                state_         = PROCESSING_DATA;
                dataByteCount_ = 0;
                startSeqCount_ = 0;
            }
            break;

        case PROCESSING_DATA:
            targetData_[dataByteCount_++] = byteValue;
            if (dataByteCount_ == TOTAL_TARGET_BYTES) {
                state_       = VERIFY_END;
                endSeqCount_ = 0;
            }
            break;

        case VERIFY_END:
            if ((endSeqCount_ == 0 && byteValue == 0x55) ||
                (endSeqCount_ == 1 && byteValue == 0xCC)) {
                endSeqCount_++;
            } else {
                // Out of step: the frame was truncated or the header was a
                // coincidence. Count it and resync, letting a 0xAA start a new
                // header instead of dropping it.
                badFrames_++;
                state_         = SEARCH_FOR_START;
                endSeqCount_   = 0;
                startSeqCount_ = (byteValue == 0xAA) ? 1 : 0;
                break;
            }
            if (endSeqCount_ == TOTAL_END_BYTES) {
                finishFrame(out);
                state_       = SEARCH_FOR_START;
                endSeqCount_ = 0;
                return true;
            }
            break;
    }
    return false;
}
