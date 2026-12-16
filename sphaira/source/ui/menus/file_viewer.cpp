#include "ui/menus/file_viewer.hpp"

#include "app.hpp"
#include "defines.hpp"
#include "i18n.hpp"
#include "log.hpp"
#include "swkbd.hpp"
#include "ui/error_box.hpp"
#include "ui/nvg_util.hpp"
#include "ui/option_box.hpp"
#include "ui/popup_list.hpp"
#include "ui/progress_box.hpp"

#include <algorithm>
#include <span>

namespace sphaira::ui::menu::fileview {
namespace {

constexpr s64 READ_SIZE = 1024 * 1024;
// a file with more of them takes too long to draw, and a lot of memory.
constexpr s64 MAX_LINES = 500'000;
// the most characters that the keyboard takes, it cuts what is past it.
constexpr s64 MAX_KEYBOARD_LENGTH = 500;

// layout of the text list.
constexpr float LIST_X = 50.f;
constexpr float LIST_Y = 96.f;
constexpr float LIST_W = 1180.f;
constexpr float ROW_H = 30.f;
constexpr s64 PAGE_ROWS = 17;
constexpr float LIST_H = ROW_H * static_cast<float>(PAGE_ROWS);
constexpr float SCROLLBAR_X = LIST_X + LIST_W + 4.f;

// a row is a right aligned line number, a separator, then the text itself.
constexpr float GUTTER_W = 66.f;
constexpr float NUMBER_RIGHT = GUTTER_W - 12.f;
constexpr float SEPARATOR_X = GUTTER_W - 6.f;
constexpr float TEXT_X = GUTTER_W;
constexpr float TEXT_PAD_RIGHT = 10.f;

constexpr float FONT_SIZE = 20.f;
constexpr float NUMBER_SIZE = 17.f;

constexpr float TEXT_W = LIST_W - TEXT_X - TEXT_PAD_RIGHT;

// pbox can be null.
Result ReadText(ProgressBox* pbox, fs::Fs* fs, const fs::FsPath& path, std::string& out) {
    fs::File file;
    R_TRY(fs->OpenFile(path, FsOpenMode_Read, &file));
    s64 size;
    R_TRY(file.GetSize(&size));
    R_UNLESS(size <= MAX_FILE_SIZE, Result_TextFileTooLarge);

    // until the end rather than the size, which some mounts don't know.
    while (!fs->IsNative() || std::ssize(out) < size) {
        if (pbox) {
            R_TRY(pbox->ShouldExitResult());
            if (size > 0) {
                pbox->UpdateTransfer(out.size(), size);
            }
        }

        const auto offset = out.size();
        out.resize(offset + READ_SIZE);
        u64 bytes_read;
        R_TRY(file.Read(offset, out.data() + offset, READ_SIZE, FsReadOption_None, &bytes_read));
        out.resize(offset + bytes_read);
        R_UNLESS(std::ssize(out) <= MAX_FILE_SIZE, Result_TextFileTooLarge);
        if (!bytes_read) {
            break;
        }
    }

    R_UNLESS(std::ssize(out) >= size, Result_FsStdioFailedToRead);
    R_UNLESS(std::ranges::count(out, '\n') < MAX_LINES, Result_TextFileTooLarge);
    R_SUCCEED();
}

Result WriteAndCheck(fs::Fs* fs, const fs::FsPath& path, std::span<const u8> bytes) {
    R_TRY(fs->write_entire_file(path, bytes));
    if (!fs->IsNative()) {
        // network mounts send the end of it when it is closed, without an error.
        std::vector<u8> written;
        R_TRY(fs->read_entire_file(path, written));
        R_UNLESS(std::ranges::equal(written, bytes), Result_FsStdioFailedToWrite);
    }
    R_SUCCEED();
}

// the file is only replaced once all of the text is written.
Result WriteText(fs::Fs* fs, const fs::FsPath& path, const std::string& text) {
    const auto bytes = std::span{reinterpret_cast<const u8*>(text.data()), text.size()};
    const auto new_path = path + ".sphaira-new";
    const auto old_path = path + ".sphaira-old";

    fs->DeleteFile(new_path);
    if (const auto rc = WriteAndCheck(fs, new_path, bytes); R_FAILED(rc)) {
        fs->DeleteFile(new_path);
        R_THROW(rc);
    }

    fs->DeleteFile(old_path);
    if (R_FAILED(fs->RenameFile(path, old_path))) {
        // not every mount can rename. if this fails, the new file has the text.
        R_TRY(WriteAndCheck(fs, path, bytes));
        fs->DeleteFile(new_path);
        R_SUCCEED();
    }

    if (const auto rc = fs->RenameFile(new_path, path); R_FAILED(rc)) {
        if (R_SUCCEEDED(fs->RenameFile(old_path, path))) {
            fs->DeleteFile(new_path);
        }
        R_THROW(rc);
    }
    fs->DeleteFile(old_path);
    R_SUCCEED();
}

auto GetAdvance(u32 codepoint) -> float {
    char text[5]{};
    if (encode_utf8(reinterpret_cast<u8*>(text), codepoint) <= 0) {
        return 0.f;
    }

    auto vg = App::GetVg();
    nvgFontSize(vg, FONT_SIZE);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    return nvgTextBounds(vg, 0.f, 0.f, text, nullptr, nullptr);
}

// false if the keyboard would change more of the line than what is typed.
auto FitsKeyboard(const std::string& line) -> bool {
    s64 length{};
    for (size_t i = 0; i < line.size();) {
        u32 codepoint{};
        const auto size = decode_utf8(&codepoint, reinterpret_cast<const u8*>(line.c_str()) + i);
        if (size <= 0 || !codepoint) {
            return false;
        }
        i += size;
        // in utf-16.
        length += codepoint >= 0x10000 ? 2 : 1;
    }
    return length <= MAX_KEYBOARD_LENGTH;
}

} // namespace

void Open(fs::Fs* fs, const fs::FsPath& path) {
    const auto text = std::make_shared<std::string>();
    const auto done = [fs, path, text](Result rc) {
        if (R_SUCCEEDED(rc)) {
            App::Push<Menu>(fs, path, std::move(*text));
        } else if (rc == Result_TextFileTooLarge) {
            App::Push<ErrorBox>(rc, "This file is too large to open as text"_i18n);
        } else if (rc != Result_TransferCancelled) {
            App::PushErrorBox(rc, "Failed to open the file"_i18n);
        }
    };

    if (fs->IsNative()) {
        done(ReadText(nullptr, fs, path, *text));
    } else {
        App::Push<ProgressBox>(0, "Loading"_i18n, path.toString(), [fs, path, text](auto pbox) -> Result {
            return ReadText(pbox, fs, path, *text);
        }, done);
    }
}

Menu::Menu(fs::Fs* fs, const fs::FsPath& path, std::string&& text)
: MenuBase{path, MenuFlag_None}
, m_fs{fs}
, m_path{path}
, m_doc{std::move(text)} {
    SetActions(
        std::make_pair(Button::A, Action{"Edit"_i18n, [this](){ EditLine(); }}),
        std::make_pair(Button::X, Action{"Line actions"_i18n, [this](){ ShowLineActions(); }}),
        std::make_pair(Button::Y, Action{"Search"_i18n, [this](){ Search(); }}),
        std::make_pair(Button::B, Action{"Back"_i18n, [this](){ Exit(); }})
    );

    m_doc.SetWrap(TEXT_W, GetAdvance);

    const Vec4 list_pos{LIST_X, LIST_Y, LIST_W, LIST_H};
    const Vec4 item_pos{LIST_X, LIST_Y, LIST_W, ROW_H};
    m_list = std::make_unique<List>(1, PAGE_ROWS, list_pos, item_pos, Vec2{0.f, 0.f});
    m_list->SetScrollBarPos(SCROLLBAR_X, LIST_Y, LIST_H);
    UpdateStatus();
}

void Menu::Update(Controller* controller, TouchInfo* touch) {
    MenuBase::Update(controller, touch);

    m_list->OnUpdate(controller, touch, m_index, m_doc.GetRowCount(), [this](bool touched, s64 index){
        m_index = index;
        if (touched) {
            FireAction(Button::A);
        }
        UpdateStatus();
    });
}

void Menu::Draw(NVGcontext* vg, Theme* theme) {
    MenuBase::Draw(vg, theme);

    const auto current_line = GetCurrentLine();
    const auto& matches = m_doc.GetMatches();

    m_list->Draw(vg, theme, m_doc.GetRowCount(), [&](auto* vg, auto* theme, const Vec4& pos, s64 index){
        const auto row = m_doc.GetRow(index);
        const auto line = m_doc.GetLine(row.line);
        const auto end = m_doc.GetRowEnd(index);
        const bool selected = current_line == row.line;
        const auto colour = theme->GetColour(selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT);

        if (selected) {
            gfx::drawRect(vg, pos, theme->GetColour(ThemeEntryID_GRID));
        } else if (end == line.size()) {
            gfx::drawRect(vg, pos.x, pos.y + pos.h, pos.w, 1.f, theme->GetColour(ThemeEntryID_LINE_SEPARATOR));
        }
        if (m_index == index) {
            gfx::drawRect(vg, pos.x, pos.y, 3.f, pos.h, colour);
        }

        // the rows that a long line goes on with have no number.
        if (!row.offset) {
            gfx::drawTextArgs(vg, pos.x + NUMBER_RIGHT, pos.y + pos.h / 2.f, NUMBER_SIZE,
                NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE, selected ? colour : theme->GetColour(ThemeEntryID_TEXT_INFO), "%u", row.line + 1);
        }
        gfx::drawRect(vg, pos.x + SEPARATOR_X, pos.y + 6.f, 1.f, pos.h - 12.f,
            theme->GetColour(ThemeEntryID_LINE_SEPARATOR));

        // the matches of this row, one can start in the row before it.
        const auto get_x = [&](std::size_t offset) {
            const auto text = TextDocument::GetVisible(line.substr(row.offset, offset - row.offset));
            nvgFontSize(vg, FONT_SIZE);
            nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            return pos.x + TEXT_X + (text.empty() ? 0.f : nvgTextBounds(vg, 0.f, 0.f, text.c_str(), nullptr, nullptr));
        };
        const auto length = m_doc.GetSearch().size();
        auto match = std::ranges::partition_point(matches, [&](const auto& e) {
            return e.line < row.line || (e.line == row.line && e.offset + length <= row.offset);
        });
        for (; match != matches.end() && match->line == row.line && match->offset < end; match++) {
            const auto x = get_x(std::max(match->offset, row.offset));
            const auto x_end = get_x(std::min<std::size_t>(match->offset + length, end));
            auto match_colour = theme->GetColour(ThemeEntryID_HIGHLIGHT_1);
            match_colour.a = match - matches.begin() == m_match ? 0.6f : 0.25f;
            gfx::drawRect(vg, x, pos.y + 3.f, x_end - x, pos.h - 6.f, match_colour, 3.f);
        }

        const auto text = TextDocument::GetVisible(line.substr(row.offset, end - row.offset));
        if (!text.empty()) {
            gfx::drawText(vg, pos.x + TEXT_X, pos.y + pos.h / 2.f, FONT_SIZE, colour, text.c_str(), NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
        }
    });
}

void Menu::OnFocusGained() {
    MenuBase::OnFocusGained();
    UpdateStatus();
}

auto Menu::GetCurrentLine() const -> s64 {
    return m_doc.GetRow(m_index).line;
}

void Menu::SetCursor(s64 line, s64 offset) {
    m_index = m_doc.FindRow(std::clamp<s64>(line, 0, m_doc.GetLineCount() - 1), offset);

    const s64 last_start = std::max<s64>(0, m_doc.GetRowCount() - PAGE_ROWS);
    auto start = static_cast<s64>(m_list->GetYoff() / m_list->GetMaxY());
    if (m_index < start || m_index >= start + PAGE_ROWS) {
        start = std::max<s64>(0, m_index - 4);
    }
    m_list->SetYoff(std::min(start, last_start) * m_list->GetMaxY());
    UpdateStatus();
}

void Menu::EditLine() {
    const auto line = GetCurrentLine();
    const std::string input{m_doc.GetLine(line)};
    if (!FitsKeyboard(input)) {
        App::Notify("The keyboard can't edit this line"_i18n);
        return;
    }

    std::string output;
    const auto title = i18n::Reorder("Edit Line ", std::to_string(line + 1));
    if (R_SUCCEEDED(swkbd::ShowText(output, title.c_str(), "Edit"_i18n.c_str(),
            input.c_str(), 0, MAX_KEYBOARD_LENGTH)) && output != input) {
        m_doc.Replace(line, 1, {output});
        SetCursor(line);
    }
}

void Menu::ShowLineActions() {
    const PopupList::Items actions{
        "New line"_i18n,
        "Delete line"_i18n,
        "Join with next line"_i18n,
        "Go to line..."_i18n,
        "Undo"_i18n,
        "Redo"_i18n,
        "Save All"_i18n,
    };
    App::Push<PopupList>("Line actions"_i18n, actions, [this](auto index){
        if (!index) {
            return;
        }
        switch (*index) {
            case 0: InsertLine(); break;
            case 1: DeleteLine(); break;
            case 2: JoinLine(); break;
            case 3: GoToLine(); break;
            case 4: Undo(); break;
            case 5: Redo(); break;
            case 6: Save(); break;
        }
    });
}

void Menu::InsertLine() {
    const auto line = GetCurrentLine() + 1;
    std::string output;
    const auto title = i18n::Reorder("Edit Line ", std::to_string(line + 1));
    if (R_FAILED(swkbd::ShowText(output, title.c_str(), "New line"_i18n.c_str(),
            nullptr, 0, MAX_KEYBOARD_LENGTH))) {
        return;
    }

    m_doc.Replace(line, 0, {output});
    SetCursor(line);
}

void Menu::DeleteLine() {
    const auto line = GetCurrentLine();
    m_doc.Replace(line, 1, {});
    SetCursor(line);
}

void Menu::JoinLine() {
    const auto line = GetCurrentLine();
    if (line + 1 >= static_cast<s64>(m_doc.GetLineCount())) {
        App::Notify("No next line to join"_i18n);
        return;
    }
    m_doc.Replace(line, 2, {std::string{m_doc.GetLine(line)} + std::string{m_doc.GetLine(line + 1)}});
    SetCursor(line);
}

void Menu::GoToLine() {
    s64 line = GetCurrentLine() + 1;
    const auto initial = std::to_string(line);
    if (R_SUCCEEDED(swkbd::ShowNumPad(line, "Go to line..."_i18n.c_str(),
            "Line:"_i18n.c_str(), initial.c_str(), 1, 8))) {
        SetCursor(line - 1);
    }
}

void Menu::Undo() {
    std::size_t line;
    if (!m_doc.Undo(line)) {
        App::Notify("Nothing to undo"_i18n);
        return;
    }
    SetCursor(line);
}

void Menu::Redo() {
    std::size_t line;
    if (!m_doc.Redo(line)) {
        App::Notify("Nothing to redo"_i18n);
        return;
    }
    SetCursor(line);
}

void Menu::Save() {
    if (!m_doc.IsModified()) {
        App::Notify("No changes to save"_i18n);
        return;
    }

    if (const auto rc = WriteText(m_fs, m_path, m_doc.GetText()); R_FAILED(rc)) {
        log_write("[TEXT] failed to save %s: 0x%X\n", m_path.s, R_VALUE(rc));
        App::Notify("Save failed!"_i18n);
        return;
    }

    m_doc.SetSaved();
    UpdateStatus();
    App::Notify("Saved successfully."_i18n);
}

void Menu::Exit() {
    if (!m_doc.IsModified()) {
        SetPop();
        return;
    }

    App::Push<OptionBox>(
        "Unsaved changes. Exit without saving?"_i18n,
        "Keep Editing"_i18n,
        "Discard"_i18n,
        0,
        [this](auto index){
            if (index && *index == 1) {
                SetPop();
            }
        }
    );
}

void Menu::Search() {
    std::string output;
    if (R_FAILED(swkbd::ShowText(output, "Search"_i18n.c_str(), "Search"_i18n.c_str(),
            m_doc.GetSearch().c_str(), 0, MAX_KEYBOARD_LENGTH))) {
        return;
    }

    m_doc.Search(output);
    UpdateSearchActions();
    if (!output.empty() && m_doc.GetMatches().empty()) {
        App::Notify("No results"_i18n);
    }

    // the first one from here on.
    const auto& matches = m_doc.GetMatches();
    const auto row = m_doc.GetRow(m_index);
    const auto it = std::ranges::partition_point(matches, [&row](const auto& e) {
        return e.line < row.line || (e.line == row.line && e.offset < row.offset);
    });
    m_match = it - matches.begin();
    GoToMatch(0);
}

void Menu::GoToMatch(s64 step) {
    const auto& matches = m_doc.GetMatches();
    if (matches.empty()) {
        UpdateStatus();
        return;
    }

    // an edit can have removed some of them. goes on from the other end.
    const auto count = std::ssize(matches);
    m_match = (m_match + step + count) % count;
    SetCursor(matches[m_match].line, matches[m_match].offset);
}

void Menu::UpdateSearchActions() {
    if (m_doc.GetSearch().empty()) {
        RemoveAction(Button::L);
        RemoveAction(Button::R);
    } else {
        SetActions(
            std::make_pair(Button::L, Action{"Previous"_i18n, [this](){ GoToMatch(-1); }}),
            std::make_pair(Button::R, Action{"Next"_i18n, [this](){ GoToMatch(1); }})
        );
    }
}

void Menu::UpdateStatus() {
    SetTitleSubHeading("Line: "_i18n + std::to_string(GetCurrentLine() + 1) + " / " + std::to_string(m_doc.GetLineCount()));

    if (const auto& search = m_doc.GetSearch(); !search.empty()) {
        const auto count = m_doc.GetMatches().size();
        const auto current = count ? std::min<std::size_t>(m_match, count - 1) + 1 : 0;
        SetSubHeading("\"" + search + "\": " + std::to_string(current) + " / " + std::to_string(count) +
            (count == TextDocument::MAX_MATCHES ? "+" : ""));
    } else {
        SetSubHeading(m_doc.IsModified() ? "Modified - use Line actions to save"_i18n : "UTF-8 text editor"_i18n);
    }
}

} // namespace sphaira::ui::menu::fileview
