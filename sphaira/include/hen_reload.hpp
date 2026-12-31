#pragma once

#include <cstdint>
#include <string>

namespace sphaira::hen_reload {

enum class Phase {
    Idle,
    Busy,
    Result,
};

struct View {
    Phase phase{Phase::Idle};
    std::string title{};
    std::string text{};
    float fraction{-1.f};
    bool locked{};
    bool good{};
    bool exit_home{};
};

/// Unblocks HOME if needed.
void Exit();

/// Starts the background reload worker thread. updated is for when kaiHEN's
/// files were just replaced, one that is too old for it then needs a restart.
void Start(bool updated = false);

/// Advances stuck-timeout handling, HOME button locking, and worker joining.
void Poll();

/// Copies the current view state for rendering.
auto GetView() -> View;

} // namespace sphaira::hen_reload
