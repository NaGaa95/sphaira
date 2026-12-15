#pragma once

#include "ui/menus/menu_base.hpp"
#include "ui/list.hpp"
#include "ui/progress_box.hpp"
#include "ui/scrolling_text.hpp"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace sphaira::ui::menu::install {

// Reusable two-panel non-modal install dashboard (live status card +
// scrollable session log backed by an off-stack ui::ProgressBox worker).
struct Menu : MenuBase {
    Menu(const std::string& title, u32 flags);
    virtual ~Menu();

    void Update(Controller* controller, TouchInfo* touch) override;
    void UpdateBackground() override;
    void Draw(NVGcontext* vg, Theme* theme) override;

protected:
    void SetContentRect(const Vec4& rect);
    void SetIdleText(std::string text);
    void SetEmptyLogText(std::string text);
    void SetBatchProgress(size_t current, size_t total);
    void ClearBatchProgress();

    // Launches callback inside an off-stack ProgressBox worker thread.
    // Must only be called when no job is currently active.
    void StartJob(const std::string& name, ProgressBoxCallback callback, std::function<void(Result)> on_done = nullptr);
    void CancelActiveJob();
    auto IsJobActive() const -> bool { return m_active_box != nullptr; }

    // Called on the UI thread when the user confirms cancellation via B.
    virtual void OnCancelActiveJob() { CancelActiveJob(); }
    virtual bool CanDismiss() const { return true; }

private:
    struct LogEntry {
        std::string name{};
        std::string detail{};
        Result rc{};
    };

    void RebuildLayout();
    void PollActiveJob();
    void DrawStatusCard(NVGcontext* vg, Theme* theme, const Vec4& panel);
    void DrawLogPanel(NVGcontext* vg, Theme* theme, const Vec4& panel);
    void SetIndex(s64 index);
    void RefreshActions();
    void UpdateSummaryHeading();

private:
    Vec4 m_content_rect{40.f, 100.f, 1200.f, 530.f};
    std::string m_idle_text{};
    std::string m_empty_log_text{};
    bool m_screen_toggle_enabled{};

    std::unique_ptr<ProgressBox> m_active_box{};
    std::string m_active_name{};
    std::function<void(Result)> m_active_done{};
    Result m_active_result{};
    TimeStamp m_job_start_ts{};
    size_t m_batch_current{};
    size_t m_batch_total{};

    std::unique_ptr<ui::List> m_list{};
    std::vector<LogEntry> m_log{};
    size_t m_ok_count{};
    size_t m_fail_count{};
    s64 m_index{};

    ScrollingText m_scroll_title{};
    ScrollingText m_scroll_transfer{};
    ScrollingText m_scroll_row_name{};
};

} // namespace sphaira::ui::menu::install
