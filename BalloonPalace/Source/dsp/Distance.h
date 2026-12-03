#pragma once
#include "Ambi.h"
#include <array>
#include <vector>

namespace fp
{
//==============================================================================
// How far away something is, after the IEM RoomEncoder: the sound reaches you along its direct
// path and off the six walls of a room round the sphere (first-order image sources), each path
// with its own
//   * delay: its length / 343 m/s, read with Hermite interpolation and glided across each block,
//     so a thing flying towards you or away bends in pitch (Doppler) as it would,
//   * level: 1 / distance (as RoomEncoder), unity at 4 m: inside a small bubble everything is near
//     and loud, inside a big one far and quiet (1.5 m: about +8 dB, 24 m: about -14 dB at the edge),
//     never more than +12 dB, and each wall takes another 9 dB off,
//   * colour: air takes a little of the highs off with distance (a one-pole lowpass falling from
//     20 kHz near you to about 16 kHz at 6 m and 9 kHz at 30 m), and each wall takes some more (RoomEncoder's shelves do this per
//     reflection order),
//   * direction: the direct path through ambi::encodeNear (so inside a metre or so it spreads round
//     your head), the reflections as plane waves from their image sources.
// Positions come in as fractions of the bubble's radius (|p| <= 1); radiusM says how many metres
// that is (the Distance knob: the size of the bubble you're in). The room's walls stand just outside the sphere; the listener is at its centre.
class DistanceSource
{
public:
    static constexpr int kTaps = 7;   // direct + 6 walls
    // Doppler off: a moving sound's delays may only drift (at most 0.15 % speed, under 3 cents), so it
    // keeps its pitch; the distance still sounds the same
    bool doppler = true;
    static inline bool withWalls = true;   // (a test turns the walls off to check the direct path alone)
    int order = ambi::kOrder;              // the Ambisonic order it encodes to (the processor sets it)
    // in a fog bank (0..1): the direct sound loses its higher orders (so it comes from a wide patch of the sphere, not
    // a point) and more of its highs
    float blur = 0.0f;
    static constexpr float refMetres = 4.0f;   // at 4 m a sound is at unity; nearer louder (up to +12 dB), further quieter (1 / distance)

    void prepare (double sampleRate, int maxBlock)
    {
        sr = sampleRate;
        size = 1;
        while (size < (int) (0.9 * sr) + maxBlock + 8) size <<= 1;    // up to ~300 m of path (a 50 m bubble's walls)
        ring.assign ((size_t) size, 0.0f);
        tmp.assign ((size_t) std::max (1, maxBlock), 0.0f);
        w = 0; fresh = true;
        for (auto& t : taps) t = Tap {};
    }

    void reset() { std::fill (ring.begin(), ring.end(), 0.0f); w = 0; fresh = true; for (auto& t : taps) t = Tap {}; }

