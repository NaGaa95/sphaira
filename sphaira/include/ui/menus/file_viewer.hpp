#pragma once

#include "ui/menus/menu_base.hpp"
#include "ui/list.hpp"
#include "text_document.hpp"
#include "fs.hpp"

#include <memory>

namespace sphaira::ui::menu::fileview {

constexpr s64 MAX_FILE_SIZE = 1024 * 1024 * 8;

// reads the file and opens it, or shows why it could not be.
void Open(fs::Fs* fs, const fs::FsPath& path);

struct Menu final : MenuBase {
    Menu(fs::Fs* fs, const fs::FsPath& path, std::string&& text);

    auto GetShortTitle() const -> const char* override { return "File"; };
    void Update(Controller* controller, TouchInfo* touch) override;
    void Draw(NVGcontext* vg, Theme* theme) override;
    void OnFocusGained() override;

private:
    void EditLine();
    void ShowLineActions();
    void InsertLine();
    void DeleteLine();
    void JoinLine();
    void GoToLine();
    void Undo();
    void Redo();
    void Save();
    void Exit();
    void Search();
    // the next match if step is 1, the previous one if it is -1.
    void GoToMatch(s64 step);
    void UpdateSearchActions();
    void UpdateStatus();
    auto GetCurrentLine() const -> s64;
    void SetCursor(s64 line, s64 offset = 0);

private:
    fs::Fs* const m_fs;
    const fs::FsPath m_path;
    TextDocument m_doc;
    std::unique_ptr<List> m_list;
    // of the rows, a long line has more than one.
    s64 m_index{};
    s64 m_match{};
};

} // namespace sphaira::ui::menu::fileview
