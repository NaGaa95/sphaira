#include "text_document.hpp"

#include <algorithm>

namespace sphaira {
namespace {

constexpr std::size_t UNDO_LIMIT = 256;
constexpr int TAB_SPACES = 4;
constexpr std::uint32_t BYTE_ORDER_MARK = 0xFEFF;
// from here on (cjk) a line can be split between any two characters.
constexpr std::uint32_t FIRST_WIDE = 0x2E80;

struct Codepoint {
    std::uint32_t value;
    std::uint32_t size;
};

// '?' for a byte that isn't utf-8.
auto Decode(std::string_view text, std::size_t offset) -> Codepoint {
    const auto at = [&](std::size_t i) -> std::uint32_t {
        return offset + i < text.size() ? static_cast<unsigned char>(text[offset + i]) : 0;
    };

    const auto c = at(0);
    if (c < 0x80) {
        return {c, 1};
    }

    const std::uint32_t size = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 && c < 0xF0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (!size) {
        return {'?', 1};
    }

    auto value = c & (0xFFu >> (size + 1));
    for (std::uint32_t i = 1; i < size; i++) {
        if ((at(i) & 0xC0) != 0x80) {
            return {'?', 1};
        }
        value = (value << 6) | (at(i) & 0x3F);
    }
    return {value, size};
}

auto ToLower(char c) -> char {
    return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c;
}

} // namespace

TextDocument::TextDocument(std::string&& text) : m_text{std::move(text)} {
    const std::string_view view{m_text};
    const auto count = std::ranges::count(view, '\n');
    std::ptrdiff_t crlf_count{};
    for (auto i = view.find("\r\n"); i != view.npos; i = view.find("\r\n", i + 2)) {
        crlf_count++;
    }
    // if they are mixed the \r stays in its line, so that it is saved as it was.
    const auto is_crlf = count && crlf_count == count;
    if (is_crlf) {
        m_line_break = "\r\n";
    }

    m_lines.reserve(count + 1);
    std::size_t start{};
    while (true) {
        const auto end = view.find('\n', start);
        auto line = view.substr(start, end == view.npos ? view.npos : end - start);
        if (is_crlf && end != view.npos) {
            line.remove_suffix(1);
        }
        m_lines.emplace_back(line);
        if (end == view.npos) {
            break;
        }
        start = end + 1;
    }
}

auto TextDocument::GetText() const -> std::string {
    const std::string_view line_break{m_line_break};
    std::size_t size{};
    for (const auto& line : m_lines) {
        size += line.size() + line_break.size();
    }

    std::string out;
    out.reserve(size);
    for (std::size_t i = 0; i < m_lines.size(); i++) {
        if (i) {
            out += line_break;
        }
        out += m_lines[i];
    }
    return out;
}

void TextDocument::Replace(std::size_t line, std::size_t count, const std::vector<std::string>& with) {
    Edit edit{};
    edit.line = line;
    edit.before.assign(m_lines.begin() + line, m_lines.begin() + line + count);
    for (const auto& e : with) {
        edit.after.emplace_back(m_added.emplace_back(e));
    }
    if (edit.after.empty() && count == m_lines.size()) {
        edit.after.emplace_back();
    }
    edit.state_before = m_state;
    edit.state_after = m_state = m_next_state++;

    Apply(line, count, edit.after);
    m_redo.clear();
    m_undo.emplace_back(std::move(edit));
    if (m_undo.size() > UNDO_LIMIT) {
        m_undo.pop_front();
    }
}

auto TextDocument::Undo(std::size_t& line) -> bool {
    if (m_undo.empty()) {
        return false;
    }

    auto edit = std::move(m_undo.back());
    m_undo.pop_back();
    m_state = edit.state_before;
    line = edit.line;
    Apply(edit.line, edit.after.size(), edit.before);
    m_redo.emplace_back(std::move(edit));
    return true;
}

auto TextDocument::Redo(std::size_t& line) -> bool {
    if (m_redo.empty()) {
        return false;
    }

    auto edit = std::move(m_redo.back());
    m_redo.pop_back();
    m_state = edit.state_after;
    line = edit.line;
    Apply(edit.line, edit.before.size(), edit.after);
    m_undo.emplace_back(std::move(edit));
    return true;
}

void TextDocument::Apply(std::size_t line, std::size_t count, const std::vector<std::string_view>& with) {
    const auto begin = m_lines.begin() + line;
    const auto same = std::min(count, with.size());
    std::copy_n(with.begin(), same, begin);
    if (count > same) {
        m_lines.erase(begin + same, begin + count);
    } else {
        m_lines.insert(begin + same, with.begin() + same, with.end());
    }

    Wrap();
    Search(m_search);
}

void TextDocument::SetWrap(float width, const Advance& advance) {
    m_width = width;
    m_advance = advance;
    m_advance_cache.clear();
    for (std::uint32_t i = 0; i < std::size(m_ascii_advance); i++) {
        m_ascii_advance[i] = advance(i < ' ' || i == 0x7F ? ' ' : i);
    }
    m_ascii_advance[static_cast<int>('\t')] = m_ascii_advance[static_cast<int>(' ')] * TAB_SPACES;
    Wrap();
}

auto TextDocument::GetAdvance(std::uint32_t codepoint) -> float {
    if (codepoint < std::size(m_ascii_advance)) {
        return m_ascii_advance[codepoint];
    }
    if (codepoint == BYTE_ORDER_MARK) {
        return 0.f;
    }
    const auto [it, is_new] = m_advance_cache.try_emplace(codepoint);
    if (is_new) {
        it->second = m_advance(codepoint);
    }
    return it->second;
}

void TextDocument::Wrap() {
    if (!m_advance) {
        return;
    }

    m_rows.clear();
    m_rows.reserve(m_lines.size());
    for (std::uint32_t line = 0; line < m_lines.size(); line++) {
        const auto text = m_lines[line];
        m_rows.emplace_back(line, 0);

        // where the row can be split, and how wide it is up to there.
        std::size_t start{}, split{};
        float x{}, split_x{};
        for (std::size_t i = 0; i < text.size();) {
            const auto c = Decode(text, i);
            const auto advance = GetAdvance(c.value);

            while (x + advance > m_width && i > start) {
                if (split <= start) {
                    split = i;
                    split_x = x;
                }
                start = split;
                x -= split_x;
                m_rows.emplace_back(line, static_cast<std::uint32_t>(start));
            }

            i += c.size;
            x += advance;
            if (c.value == ' ' || c.value == '\t' || c.value >= FIRST_WIDE) {
                split = i;
                split_x = x;
            }
        }
    }
}

auto TextDocument::GetRowEnd(std::size_t row) const -> std::size_t {
    const auto line = m_rows[row].line;
    if (row + 1 < m_rows.size() && m_rows[row + 1].line == line) {
        return m_rows[row + 1].offset;
    }
    return m_lines[line].size();
}

auto TextDocument::FindRow(std::size_t line, std::size_t offset) const -> std::size_t {
    // the first row past it.
    const auto it = std::ranges::upper_bound(m_rows, std::pair{line, offset}, {}, [](const Row& e) {
        return std::pair<std::size_t, std::size_t>{e.line, e.offset};
    });
    return it == m_rows.begin() ? 0 : it - m_rows.begin() - 1;
}

auto TextDocument::GetVisible(std::string_view text) -> std::string {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const auto c = Decode(text, i);
        if (c.value == '\t') {
            out.append(TAB_SPACES, ' ');
        } else if (c.value < ' ' || c.value == 0x7F) {
            out += ' ';
        } else if (c.value < 0x80) {
            out += static_cast<char>(c.value);
        } else if (c.value != BYTE_ORDER_MARK) {
            out += text.substr(i, c.size);
        }
        i += c.size;
    }
    return out;
}

void TextDocument::Search(const std::string& text) {
    m_search = text;
    m_matches.clear();
    if (text.empty()) {
        return;
    }

    std::string lower{text};
    std::ranges::transform(lower, lower.begin(), ToLower);
    for (std::uint32_t line = 0; line < m_lines.size(); line++) {
        const auto view = m_lines[line];
        if (view.size() < lower.size()) {
            continue;
        }
        const auto last = view.size() - lower.size();
        for (std::size_t i = 0; i <= last; i++) {
            if (ToLower(view[i]) != lower[0]) {
                continue;
            }
            std::size_t j = 1;
            while (j < lower.size() && ToLower(view[i + j]) == lower[j]) {
                j++;
            }
            if (j == lower.size()) {
                m_matches.emplace_back(line, static_cast<std::uint32_t>(i));
                if (m_matches.size() == MAX_MATCHES) {
                    return;
                }
                i += lower.size() - 1;
            }
        }
    }
}

} // namespace sphaira