    // mono in; adds into 'out' (16 channels) and, for the direct path, 'send' (the reverb) at sendGain.
    // The place glides from where the last block left it to posTo (and the bubble from its last size to
    // radiusM) in steps of kStep samples: every step works out its paths afresh, and the gains, delays
    // and directions glide per sample within it, so a fast flight stays smooth at the higher orders
    // however long the host's blocks are.
    static constexpr int kStep = 32;
    void process (const float* in, int n, ambi::Vec3 posTo, float radiusM, float* const* out, float* const* send, float sendGain) noexcept
    {
        if ((int) tmp.size() < n) tmp.resize ((size_t) n);
        for (int i = 0; i < n; ++i) { ring[(size_t) w] = in[i]; w = (w + 1) & (size - 1); }
        if (fresh) { lastPos = posTo; lastRadius = radiusM; }
        const ambi::Vec3 from = lastPos;
        const float r0 = lastRadius;
        // (a sound that hardly moves this block takes it in one step, as before)
        const bool still = (posTo - from).length() < 1.0e-3f && std::abs (radiusM - r0) < 1.0e-3f * std::max (1.0f, r0);
        const int stride = still ? n : kStep;
        for (int i0 = 0; i0 < n; i0 += stride)
        {
            const int i1 = std::min (n, i0 + stride);
            const float f = (float) i1 / (float) n;
            step (i0, i1, n, from + (posTo - from) * f, r0 + (radiusM - r0) * f, out, send, sendGain);
            fresh = false;
        }
        lastPos = posTo; lastRadius = radiusM;
    }

private:
    // the samples i0..i1 of this block (n long): the paths of a sound at posTo in a bubble of radiusM
    void step (int i0, int i1, int n, ambi::Vec3 posTo, float radiusM, float* const* out, float* const* send, float sendGain) noexcept
    {
        const int m = i1 - i0;
        const ambi::Vec3 s = ambi::Vec3 { posTo.x, posTo.y, posTo.z } * radiusM;   // metres
        const float H = radiusM * 1.6f + 2.0f;                                        // the walls, well clear of the sphere
        const ambi::Vec3 img[kTaps] = { s,
                                        {  2 * H - s.x, s.y, s.z }, { -2 * H - s.x, s.y, s.z },
                                        { s.x,  2 * H - s.y, s.z }, { s.x, -2 * H - s.y, s.z },
                                        { s.x, s.y,  2 * H - s.z }, { s.x, s.y, -2 * H - s.z } };
        const float ref = refMetres;   // a fixed reference: the same sound is louder in a small bubble than a big one
        const float inv = 1.0f / (float) m;
        for (int k = 0; k < (withWalls ? kTaps : 1); ++k)
        {
            auto& t = taps[(size_t) k];
            const float d = std::max (k == 0 ? 0.3f : 0.5f, img[k].length());
            const float delay = d / 343.0f * (float) sr;
            const float gain = std::min (4.0f, ref / d) * (k == 0 ? 1.0f : 0.35f);   // each wall -9 dB: enough to say how far, not enough to blur where
            const float air = 20000.0f / (1.0f + d / 25.0f) * (k == 0 ? 1.0f - 0.65f * blur : 0.55f);
            const float a = 1.0f - std::exp (-(float) kTwoPi * std::min (air, (float) sr * 0.45f) / (float) sr);
            ambi::Coefs c = k == 0 ? ambi::encodeNear (posTo, order) : ambi::sh (img[k].normalised(), order);
            if (k == 0 && blur > 0.0f)
            {
                const float per = 1.0f - 0.8f * std::min (1.0f, blur);
                float wl = 1.0f;
                for (int l = 0; l <= order; ++l, wl *= per)
                    for (int ch = l * l; ch < ambi::chFor (l); ++ch) c[(size_t) ch] *= wl;
            }
            if (fresh) { t.delay = delay; t.gain = gain; t.coef = c; t.a = a; }
            float delayTo = delay;
            if (! doppler) delayTo = std::clamp (delay, t.delay - 0.0015f * (float) m, t.delay + 0.0015f * (float) m);

            // the path: read back along the ring (gliding the delay), filter, level
            const float d0 = t.delay, dd = (delayTo - d0) * inv, g0 = t.gain, dg = (gain - g0) * inv;
            float lp = t.lp;
            for (int j = 0; j < m; ++j)
            {
                const float dl = d0 + dd * (float) (j + 1);
                const float x = read ((float) (w - n + i0 + j) - dl);
                lp += a * (x - lp);
                tmp[(size_t) j] = lp * (g0 + dg * (float) (j + 1));
            }
            t.lp = flushDenormal (lp);
            t.delay = delayTo; t.gain = gain; t.a = a;

            // into the channels, the gains gliding from the last step's direction
            for (int ch = 0; ch < ambi::chFor (order); ++ch)
            {
                const float c0 = t.coef[(size_t) ch], c1 = c[(size_t) ch];
                if (c0 == 0.0f && c1 == 0.0f) continue;
                const float dc = (c1 - c0) * inv;
                float* o = out[ch] + i0;
                float* sd = (k == 0 && send != nullptr) ? send[ch] + i0 : nullptr;
                for (int j = 0; j < m; ++j)
                {
                    const float y = (c0 + dc * (float) (j + 1)) * tmp[(size_t) j];
                    o[j] += y;
                    if (sd != nullptr) sd[j] += sendGain * y;
                }
            }
            t.coef = c;
        }
    }

    struct Tap { float delay = 0.0f, gain = 0.0f, a = 1.0f, lp = 0.0f; ambi::Coefs coef {}; };

    float read (float pos) const noexcept
    {
        const float f = std::floor (pos);
        const int i = (int) f;
        const float t = pos - f;
        const int m = size - 1;
        return hermite (ring[(size_t) ((i - 1) & m)], ring[(size_t) (i & m)], ring[(size_t) ((i + 1) & m)], ring[(size_t) ((i + 2) & m)], t);
    }

    double sr = 48000.0;
    std::vector<float> ring, tmp;
    int size = 1, w = 0;
    bool fresh = true;
    ambi::Vec3 lastPos {};
    float lastRadius = 1.0f;
    std::array<Tap, kTaps> taps {};
};
} // namespace fp
