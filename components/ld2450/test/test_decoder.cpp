// Host unit tests for the LD2450 frame decoder: pure C++, no IDF.
//
// The frame is AA FF 03 00, three 8-byte targets, 55 CC. Coordinates and speed
// are little-endian sign-magnitude (bit 15 set = positive).

#include "Ld2450Decoder.h"

#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

bool nearly(float a, float b) { return std::fabs(a - b) < 1e-4f; }

void putCoord(std::vector<uint8_t>& f, int16_t mm) {
    uint16_t mag = (uint16_t)(mm < 0 ? -mm : mm);
    uint16_t raw = (mm >= 0) ? (mag | 0x8000) : mag;
    f.push_back(raw & 0xFF);
    f.push_back((raw >> 8) & 0xFF);
}

// One full frame for up to three targets {x_mm, y_mm, speed_cms}.
std::vector<uint8_t> makeFrame(const std::vector<std::array<int16_t, 3>>& targets) {
    std::vector<uint8_t> f = {0xAA, 0xFF, 0x03, 0x00};
    for (int i = 0; i < 3; ++i) {
        if (i < (int)targets.size()) {
            putCoord(f, targets[i][0]);
            putCoord(f, targets[i][1]);
            putCoord(f, targets[i][2]);
            f.push_back(0); f.push_back(0);  // distance resolution, unused
        } else {
            for (int b = 0; b < 8; ++b) f.push_back(0);
        }
    }
    f.push_back(0x55); f.push_back(0xCC);
    return f;
}

struct Result {
    std::vector<Ld2450Target> targets;
    uint32_t frames = 0, badFrames = 0, implausible = 0;
};

Result decodeAll(const std::vector<uint8_t>& bytes) {
    Ld2450Decoder dec;
    Result r;
    for (uint8_t b : bytes) dec.feed(b, r.targets);
    r.frames = dec.frames();
    r.badFrames = dec.badFrames();
    r.implausible = dec.implausible();
    return r;
}

void test_single_target() {
    auto r = decodeAll(makeFrame({{{1000, 2000, 100}}}));   // 1.0 m, 2.0 m, 3.6 km/h
    CHECK(r.targets.size() == 1);
    if (r.targets.size() == 1) {
        CHECK(nearly(r.targets[0].x, 1.0f));
        CHECK(nearly(r.targets[0].y, 2.0f));
        CHECK(nearly(r.targets[0].speedKmh, 3.6f));
        CHECK(r.targets[0].reference == 0);
    }
    CHECK(r.frames == 1);
}

void test_negative_coords() {
    auto r = decodeAll(makeFrame({{{-1500, -500, -50}}}));
    CHECK(r.targets.size() == 1);
    if (r.targets.size() == 1) {
        CHECK(nearly(r.targets[0].x, -1.5f));
        CHECK(nearly(r.targets[0].y, -0.5f));
        CHECK(nearly(r.targets[0].speedKmh, -1.8f));
    }
}

// An empty room still sends frames; the counter is what tells a dead radar from
// a quiet one.
void test_empty_frame_counts() {
    auto r = decodeAll(makeFrame({}));
    CHECK(r.targets.empty());
    CHECK(r.frames == 1);
}

// Someone walking straight at the radar sits on the centre line: x == 0, y != 0.
// This was being thrown away when the test was "x != 0".
void test_target_on_centre_line_is_reported() {
    auto r = decodeAll(makeFrame({{{0, 2000, 100}}}));
    CHECK(r.targets.size() == 1);
    if (r.targets.size() == 1) {
        CHECK(nearly(r.targets[0].x, 0.0f));
        CHECK(nearly(r.targets[0].y, 2.0f));
    }
}

void test_on_axis_target_is_reported() {
    auto r = decodeAll(makeFrame({{{1200, 0, 0}}}));
    CHECK(r.targets.size() == 1);
    if (r.targets.size() == 1) CHECK(nearly(r.targets[0].x, 1.2f));
}

void test_three_targets() {
    auto r = decodeAll(makeFrame({{{1000, 1000, 10}}, {{-1000, 2000, 0}}, {{0, 3000, -20}}}));
    CHECK(r.targets.size() == 3);
    if (r.targets.size() == 3) {
        CHECK(r.targets[0].reference == 0);
        CHECK(r.targets[1].reference == 1);
        CHECK(r.targets[2].reference == 2);
        CHECK(nearly(r.targets[2].y, 3.0f));
    }
}

void test_resync_after_garbage() {
    std::vector<uint8_t> bytes = {0x12, 0x34, 0xAA, 0x00, 0xFF};
    auto f = makeFrame({{{800, 800, 20}}});
    bytes.insert(bytes.end(), f.begin(), f.end());
    auto r = decodeAll(bytes);
    CHECK(r.targets.size() == 1);
    if (r.targets.size() == 1) CHECK(nearly(r.targets[0].x, 0.8f));
}

void test_frame_split_across_feeds() {
    auto f = makeFrame({{{1000, 1000, 0}}});
    Ld2450Decoder dec;
    std::vector<Ld2450Target> out;
    bool completed = false;
    for (uint8_t b : f) completed |= dec.feed(b, out);
    CHECK(completed);
    CHECK(out.size() == 1);
}

// A truncated frame must be counted, and the next good frame must still decode.
void test_bad_tail_is_counted_and_recovers() {
    auto bad = makeFrame({{{1000, 1000, 0}}});
    bad[bad.size() - 2] = 0x56;              // 0x55 replaced
    auto good = makeFrame({{{500, 1500, 0}}});
    bad.insert(bad.end(), good.begin(), good.end());
    auto r = decodeAll(bad);
    CHECK(r.badFrames == 1);
    CHECK(r.targets.size() == 1);
    if (r.targets.size() == 1) CHECK(nearly(r.targets[0].y, 1.5f));
}

// Coordinates past the module's range are corruption, not a person.
void test_implausible_coordinate_rejected() {
    auto r = decodeAll(makeFrame({{{9000, 1000, 0}}}));
    CHECK(r.targets.empty());
    CHECK(r.implausible == 1);
    CHECK(r.frames == 1);
}

void test_implausible_speed_rejected() {
    auto r = decodeAll(makeFrame({{{1000, 1000, 2000}}}));   // 2000 cm/s = 72 km/h
    CHECK(r.targets.empty());
    CHECK(r.implausible == 1);
}

}  // namespace

int main() {
    test_single_target();
    test_negative_coords();
    test_empty_frame_counts();
    test_target_on_centre_line_is_reported();
    test_on_axis_target_is_reported();
    test_three_targets();
    test_resync_after_garbage();
    test_frame_split_across_feeds();
    test_bad_tail_is_counted_and_recovers();
    test_implausible_coordinate_rejected();
    test_implausible_speed_rejected();

    if (g_failures == 0) {
        printf("OK: all LD2450 decoder tests passed\n");
        return 0;
    }
    printf("FAILED: %d check(s)\n", g_failures);
    return 1;
}
