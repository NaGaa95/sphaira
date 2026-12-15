#pragma once

#include "common.hpp"

#include <math.h>
#include <stdint.h>
#include <string.h>

namespace video {

// changes the speed of stereo audio without changing its pitch (wsola): short
// windows are taken from the input at the new speed, each moved a little to
// where it lines up best with the one before, and crossfaded.
class Tempo {
public:
    static constexpr int HOP = 512;
    static constexpr int WINDOW = HOP * 2;
    static constexpr int SEARCH = 320;

    void Reset(double speed) {
        m_speed = speed;
        m_input.count = 0;
        m_position = 0;
        m_has_tail = false;
    }

    auto IsActive() const -> bool {
        return m_speed != 1.0;
    }

    // calls output(samples, count) with what is ready. a little less than a
    // window of the input stays behind until more of it follows.
    template<typename F>
    void Process(const int16_t* in, int count, F&& output) {
        for (int i = 0; i < count * 2; i++) {
            if (!m_input.Add(in[i])) {
                return;
            }
        }

        while (static_cast<int>(m_position) + WINDOW + SEARCH * 2 <= m_input.count / 2) {
            const auto start = static_cast<int>(m_position);
            const auto best = start + (m_has_tail ? FindOffset(start) : 0);
            const auto window = m_input.data + best * 2;

            int16_t out[HOP * 2];
            for (int i = 0; i < HOP; i++) {
                const auto fade = static_cast<float>(i) / HOP;
                for (int c = 0; c < 2; c++) {
                    const auto sample = window[i * 2 + c];
                    out[i * 2 + c] = m_has_tail
                        ? static_cast<int16_t>(lrintf(m_tail[i * 2 + c] * (1.f - fade) + sample * fade)) : sample;
                }
            }

            memcpy(m_tail, window + HOP * 2, sizeof(m_tail));
            m_has_tail = true;
            output(static_cast<const int16_t*>(out), HOP);

            m_position += HOP * m_speed;
            const auto used = Min(static_cast<int>(m_position), m_input.count / 2);
            m_input.RemoveFirst(used * 2);
            m_position -= used;
        }
    }

private:
    // every other sample of one channel is plenty to find the best match.
    auto FindOffset(int start) const -> int {
        float best_score = -2.f;
        int best = 0;
        for (int offset = 0; offset < SEARCH * 2; offset += 4) {
            const auto window = m_input.data + (start + offset) * 2;
            float match = 0.f, energy = 1.f;
            for (int i = 0; i < HOP; i += 2) {
                const float a = m_tail[i * 2];
                const float b = window[i * 2];
                match += a * b;
                energy += b * b;
            }

            const auto score = match / sqrtf(energy);
            if (offset == 0 || score > best_score) {
                best_score = score;
                best = offset;
            }
        }
        return best;
    }

    Array<int16_t> m_input{};
    int16_t m_tail[HOP * 2];
    double m_position{};
    double m_speed{1.0};
    bool m_has_tail{};
};

} // namespace video
