#pragma once

#include "ui/widget.hpp"

namespace sphaira::ui {

class HenReloadBox final : public Widget {
public:
    HenReloadBox();

    auto Update(Controller* controller, TouchInfo* touch) -> void override;
    auto Draw(NVGcontext* vg, Theme* theme) -> void override;

private:
    enum class Stage {
        Confirm,
        Busy,
        Result,
    };

    void SetupConfirmActions();
    void SetupResultActions(bool exit_home);
    void HandleConfirm();
    void HandleResultConfirm();

    Stage m_stage{Stage::Confirm};
    bool m_confirm_cancel{};
    bool m_result_exit_home{};
};

} // namespace sphaira::ui
