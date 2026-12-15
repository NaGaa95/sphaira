#pragma once

#include "ui/menus/menu_base.hpp"
#include "ui/list.hpp"
#include "ui/progress_box.hpp"
#include "ui/scrolling_text.hpp"

#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace sphaira::ui::menu::install {

struct Menu;

struct Transport {
    explicit Transport(Menu& menu) : m_menu{menu} {}
    virtual ~Transport() = default;

    virtual void Update() = 0;
    virtual void UpdateConnection() = 0;
    virtual void OnCancelActiveJob() = 0;
    virtual bool TryLeave() = 0;
    virtual bool CanDismiss() const { return true; }

protected:
    auto GetToken() const { return m_stop_source.get_token(); }

    auto UpdateUsbStatus() -> std::string;

    Menu& m_menu;
    std::stop_source m_stop_source{};
};

struct Menu final : MenuBase {
    explicit Menu(u32 flags);
    ~Menu() override;

    auto GetShortTitle() const -> const char* override { return "Install"; }
    void Update(Controller* controller, TouchInfo* touch) override;
    void UpdateBackground() override;
    void Draw(NVGcontext* vg, Theme* theme) override;

    void SetStatus(std::string text);
    void SetIdleText(std::string text);
    void SetBatchProgress(size_t current, size_t total);
    void ClearBatchProgress();

    // Launches callback inside an off-stack ProgressBox worker thread.
    // Must only be called when no job is currently active.
    void StartJob(const std::string& name, ProgressBoxCallback callback, std::function<void(Result)> on_done = nullptr);
    void CancelActiveJob();

private:
    struct LogEntry {
        const char* method{};
        std::string name{};
        std::string detail{};
        Result rc{};
    };

    bool IsJobActive() const { return m_active_box != nullptr; }
    void SelectTab(size_t index);
    void DrawTabs(NVGcontext* vg, Theme* theme);
    void PollActiveJob();
    void DrawStatusCard(NVGcontext* vg, Theme* theme, const Vec4& panel);
    void DrawLogPanel(NVGcontext* vg, Theme* theme, const Vec4& panel);
    void SetIndex(s64 index);
    void RefreshActions();

private:
    std::unique_ptr<Transport> m_transport{};
    size_t m_tab{};
    TimeStamp m_poll_ts{};
    std::string m_status{};
    std::string m_idle_text{};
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
