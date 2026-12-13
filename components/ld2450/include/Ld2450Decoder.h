#pragma once

#include <cstdint>
#include <vector>

// One decoded LD2450 target, in the units everything else in this house uses.
struct Ld2450Target {
    float x;          // metres, +right of the radar's centre line
    float y;          // metres, +away from the radar
    float speedKmh;   // km/h. The module reports cm/s; see kCmPerSecondToKmh
    int   reference;  // target slot 0..2
};

// Byte-oriented decoder for the HLK-LD2450's periodic frame:
//
//   AA FF 03 00 | target 1 | target 2 | target 3 | 55 CC
//
// Each target is 8 bytes: x, y, speed (int16, little-endian, sign in bit 15,
// magnitude in bits 0..14) and a uint16 distance resolution the app ignores.
// The module sends ten of these a second at 256000 baud.
//
// A state machine rather than a buffer scan: the protocol has no checksum and
// no length field, so the header and the tail are the only structure there is,
// and matching them byte by byte recovers on the next frame after any
// corruption. Frames complete out of a header, 24 data bytes, and the tail.
//
// The decoder keeps counters, not time, so it stays host-testable: a driver
// timestamps the frames for link health.
class Ld2450Decoder {
public:
    // Feed one byte. True when a complete frame arrived; any targets in it are
    // appended to `out` (a frame with none is a valid empty room).
    bool feed(uint8_t byte, std::vector<Ld2450Target>& out);

    // Frames whose tail checked out, including empty ones. A radar that has
    // stopped sending shows up here before anything else notices.
    uint32_t frames() const { return frames_; }
    // Frames thrown away because the tail did not arrive where the header said
    // it would, i.e. the byte stream lost sync.
    uint32_t badFrames() const { return badFrames_; }
    // Targets dropped because the coordinates were not physically possible.
    uint32_t implausible() const { return implausible_; }
    // Targets in the most recent frame (0..3).
    int lastTargetCount() const { return lastTargetCount_; }

    static int16_t decodeCoordinate(uint8_t lowByte, uint8_t highByte);
    static int16_t decodeSpeed(uint8_t lowByte, uint8_t highByte);

    // Rough ceiling of the module's range, used to reject corrupt frames: the
    // LD2450 sees 6 m ahead and about 5 m either side.
    static constexpr int16_t kMaxMillimetres = 8000;
    // 1000 cm/s is 36 km/h, well past anything a person does indoors.
    static constexpr int16_t kMaxCmPerSecond = 1000;

private:
    enum State { SEARCH_FOR_START, PROCESSING_DATA, VERIFY_END };
    static constexpr int TOTAL_TARGET_BYTES = 24;
    static constexpr int TOTAL_END_BYTES    = 2;
    static constexpr int TARGET_BYTES       = 8;
    static constexpr int TARGETS            = 3;

    void finishFrame(std::vector<Ld2450Target>& out);

    State   state_         = SEARCH_FOR_START;
    int     startSeqCount_ = 0;
    int     dataByteCount_ = 0;
    int     endSeqCount_   = 0;
    uint8_t targetData_[TOTAL_TARGET_BYTES] = {};

    uint32_t frames_          = 0;
    uint32_t badFrames_       = 0;
    uint32_t implausible_     = 0;
    int      lastTargetCount_ = 0;
};
