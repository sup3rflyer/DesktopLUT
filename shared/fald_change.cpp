// DesktopLUT - shared/fald_change.cpp (see fald_change.h)
#include "fald_change.h"

#include <algorithm>

int g_faldStarFuseOverride = -1;

// The shaders' ZoneOfPixel for one axis: the zone a lattice-local pixel's CENTRE lies in (fald_shader.h; fald_panel.h
// FaldZoneOfPixel is its C++ twin, kept inline here so this file stays standalone).
static unsigned int ZoneOf(unsigned int local, unsigned int count, unsigned int extent) {
    return (unsigned int)(((2ull * local + 1ull) * count) / (2ull * extent));
}

bool FaldTouchedZones(const FaldChangeRect* rects, int numRects, unsigned int originX, unsigned int originY, unsigned int latW,
                      unsigned int latH, unsigned int cols, unsigned int rows, unsigned int maxZones, std::vector<uint32_t>& out,
                      std::vector<uint8_t>* scratch, unsigned int inflatePx) {
    out.clear();
    if (cols == 0 || rows == 0 || latW == 0 || latH == 0) return false;
    // The per-zone seen marks: no heap in the steady state (this runs in DWM's present). A lattice up to
    // FALD_TOUCHED_STACK_ZONES zones uses the stack; a larger one the caller's scratch (assign keeps its capacity), and
    // only without one a vector of its own.
    const size_t zones = (size_t)cols * rows;
    uint8_t stackSeen[FALD_TOUCHED_STACK_ZONES];
    std::vector<uint8_t> ownSeen;
    uint8_t* seen = stackSeen;
    if (zones <= FALD_TOUCHED_STACK_ZONES) {
        std::fill(stackSeen, stackSeen + zones, (uint8_t)0);
    } else if (scratch) {
        scratch->assign(zones, (uint8_t)0);
        seen = scratch->data();
    } else {
        ownSeen.assign(zones, (uint8_t)0);
        seen = ownSeen.data();
    }
    unsigned int n = 0;
    const int64_t x0 = (int64_t)originX, y0 = (int64_t)originY, x1 = x0 + (int64_t)latW, y1 = y0 + (int64_t)latH;
    const int64_t grow = (int64_t)inflatePx;
    for (int i = 0; i < numRects; i++) {
        if (rects[i].left >= rects[i].right || rects[i].top >= rects[i].bottom) continue;   // an empty rect stays empty, grown or not
        // grow, then clip to the lattice (half-open), in lattice-local pixels
        const int64_t l = std::max<int64_t>((int64_t)rects[i].left - grow, x0) - x0;
        const int64_t t = std::max<int64_t>((int64_t)rects[i].top - grow, y0) - y0;
        const int64_t r = std::min<int64_t>((int64_t)rects[i].right + grow, x1) - x0;
        const int64_t b = std::min<int64_t>((int64_t)rects[i].bottom + grow, y1) - y0;
        if (r <= l || b <= t) continue;
        const unsigned int c0 = ZoneOf((unsigned int)l, cols, latW), c1 = ZoneOf((unsigned int)(r - 1), cols, latW);
        const unsigned int r0 = ZoneOf((unsigned int)t, rows, latH), r1 = ZoneOf((unsigned int)(b - 1), rows, latH);
        for (unsigned int zy = r0; zy <= r1 && zy < rows; zy++)
            for (unsigned int zx = c0; zx <= c1 && zx < cols; zx++) {
                uint8_t& s = seen[(size_t)zy * cols + zx];
                if (s) continue;
                s = 1;
                if (++n > maxZones) { out.clear(); return false; }
            }
    }
    out.reserve(n);
    for (size_t k = 0; k < zones; k++)
        if (seen[k]) out.push_back((uint32_t)k);
    return true;
}

unsigned int FaldChangeMaxZones(unsigned int totalZones) {
    return totalZones / 2u > 0u ? totalZones / 2u : 1u;
}

FaldChangePath FaldChangeDecide(const FaldChangeInputs& in, unsigned int maxZones) {
    if (!in.stateComplete || !in.settingsSame || !in.frameKnown || !in.gainFused) return FALD_CHANGE_FULL;
    if (in.temporalMode != 0u && in.temporalMode != 3u) return FALD_CHANGE_FULL;   // a mode this build does not run
    if (in.touchedZones > maxZones || in.totalZones == 0u) return FALD_CHANGE_FULL;
    return FALD_CHANGE_PARTIAL;
}
