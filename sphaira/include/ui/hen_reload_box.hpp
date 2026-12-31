#pragma once

#include "ui/option_box.hpp"
#include <string>
#include <vector>

namespace sphaira::ui {

class HenReloadBox final : public Widget {
public:
    // updated is for when kaihen's files were just replaced, it then doesn't ask first.
    explicit HenReloadBox(bool updated = false);

    // what it does, also shown with the option.
    static auto GetInfo() -> std::string;

    auto Update(Controller* controller, TouchInfo* touch) -> void override;
    auto Draw(NVGcontext* vg, Theme* theme) -> void override;

private:
    enum class Stage {
        Confirm,
        Busy,
        Result,
    };

    void SetupConfirm();
    void SetupResult(bool exit_home);
    void SetIndex(s64 index);
    void HandleConfirm();
    void Start(bool updated);
    void HandleResultConfirm();

    Stage m_stage{Stage::Confirm};
    std::vector<OptionBoxEntry> m_entries{};
    s64 m_index{};
    bool m_result_exit_home{};
};

} // namespace sphaira::ui
