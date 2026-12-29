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

/// Opens RO + HEN homebrew session at startup so it stays valid during reload.
void Init();

/// Unblocks HOME if needed and closes the HEN session handle on exit.
void Exit();

/// Starts the background reload worker thread.
void Start();

/// Advances stuck-timeout handling, HOME button locking, and worker joining.
void Poll();

/// Copies the current view state for rendering.
auto GetView() -> View;

} // namespace sphaira::hen_reload
