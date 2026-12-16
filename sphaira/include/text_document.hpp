#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sphaira {

// the text of a file, its lines wrapped to rows, and its edits. lines point into
// the text as it was loaded, an edit only stores the lines that it changes.
struct TextDocument final {
    // the width of a character.
    using Advance = std::function<float(std::uint32_t codepoint)>;

    // a part of a line that fits the width, ends where the next one starts.
    struct Row {
        std::uint32_t line;
        std::uint32_t offset;
    };

    struct Match {
        std::uint32_t line;
        std::uint32_t offset;
    };

    static constexpr std::size_t MAX_MATCHES = 100'000;

    explicit TextDocument(std::string&& text);

    TextDocument(const TextDocument&) = delete;
    void operator=(const TextDocument&) = delete;

    auto GetLineCount() const -> std::size_t { return m_lines.size(); }
    auto GetLine(std::size_t line) const -> std::string_view { return m_lines[line]; }
    // the whole text, with the line breaks that the file had.
    auto GetText() const -> std::string;

    // replaces count lines with others, either can be none. one line is kept.
    void Replace(std::size_t line, std::size_t count, const std::vector<std::string>& with);
    // false if there is nothing left, line is the first one that changed.
    auto Undo(std::size_t& line) -> bool;
    auto Redo(std::size_t& line) -> bool;

    auto IsModified() const -> bool { return m_state != m_saved_state; }
    void SetSaved() { m_saved_state = m_state; }

    // splits the lines to rows again after every change.
    void SetWrap(float width, const Advance& advance);
    auto GetRowCount() const -> std::size_t { return m_rows.size(); }
    auto GetRow(std::size_t row) const -> Row { return m_rows[row]; }
    // the offset in the line where the row ends.
    auto GetRowEnd(std::size_t row) const -> std::size_t;
    auto FindRow(std::size_t line, std::size_t offset = 0) const -> std::size_t;
    // what to draw for a part of a line, tabs and what has no shape replaced.
    static auto GetVisible(std::string_view text) -> std::string;

    // case does not matter for a to z. an empty text clears the matches.
    void Search(const std::string& text);
    auto GetSearch() const -> const std::string& { return m_search; }
    auto GetMatches() const -> const std::vector<Match>& { return m_matches; }

private:
    struct Edit {
        std::size_t line;
        std::vector<std::string_view> before;
        std::vector<std::string_view> after;
        std::uint64_t state_before;
        std::uint64_t state_after;
    };

    void Apply(std::size_t line, std::size_t count, const std::vector<std::string_view>& with);
    void Wrap();
    auto GetAdvance(std::uint32_t codepoint) -> float;

private:
    const std::string m_text;
    // the lines that were added, which stay for the undo.
    std::deque<std::string> m_added{};
    std::vector<std::string_view> m_lines{};
    const char* m_line_break{"\n"};

    std::deque<Edit> m_undo{};
    std::vector<Edit> m_redo{};
    std::uint64_t m_state{};
    std::uint64_t m_next_state{1};
    std::uint64_t m_saved_state{};

    std::vector<Row> m_rows{};
    float m_width{};
    Advance m_advance{};
    float m_ascii_advance[128]{};
    std::unordered_map<std::uint32_t, float> m_advance_cache{};

    std::string m_search{};
    std::vector<Match> m_matches{};
};

} // namespace sphaira
