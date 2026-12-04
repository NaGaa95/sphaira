#include "app.hpp"
#include "log.hpp"
#include "fs.hpp"

#include "ui/menus/homebrew.hpp"
#include "ui/menus/game_menu.hpp"
#include "ui/forwarder_editor.hpp"
#include "ui/menus/filebrowser.hpp"
#include "ui/menus/file_picker.hpp"

#include "ui/sidebar.hpp"
#include "ui/popup_list.hpp"
#include "ui/error_box.hpp"
#include "ui/option_box.hpp"
#include "ui/progress_box.hpp"
#include "ui/nvg_util.hpp"

#include "utils/devoptab.hpp"
#include "utils/profile.hpp"
#include "utils/core.hpp"

#include "owo.hpp"
#include "defines.hpp"
#include "i18n.hpp"
#include "image.hpp"

#include <minIni.h>
#include <yyjson.h>
#include <stb_image.h>
#include <array>
#include <utility>
#include <algorithm>
#include <charconv>
#include <optional>

namespace sphaira::ui::menu::homebrew {
namespace {

constexpr int PREVIEW_LAYOUT = grid::LayoutType_GridDetail + 1;
constexpr Vec4 PREVIEW_ICON{835.f, 110.f, 360.f, 360.f};

void FitTileName(NVGcontext* vg, std::string& name, float width, float font_size) {
    nvgFontSize(vg, font_size);
    if (nvgTextBounds(vg, 0.f, 0.f, name.c_str(), nullptr, nullptr) <= width) {
        return;
    }

    constexpr char suffix[] = "...";
    const auto available = width - nvgTextBounds(vg, 0.f, 0.f, suffix, nullptr, nullptr);
    const auto* start = name.c_str();
    auto* end = start + name.size();
    do {
        // Move back by one complete UTF-8 character.
        do {
            --end;
        } while (end > start && (static_cast<unsigned char>(*end) & 0xC0) == 0x80);
    } while (end > start && nvgTextBounds(vg, 0.f, 0.f, start, end, nullptr) > available);

    name.resize(end - start);
    name += suffix;
}

auto PreviewList() -> std::unique_ptr<List> {
    constexpr Vec4 list_bounds{63.f, 107.f, 685.f, 508.f};
    constexpr Vec4 first_tile{72.f, 115.f, 124.f, 154.f};
    constexpr Vec2 spacing{10.f, 10.f};
    auto list = std::make_unique<List>(5, 15, list_bounds, first_tile, spacing);
    list->SetScrollBarPos(758.f, 115.f, 482.f);
    return list;
}

auto PreviewTileIcon(const Vec4& v) -> Vec4 {
    return {v.x + 6.f, v.y + 6.f, v.w - 12.f, v.w - 12.f};
}

void DrawPreviewTileLabel(NVGcontext* vg, Theme* theme, const Vec4& v, bool selected, std::string name) {
    const auto icon = PreviewTileIcon(v);
    const auto text_id = selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT;
    nvgSave(vg);
    nvgIntersectScissor(vg, v.x + 5.f, v.y, v.w - 10.f, v.h);
    constexpr float name_size = 16.f;
    FitTileName(vg, name, v.w - 14.f, name_size);
    gfx::drawText(vg, v.x + v.w / 2.f, icon.y + icon.h + 8.f, name_size,
        theme->GetColour(text_id), name.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
    nvgRestore(vg);
}

auto DrawPreviewTile(NVGcontext* vg, Theme* theme, const Vec4& v, bool selected, int image, std::string name) -> Vec4 {
    const auto icon = PreviewTileIcon(v);
    gfx::drawImage(vg, icon, image > 0 ? image : App::GetDefaultImage(), 5);
    DrawPreviewTileLabel(vg, theme, v, selected, std::move(name));
    return icon;
}

void DrawPreviewText(NVGcontext* vg, Theme* theme, const char* name, const char* author, const char* version, float name_size = 28.f) {
    constexpr auto preview = PREVIEW_ICON;
    constexpr float text_top = preview.y + preview.h + 16.f;
    nvgSave(vg);
    nvgIntersectScissor(vg, preview.x, text_top - 4.f, preview.w, 632.f - (text_top - 4.f));
    nvgTextLineHeight(vg, 1.15f);
    float text_y = text_top;
    const auto draw_detail = [&](const char* text, float size, NVGcolor colour, float gap) {
        if (!text || !*text) {
            return;
        }

        gfx::drawTextBox(vg, preview.x, text_y, size, preview.w, colour, text);
        float bounds[4]{};
        nvgTextBoxBounds(vg, preview.x, text_y, preview.w, text, nullptr, bounds);
        text_y = bounds[3] + gap;
    };
    draw_detail(name, name_size, theme->GetColour(ThemeEntryID_TEXT), 10.f);
    const auto info_colour = theme->GetColour(ThemeEntryID_TEXT_INFO);
    draw_detail(author, 20.f, info_colour, 5.f);
    draw_detail(version, 20.f, info_colour, 0.f);
    nvgRestore(vg);
}

void DrawPreviewDetails(NVGcontext* vg, Theme* theme, int image, const char* name, const char* author, const char* version) {
    gfx::drawImage(vg, PREVIEW_ICON, image > 0 ? image : App::GetDefaultImage(), 8);
    DrawPreviewText(vg, theme, name, author, version);
}

void RevealPreviewItem(List& list, s64 index) {
    const auto row = index / list.GetRow();
    const auto visible_rows = list.GetPage() / list.GetRow();
    const auto first_row = static_cast<s64>(list.GetYoff() / list.GetMaxY());
    if (row < first_row || row >= first_row + visible_rows) {
        const auto offset = std::min(row, std::max<s64>(row - visible_rows + 1, first_row));
        list.SetYoff(offset * list.GetMaxY());
    }
}

auto StepPreviewHorizontally(List& list, const Controller& controller, s64& index, s64 count) -> bool {
    const auto vertical = Button::UP | Button::DOWN | Button::L2 | Button::R2;
    if (count < 2 || controller.GotDown(vertical)) {
        return false;
    }
    if (controller.GotDown(Button::RIGHT)) {
        return index == count - 1
            ? list.ScrollUp(index, count - 1, count) : list.ScrollDown(index, 1, count);
    }
    if (controller.GotDown(Button::LEFT)) {
        return index == 0
            ? list.ScrollDown(index, count - 1, count) : list.ScrollUp(index, 1, count);
    }
    return false;
}

Menu* g_menu{};
std::atomic_bool g_change_signalled{};
constexpr const char* SEARCH_PATHS_INI_SECTION = "homebrew_paths";

auto NormalizeSearchPath(const fs::FsPath& input) -> std::optional<fs::FsPath> {
    const std::string_view path{input};
    if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX) {
        return std::nullopt;
    }

    std::string normalized;
    normalized.reserve(path.size());
    for (const auto c : path) {
        if (c != '/' || normalized.empty() || normalized.back() != '/') {
            normalized.push_back(c);
        }
    }
    while (normalized.size() > 1 && normalized.back() == '/') {
        normalized.pop_back();
    }

    std::string_view components{normalized};
    while (!components.empty()) {
        const auto slash = components.find('/');
        const auto component = components.substr(0, slash);
        if (component == "." || component == "..") {
            return std::nullopt;
        }
        if (slash == std::string_view::npos) {
            break;
        }
        components.remove_prefix(slash + 1);
    }

    return fs::FsPath{normalized};
}

auto LoadSearchPaths() -> std::vector<fs::FsPath> {
    std::vector<fs::FsPath> paths;
    ini_browse([](const mTCHAR* section, const mTCHAR*, const mTCHAR* value, void* user_data) -> int {
        if (std::strcmp(section, SEARCH_PATHS_INI_SECTION) || !value) {
            return 1;
        }

        auto& paths = *static_cast<std::vector<fs::FsPath>*>(user_data);
        const auto path = NormalizeSearchPath(value);
        if (!path || *path == "/" || *path == "/switch") {
            return 1;
        }

        if (std::ranges::none_of(paths, [&path](const auto& entry){ return entry == *path; })) {
            paths.emplace_back(*path);
        }
        return 1;
    }, &paths, App::CONFIG_PATH);
    return paths;
}

auto SaveSearchPaths(const std::vector<fs::FsPath>& paths) -> bool {
    if (!ini_puts(SEARCH_PATHS_INI_SECTION, nullptr, nullptr, App::CONFIG_PATH)) {
        return false;
    }

    for (std::size_t i = 0; i < paths.size(); ++i) {
        const auto key = "path_" + std::to_string(i);
        if (!ini_puts(SEARCH_PATHS_INI_SECTION, key.c_str(), paths[i], App::CONFIG_PATH)) {
            return false;
        }
    }
    return true;
}

void AppendUniqueEntries(std::vector<NroEntry>& entries, std::vector<NroEntry>& scanned) {
    for (auto& entry : scanned) {
        const auto found = std::ranges::any_of(entries, [&entry](const auto& current){
            return current.path == entry.path;
        });
        if (!found) {
            entries.emplace_back(std::move(entry));
        }
    }
}

auto ScanNroCatalog() -> std::vector<NroEntry> {
    std::vector<NroEntry> entries;
    nro_scan("/switch", entries);
    for (const auto& path : LoadSearchPaths()) {
        std::vector<NroEntry> scanned;
        nro_scan_depth(path, scanned, 2);
        AppendUniqueEntries(entries, scanned);
    }
    return entries;
}

auto GenerateStarPath(const fs::FsPath& nro_path) -> fs::FsPath {
    fs::FsPath out{};
    const auto dilem = std::strrchr(nro_path.s, '/');
    std::snprintf(out, sizeof(out), "%.*s.%s.star", int(dilem - nro_path.s + 1), nro_path.s, dilem + 1);
    return out;
}

void FreeEntry(NVGcontext* vg, NroEntry& e) {
    nvgDeleteImage(vg, e.image);
    e.image = 0;
}

} // namespace

void SignalChange() {
    g_change_signalled = true;
}

auto IsSearchPath(const fs::FsPath& path) -> bool {
    const auto normalized = NormalizeSearchPath(path);
    if (!normalized) {
        return false;
    }
    if (*normalized == "/switch") {
        return true;
    }

    const auto paths = LoadSearchPaths();
    return std::ranges::any_of(paths, [&normalized](const auto& entry){ return entry == *normalized; });
}

auto AddSearchPath(const fs::FsPath& path) -> bool {
    const auto normalized = NormalizeSearchPath(path);
    if (!normalized || *normalized == "/" || *normalized == "/switch") {
        return false;
    }

    auto paths = LoadSearchPaths();
    if (std::ranges::any_of(paths, [&normalized](const auto& entry){ return entry == *normalized; })) {
        return false;
    }

    paths.emplace_back(*normalized);
    if (!SaveSearchPaths(paths)) {
        return false;
    }
    SignalChange();
    return true;
}

auto RemoveSearchPath(const fs::FsPath& path) -> bool {
    const auto normalized = NormalizeSearchPath(path);
    if (!normalized) {
        return false;
    }

    auto paths = LoadSearchPaths();
    const auto removed = std::erase_if(paths, [&normalized](const auto& entry){ return entry == *normalized; });
    if (!removed || !SaveSearchPaths(paths)) {
        return false;
    }
    SignalChange();
    return true;
}

auto GetNroEntries() -> std::span<const NroEntry> {
    if (!g_menu) {
        return {};
    }

    return g_menu->GetHomebrewList();
}

Menu::Menu(u32 flags) : grid::Menu{"Homebrew"_i18n, flags} {

    this->SetActions(
        std::make_pair(Button::A, Action{"Launch"_i18n, [this](){
            if (m_entries_current.empty()) {
                return;
            }
            const auto rc = App::CanSetCpuCores()
                ? nro_launch(GetEntry().path, {}, GetEntry().hbini.core_mode)
                : nro_launch(GetEntry().path);
            App::PushErrorBox(rc, "Failed to launch homebrew"_i18n);
        }}),
        std::make_pair(Button::X, Action{"Options"_i18n, [this](){
            DisplayOptions();
        }})
    );

    // Add Back button only when entered via Menus (Not center, righit, left tab).
    if (!(flags & MenuFlag_Tab)) {
        this->SetAction(Button::B, Action{"Back"_i18n, [this](){
            this->SetPop();
        }});
    }

    OnLayoutChange();
}

Menu::Menu(std::string title, std::vector<std::string> paths) : Menu{MenuFlag_None} {
    m_group_paths = std::move(paths);
    SetTitle(title);
    RemoveAction(Button::X);
    OnLayoutChange();
}

Menu::~Menu() {
    if (g_menu == this) {
        g_menu = nullptr;
    }
    FreeEntries();
}

void Menu::Update(Controller* controller, TouchInfo* touch) {
    if (g_change_signalled.exchange(false)) {
        m_dirty = true;
    }

    if (m_dirty) {
        SortAndFindLastFile(true);
    }

    MenuBase::Update(controller, touch);
    m_list->OnUpdate(controller, touch, m_index, m_entries_current.size(), [this](bool touch, auto i) {
        if (touch && m_index == i) {
            FireAction(Button::A);
        } else {
            App::PlaySoundEffect(SoundEffect::Focus);
            SetIndex(i);
        }
    });
}

void Menu::Draw(NVGcontext* vg, Theme* theme) {
    const auto show_abi_warning = platform::ShowsAbiWarning && App::GetApp()->m_show_abi_warning.Get();
    const auto abi_warning = show_abi_warning && !m_entries_current.empty() && GetEntry().HasAbiWarning();
    SetTitleWarning(abi_warning ? "ABI warning: compatibility issues"_i18n : "");
    MenuBase::Draw(vg, theme);

    // max images per frame, in order to not hit io / gpu too hard.
    const int image_load_max = 2;
    int image_load_count = 0;

    const auto layout = m_group_paths ? PREVIEW_LAYOUT : m_layout.Get();
    const auto show_preview = layout == PREVIEW_LAYOUT;
    m_list->Draw(vg, theme, m_entries_current.size(), [this, &image_load_count, show_abi_warning, show_preview, layout](auto* vg, auto* theme, auto v, auto pos) {
        const auto index = m_entries_current[pos];
        auto& e = m_entries[index];

        // lazy load image
        if (image_load_count < image_load_max) {
            if (!e.image && e.icon_size && e.icon_offset) {
                image_load_count++;
                const auto icon = nro_get_icon(e.path, e.icon_size, e.icon_offset);
                TimeStamp ts;
                if (!icon.empty()) {
                    const auto image = ImageLoadIcon(icon);
                    if (!image.data.empty()) {
                        e.image = nvgCreateImageRGBA(vg, image.w, image.h, 0, image.data.data());
                        if (e.image > 0) {
                            log_write("\t[image load] time taken: %.2fs %zums\n", ts.GetSecondsD(), ts.GetMs());
                        }
                    }
                }

                if (e.image <= 0) {
                    e.icon_offset = e.icon_size = 0;
                }
            }
        }


        bool has_star = false;
        if (IsStarEnabled()) {
            if (!e.has_star.has_value()) {
                e.has_star = fs::FsNativeSd().FileExists(GenerateStarPath(e.path));
            }
            has_star = e.has_star.value();
        }

        std::string name;
        if (has_star) {
            name = std::string("\u2605 ") + e.GetName();
        } else {
            name = e.GetName();
        }

        const auto selected = pos == m_index;
        const auto image = e.image > 0 || (e.icon_size && e.icon_offset)
            ? e.image : App::GetDefaultImage();
        Vec4 image_v{};
        if (show_preview) {
            if (selected) {
                gfx::drawRectOutline(vg, theme, 4.f, v);
            } else {
                DrawElement(v, ThemeEntryID_GRID);
            }

            image_v = DrawPreviewTile(vg, theme, v, selected, image, std::move(name));
        } else {
            image_v = DrawEntry(vg, theme, layout, v, selected, image, name.c_str(), e.GetAuthor(), e.GetDisplayVersion());
        }
        if (show_abi_warning && e.HasAbiWarning()) {
            const auto size = std::clamp(image_v.w * 0.16f, 20.f, 28.f);
            gfx::drawWarning(vg, v.x + v.w - size - 6.f,
                image_v.y + image_v.h - size, size);
        }
    });

    if (show_preview && !m_entries_current.empty()) {
        const auto& entry = GetEntry();
        DrawPreviewDetails(vg, theme, entry.image, entry.GetName(), entry.GetAuthor(), entry.GetDisplayVersion());
    }
}

void Menu::OnFocusGained() {
    MenuBase::OnFocusGained();
    if (!m_group_paths) {
        g_menu = this;
    }
    if (m_entries.empty()) {
        ScanHomebrew();
    }
}

void Menu::SetIndex(s64 index) {
    if (m_entries_current.empty()) {
        m_index = 0;
        m_list->SetYoff(0);
        RemoveAction(Button::R3);
        SetTitleSubHeading("");
        SetSubHeading("0 / 0");
        return;
    }

    m_index = index;
    if (!m_index) {
        m_list->SetYoff(0);
    }

    if (IsStarEnabled()) {
        const auto star_path = GenerateStarPath(GetEntry().path);
        if (fs::FsNativeSd().FileExists(star_path)) {
            SetAction(Button::R3, Action{"Unstar"_i18n, [this](){
                fs::FsNativeSd().DeleteFile(GenerateStarPath(GetEntry().path));
                App::Notify(i18n::Reorder("Unstarred ", GetEntry().GetName()));
                SortAndFindLastFile();
            }});
        } else {
            SetAction(Button::R3, Action{"Star"_i18n, [this](){
                fs::FsNativeSd().CreateFile(GenerateStarPath(GetEntry().path));
                App::Notify(i18n::Reorder("Starred ", GetEntry().GetName()));
                SortAndFindLastFile();
            }});
        }
    } else {
        RemoveAction(Button::R3);
    }

    // TimeCalendarTime caltime;
    // timeToCalendarTimeWithMyRule()
    // todo: fix GetFileTimeStampRaw being different to timeGetCurrentTime
    // log_write("name: %s hbini.ts: %lu file.ts: %lu smaller: %s\n", e.GetName(), e.hbini.timestamp, e.timestamp.modified, e.hbini.timestamp < e.timestamp.modified ? "true" : "false");

    SetTitleSubHeading(m_group_paths ? "" : GetEntry().path.toString());
    this->SetSubHeading(std::to_string(m_index + 1) + " / " + std::to_string(m_entries_current.size()));
}

void Menu::InstallHomebrew() {
    const auto& nro = GetEntry();
    const auto path = nro.path;
    auto icon = nro_get_icon(nro.path, nro.icon_size, nro.icon_offset);
    ShowForwarderForm(path, std::move(icon));
}

void Menu::CustomizeHomebrew() {
    const auto path = GetEntry().path;
    auto icon = nro_get_icon(path, GetEntry().icon_size, GetEntry().icon_offset);
    if (icon.empty()) {
        App::Notify("This homebrew does not contain a customizable icon"_i18n);
        return;
    }

    forwarder::Config editor{};
    editor.values.title = GetEntry().GetName();
    editor.values.icon = std::move(icon);
    editor.icon_source = "NRO Icon"_i18n;
    editor.steam_query = GetEntry().GetName();
    editor.screen_title = "Customize Homebrew"_i18n;
    editor.title_label = "Homebrew Name"_i18n;
    editor.submit_label = "Save Changes"_i18n;
    editor.show_forwarder_options = false;
    editor.on_create = [path](const forwarder::Values& values) {
        if (R_FAILED(nro_update_info(path, values.title, values.icon))) {
            App::Notify("Failed to save NRO information"_i18n);
            return false;
        }

        SignalChange();
        App::Notify("Homebrew name and icon saved successfully."_i18n);
        return true;
    };
    forwarder::Show(std::move(editor));
}

void Menu::ScanHomebrew() {
    g_change_signalled = false;
    FreeEntries();

    {
        SCOPED_TIMESTAMP("nro scan");
        m_entries = ScanNroCatalog();
        if (m_group_paths) {
            std::erase_if(m_entries, [this](const auto& entry) {
                return std::ranges::find(*m_group_paths, entry.path.toString()) == m_group_paths->end();
            });
        }
    }

    struct IniUser {
        std::vector<NroEntry>& entires;
        Hbini* ini{};
        std::string last_section{};
    } ini_user{ m_entries };

    ini_browse([](const mTCHAR *Section, const mTCHAR *Key, const mTCHAR *Value, void *UserData) -> int {
        auto user = static_cast<IniUser*>(UserData);

        if (user->last_section != Section) {
            user->last_section = Section;
            user->ini = nullptr;

            for (auto& e : user->entires) {
                if (e.path == Section) {
                    user->ini = &e.hbini;
                    break;
                }
            }
        }

        if (user->ini) {
            if (!strcmp(Key, "timestamp")) {
                user->ini->timestamp = ini_parse_getl(Value, 0);
            } else if (!strcmp(Key, "hidden")) {
                user->ini->hidden = ini_parse_getbool(Value, false);
            } else if (!strcmp(Key, "cpu_cores")) {
                user->ini->core_mode = ini_parse_getl(Value, 3) == 4 ? CpuCoreMode::Four : CpuCoreMode::Three;
            }
        }

        // log_write("found: %s %s %s\n", Section, Key, Value);
        return 1;
    }, &ini_user, App::PLAYLOG_PATH);

    // pre-allocate the max size.
    for (auto& index : m_entries_index) {
        index.reserve(m_entries.size());
    }

    for (u32 i = 0; i < m_entries.size(); i++) {
        auto& e = m_entries[i];

        m_entries_index[Filter_All].emplace_back(i);

        if (!e.hbini.hidden) {
            m_entries_index[Filter_HideHidden].emplace_back(i);
        }
    }

    this->Sort();
    SetIndex(0);
    m_dirty = false;
}

void Menu::Sort() {
    if (IsStarEnabled()) {
        fs::FsNativeSd fs;
        fs::FsPath star_path;
        for (auto& p : m_entries) {
            p.has_star = fs.FileExists(GenerateStarPath(p.path));
        }
    }

    // returns true if lhs should be before rhs
    const auto sort = m_sort.Get();
    const auto order = m_order.Get();

    const auto sorter = [this, sort, order](u32 _lhs, u32 _rhs) -> bool {
        const auto& lhs = m_entries[_lhs];
        const auto& rhs = m_entries[_rhs];

        const auto name_cmp = [order](const NroEntry& lhs, const NroEntry& rhs) -> bool {
            auto r = strcasecmp(lhs.GetName(), rhs.GetName());
            if (!r) {
                r = strcasecmp(lhs.GetAuthor(), rhs.GetAuthor());
                if (!r) {
                    r = strcasecmp(lhs.path, rhs.path);
                }
            }

            if (order == OrderType_Descending) {
                return r < 0;
            } else {
                return r > 0;
            }
        };

        switch (sort) {
            case SortType_UpdatedStar:
                if (lhs.has_star.value() && !rhs.has_star.value()) {
                    return true;
                } else if (!lhs.has_star.value() && rhs.has_star.value()) {
                    return false;
                }
                [[fallthrough]];
            case SortType_Updated: {
                auto lhs_timestamp = lhs.hbini.timestamp;
                auto rhs_timestamp = rhs.hbini.timestamp;
                if (lhs.timestamp.is_valid && lhs_timestamp < lhs.timestamp.modified) {
                    lhs_timestamp = lhs.timestamp.modified;
                }
                if (rhs.timestamp.is_valid && rhs_timestamp < rhs.timestamp.modified) {
                    rhs_timestamp = rhs.timestamp.modified;
                }

                if (lhs_timestamp == rhs_timestamp) {
                    return name_cmp(lhs, rhs);
                } else if (order == OrderType_Descending) {
                    return lhs_timestamp > rhs_timestamp;
                } else {
                    return lhs_timestamp < rhs_timestamp;
                }
            } break;

            case SortType_SizeStar:
                if (lhs.has_star.value() && !rhs.has_star.value()) {
                    return true;
                } else if (!lhs.has_star.value() && rhs.has_star.value()) {
                    return false;
                }
                [[fallthrough]];
            case SortType_Size: {
                if (lhs.size == rhs.size) {
                    return name_cmp(lhs, rhs);
                } else if (order == OrderType_Descending) {
                    return lhs.size > rhs.size;
                } else {
                    return lhs.size < rhs.size;
                }
            } break;

            case SortType_AlphabeticalStar:
                if (lhs.has_star.value() && !rhs.has_star.value()) {
                    return true;
                } else if (!lhs.has_star.value() && rhs.has_star.value()) {
                    return false;
                }
                [[fallthrough]];
            case SortType_Alphabetical: {
                return name_cmp(lhs, rhs);
            } break;
        }

        std::unreachable();
    };

    if (m_group_paths || m_show_hidden.Get()) {
        m_entries_current = m_entries_index[Filter_All];
    } else {
        m_entries_current = m_entries_index[Filter_HideHidden];
    }

    std::ranges::sort(m_entries_current, sorter);
}

void Menu::SortAndFindLastFile(bool scan) {
    fs::FsPath path;
    if (!m_entries_current.empty()) {
        path = GetEntry().path;
    }

    if (scan) {
        ScanHomebrew();
    } else {
        Sort();
    }
    SetIndex(0);

    if (path.empty()) {
        return;
    }

    s64 index = -1;
    for (u64 i = 0; i < m_entries_current.size(); i++) {
        if (path == GetEntry(i).path) {
            index = i;
            break;
        }
    }

    if (index >= 0) {
        const auto row = m_list->GetRow();
        const auto page = m_list->GetPage();
        // guesstimate where the position is
        if (index >= page) {
            m_list->SetYoff((((index - page) + row) / row) * m_list->GetMaxY());
        } else {
            m_list->SetYoff(0);
        }
        SetIndex(index);
    }
}

void Menu::FreeEntries() {
    auto vg = App::GetVg();

    for (auto&p : m_entries) {
        FreeEntry(vg, p);
    }

    m_entries.clear();
    m_entries_current = {};
    for (auto& e : m_entries_index) {
        e.clear();
    }
}

void Menu::OnLayoutChange() {
    m_index = 0;
    if (m_group_paths || m_layout.Get() == PREVIEW_LAYOUT) {
        m_list = PreviewList();
    } else {
        const auto layout = std::clamp<s64>(m_layout.Get(), grid::LayoutType_List, grid::LayoutType_GridDetail);
        grid::Menu::OnLayoutChange(m_list, layout);
    }
    SetIndex(m_index);
}

Result Menu::InstallHomebrew(const fs::FsPath& path, const std::vector<u8>& icon, ForwarderAddressSpace address_space) {
    OwoConfig config{};
    config.nro_path = path.toString();
    R_TRY(nro_get_nacp(path, config.nacp));
    config.icon = icon;
    config.address_space = address_space;
    return App::Install(config);
}

Result Menu::InstallHomebrewFromPath(const fs::FsPath& path, ForwarderAddressSpace address_space) {
    return InstallHomebrew(path, nro_get_icon(path), address_space);
}

void Menu::ShowForwarderForm(const fs::FsPath& path, std::vector<u8> icon) {
    NroEntry nro{};
    NacpStruct nacp{};
    if (R_FAILED(nro_parse(path, nro)) || R_FAILED(nro_get_nacp(path, nacp))) {
        App::Notify("Failed to parse nro"_i18n);
        return;
    }

    if (icon.empty()) {
        icon = nro_get_icon(path, nro.icon_size, nro.icon_offset);
    }

    forwarder::Config editor{};
    editor.values.title = nro.GetName();
    editor.values.author = nro.GetAuthor();
    editor.values.version = nacp.display_version;
    editor.values.icon = std::move(icon);
    editor.icon_source = "NRO Icon"_i18n;
    editor.on_create = [path, nacp](const forwarder::Values& values) mutable {
        OwoConfig config{};
        config.nro_path = path.toString();
        config.name = values.title;
        config.author = values.author;
        config.nacp = nacp;
        config.icon = values.icon;
        config.profile_selection = values.profile_selection;
        config.address_space = values.address_space;
        config.core_mode = values.core_mode;
        config.screenshot = values.screenshot;
        config.video_capture = values.video_capture;
        config.svc_debug_mode = values.svc_debug_mode;

        if (R_FAILED(App::Install(config))) {
            App::Notify("Failed to install forwarder"_i18n);
            return false;
        }
        return true;
    };
    forwarder::Show(std::move(editor));
}

void Menu::DisplayOptions() {
    auto options = std::make_unique<Sidebar>("Homebrew Options"_i18n, Sidebar::Side::RIGHT);
    ON_SCOPE_EXIT(App::Push(std::move(options)));

    options->Add<SidebarEntryCallback>("Sort By"_i18n, [this](){
        auto options = std::make_unique<Sidebar>("Sort Options"_i18n, Sidebar::Side::RIGHT);
        ON_SCOPE_EXIT(App::Push(std::move(options)));

        SidebarEntryArray::Items sort_items;
        sort_items.push_back("Updated"_i18n);
        sort_items.push_back("Alphabetical"_i18n);
        sort_items.push_back("Size"_i18n);
        sort_items.push_back("Updated (Star)"_i18n);
        sort_items.push_back("Alphabetical (Star)"_i18n);
        sort_items.push_back("Size (Star)"_i18n);

        SidebarEntryArray::Items order_items;
        order_items.push_back("Descending"_i18n);
        order_items.push_back("Ascending"_i18n);

        SidebarEntryArray::Items layout_items;
        layout_items.push_back("List"_i18n);
        layout_items.push_back("Icon"_i18n);
        layout_items.push_back("Grid"_i18n);
        layout_items.push_back(i18n::get("layout_preview", "Grid with preview"));

        options->Add<SidebarEntryArray>("Sort"_i18n, sort_items, [this, sort_items](s64& index_out){
            m_sort.Set(index_out);
            SortAndFindLastFile();
        }, m_sort.Get());

        options->Add<SidebarEntryArray>("Order"_i18n, order_items, [this, order_items](s64& index_out){
            m_order.Set(index_out);
            SortAndFindLastFile();
        }, m_order.Get(), "Display entries in Ascending or Descending order."_i18n);

        options->Add<SidebarEntryArray>("Layout"_i18n, layout_items, [this](s64& index_out){
            m_layout.Set(index_out);
            OnLayoutChange();
        }, std::clamp<s64>(m_layout.Get(), grid::LayoutType_List, PREVIEW_LAYOUT));

        options->Add<SidebarEntryBool>("Show hidden"_i18n, m_show_hidden.Get(), [this](bool& enable){
            m_show_hidden.Set(enable);
            SortAndFindLastFile();
        }, "Shows all hidden homebrew."_i18n);
    });

    // for testing stuff.
    #if 0
    options->Add<SidebarEntrySlider>("Test"_i18n, 1, 0, 2, 10, [](auto& v_out){

    });
    #endif

    if (!m_entries_current.empty()) {
        #if 0
        options->Add<SidebarEntryCallback>("Info"_i18n, [this](){

        });
        #endif

        auto customize_entry = options->Add<SidebarEntryCallback>("Customize Homebrew"_i18n, [this](){
            CustomizeHomebrew();
        }, true, "Change the name and icon embedded in the selected NRO."_i18n);
        customize_entry->Depends([this](){ return GetEntry().is_nacp_valid; }, "This NRO does not contain editable application information."_i18n);

        if (App::CanSetCpuCores()) {
            SidebarEntryArray::Items core_items;
            core_items.push_back("3 (Default)"_i18n);
            core_items.push_back("4 (Advanced)"_i18n);
            options->Add<SidebarEntryArray>("CPU Cores"_i18n, core_items, [this](s64& index_out){
                if (index_out == 1) {
                    index_out = GetEntry().hbini.core_mode == CpuCoreMode::Four ? 1 : 0;
                    App::Push<OptionBox>(
                        "4 CPU Cores\n\nCore 3 is shared with system services. Only enable this for homebrew that manages thread affinity correctly; unrestricted use can cause system lag or instability."_i18n,
                        "Back"_i18n,
                        "Enable"_i18n,
                        0,
                        [this](auto index) {
                            if (index && *index == 1) {
                                GetEntry().hbini.core_mode = CpuCoreMode::Four;
                                ini_putl(GetEntry().path, "cpu_cores", 4, App::PLAYLOG_PATH);
                                App::PopToMenu();
                            }
                        }
                    );
                } else {
                    GetEntry().hbini.core_mode = CpuCoreMode::Three;
                    ini_putl(GetEntry().path, "cpu_cores", 3, App::PLAYLOG_PATH);
                }
            }, GetEntry().hbini.core_mode == CpuCoreMode::Four ? 1 : 0,
                "Three cores reserves core 3 for system services. Four cores should only be used by homebrew that manages thread affinity correctly."_i18n);
        }

        options->Add<SidebarEntryBool>("Hide"_i18n, GetEntry().hbini.hidden, [this](bool& v_out){
            ini_putl(GetEntry().path, "hidden", v_out, App::PLAYLOG_PATH);
            ScanHomebrew();
            App::PopToMenu();
        },  "Hides the selected homebrew.\n\n"
            "To unhide homebrew, enable \"Show hidden\" in the sort options."_i18n);

        options->Add<SidebarEntryCallback>("Mount NRO Fs"_i18n, [this](){
            const auto rc = MountNroFs();
            App::PushErrorBox(rc, "Failed to mount NRO FileSystem"_i18n);
        },  "Mounts the NRO FileSystem (icon, nacp and RomFS)."_i18n);

        options->Add<SidebarEntryCallback>("Delete"_i18n, [this](){
            const auto buf = i18n::Reorder("Are you sure you want to delete ", GetEntry().path.toString()) + "?";
            App::Push<OptionBox>(
                buf,
                "Back"_i18n, "Delete"_i18n, 1, [this](auto op_index){
                    if (op_index && *op_index) {
                        if (R_SUCCEEDED(fs::FsNativeSd().DeleteFile(GetEntry().path))) {
                            // todo: remove from list using real index here.
                            FreeEntry(App::GetVg(), GetEntry());
                            ScanHomebrew();
                            // m_entries.erase(m_entries.begin() + m_index);
                            // SetIndex(m_index ? m_index - 1 : 0);
                            App::PopToMenu();
                        }
                    }
                }, GetEntry().image
            );
        },  i18n::get("hb_remove_info",
                "Perminately delete the selected homebrew.\n\n"
                "Files and folders created by the homebrew will still remain. "
                "Use the FileBrowser to delete them."));

        if (platform::SupportsForwarders) {
            auto forwarder_entry = options->Add<SidebarEntryCallback>("Install Forwarder"_i18n, [this](){
                InstallHomebrew();
            }, true);

            forwarder_entry->Depends(App::GetInstallEnable, i18n::get(App::INSTALL_DEPENDS_STR), App::ShowEnableInstallPrompt);
        }
    }
}

Result Menu::MountNroFs() {
    const auto& e = GetEntry();

    fs::FsPath root;
    R_TRY(devoptab::MountNro(App::GetApp()->m_fs.get(), e.path, root));

    auto fs = std::make_shared<filebrowser::FsStdioWrapper>(root, [root](){
        devoptab::UmountNeworkDevice(root);
    });

    filebrowser::MountFsHelper(fs, root);
    R_SUCCEED();
}

namespace {

constexpr fs::FsPath GROUPS_PATH{"/config/sphaira/groups.json"};
constexpr fs::FsPath GROUPS_BACKUP{"/config/sphaira/groups.json.bak"};
constexpr fs::FsPath GROUPS_STAGING{"/config/sphaira/groups.json.tmp"};
constexpr std::string_view GROUP_ICON_DIR{"/config/sphaira/group-icons/"};
constexpr s64 GROUP_ICON_FILE_LIMIT = 4 * 1024 * 1024;
constexpr int GROUP_ICON_DIMENSION_LIMIT = 1024;
constexpr size_t GROUP_ICON_CACHE_LIMIT = 24;
constexpr std::string_view HEX_DIGITS{"0123456789abcdef"};

auto ValidGroupIconName(std::string_view name) -> bool {
    return name.size() == 68 && (name.ends_with(".png") || name.ends_with(".jpg")) &&
        name.substr(0, 64).find_first_not_of(HEX_DIGITS) == std::string_view::npos;
}

auto GroupIconPath(std::string_view name) -> fs::FsPath {
    return std::string(GROUP_ICON_DIR) + std::string(name);
}

auto ReadGroupIconFile(fs::Fs& fs, const fs::FsPath& path) -> std::vector<u8> {
    fs::File file;
    s64 size{};
    if (R_FAILED(fs.OpenFile(path, FsOpenMode_Read, &file)) ||
        R_FAILED(file.GetSize(&size)) || size <= 0 || size > GROUP_ICON_FILE_LIMIT) {
        return {};
    }
    std::vector<u8> bytes(static_cast<size_t>(size));
    u64 bytes_read{};
    if (R_FAILED(file.Read(0, bytes.data(), bytes.size(), FsReadOption_None, &bytes_read)) ||
        bytes_read != bytes.size()) {
        return {};
    }
    return bytes;
}

auto GroupIconExtension(std::span<const u8> bytes) -> std::string_view {
    constexpr std::array<u8, 8> png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (bytes.size() >= png.size() && std::ranges::equal(png, bytes.first(png.size()))) {
        return ".png";
    }
    if (bytes.size() >= 3 && bytes[0] == 0xFF && bytes[1] == 0xD8 && bytes[2] == 0xFF) {
        return ".jpg";
    }
    return {};
}

auto LoadGroupIcon(std::span<const u8> bytes) -> ImageResult {
    int width{}, height{}, channels{};
    if (GroupIconExtension(bytes).empty() ||
        !stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, &channels) ||
        width <= 0 || height <= 0 || width > GROUP_ICON_DIMENSION_LIMIT || height > GROUP_ICON_DIMENSION_LIMIT) {
        return {};
    }

    auto image = ImageLoadFromMemory(bytes);
    if (!image.data.empty() && std::max(image.w, image.h) > PREVIEW_ICON.w) {
        const auto scale = PREVIEW_ICON.w / std::max(image.w, image.h);
        image = ImageResize(image.data, image.w, image.h,
            std::max(1, static_cast<int>(image.w * scale)), std::max(1, static_cast<int>(image.h * scale)));
    }
    return image;
}

auto GroupIconName(std::span<const u8> bytes) -> std::string {
    std::array<u8, 32> hash{};
    sha256CalculateHash(hash.data(), bytes.data(), bytes.size());
    std::string name;
    name.reserve(68);
    for (const auto byte : hash) {
        name.push_back(HEX_DIGITS[byte >> 4]);
        name.push_back(HEX_DIGITS[byte & 0xF]);
    }
    name += GroupIconExtension(bytes);
    return name;
}

auto StoreGroupIcon(std::string_view name, std::span<const u8> bytes) -> bool {
    fs::FsNativeSd sd;
    if (R_FAILED(sd.CreateDirectoryRecursively(std::string(GROUP_ICON_DIR)))) {
        return false;
    }
    const auto path = GroupIconPath(name);
    if (sd.FileExists(path)) {
        return true;
    }

    const auto staging = GroupIconPath("icon.tmp");
    ON_SCOPE_EXIT(sd.DeleteFile(staging));
    return R_SUCCEEDED(sd.write_entire_file(staging, bytes)) && R_SUCCEEDED(sd.RenameFile(staging, path));
}

struct GroupDisplaySettings {
    std::vector<std::string> order;
    std::vector<std::string> favorites;
};

struct Group {
    std::string name;
    std::vector<std::string> paths;
    std::vector<u64> application_ids;
    GroupDisplaySettings display;
    std::string icon_name;
};

using Groups = std::vector<Group>;

auto ReadOptionalKeys(yyjson_val* group, const char* field, std::vector<std::string>& keys) -> bool {
    auto* array = yyjson_obj_get(group, field);
    if (!array) {
        return true;
    }
    if (!yyjson_is_arr(array)) {
        return false;
    }

    size_t index, count;
    yyjson_val* value;
    yyjson_arr_foreach(array, index, count, value) {
        const auto* key = yyjson_get_str(value);
        if (!key || !*key) {
            return false;
        }
        keys.emplace_back(key);
    }
    return true;
}

auto ReadGroups(fs::FsNativeSd& sd, const fs::FsPath& path) -> std::optional<Groups> {
    std::vector<u8> data;
    if (R_FAILED(sd.read_entire_file(path, data)) || data.empty()) {
        return std::nullopt;
    }

    auto* doc = yyjson_read(reinterpret_cast<const char*>(data.data()), data.size(), 0);
    if (!doc) {
        return std::nullopt;
    }
    ON_SCOPE_EXIT(yyjson_doc_free(doc));

    auto* root = yyjson_doc_get_root(doc);
    auto* groups = yyjson_obj_get(root, "groups");
    const auto version = yyjson_get_int(yyjson_obj_get(root, "version"));
    if ((version != 1 && version != 2) || !yyjson_is_arr(groups)) {
        return std::nullopt;
    }

    Groups result;
    size_t index, count;
    yyjson_val* group;
    yyjson_arr_foreach(groups, index, count, group) {
        const auto* name = yyjson_get_str(yyjson_obj_get(group, "name"));
        auto* paths = yyjson_obj_get(group, "nro_paths");
        if (!name || !*name || !yyjson_is_arr(paths)) {
            return std::nullopt;
        }
        auto& next = result.emplace_back();
        next.name = name;
        if (const auto* icon = yyjson_get_str(yyjson_obj_get(group, "icon")); icon && ValidGroupIconName(icon)) {
            next.icon_name = icon;
        }
        size_t path_index, path_count;
        yyjson_val* value;
        yyjson_arr_foreach(paths, path_index, path_count, value) {
            const auto* path_text = yyjson_get_str(value);
            if (!path_text || !*path_text) {
                return std::nullopt;
            }
            next.paths.emplace_back(path_text);
        }

        if (version == 2) {
            auto* ids = yyjson_obj_get(group, "application_ids");
            if (!yyjson_is_arr(ids)) {
                return std::nullopt;
            }
            size_t id_index, id_count;
            yyjson_val* id_value;
            yyjson_arr_foreach(ids, id_index, id_count, id_value) {
                const auto* id_text = yyjson_get_str(id_value);
                if (!id_text || yyjson_get_len(id_value) != 16) {
                    return std::nullopt;
                }
                u64 id{};
                const auto parsed = std::from_chars(id_text, id_text + 16, id, 16);
                if (parsed.ec != std::errc{} || parsed.ptr != id_text + 16 || !id) {
                    return std::nullopt;
                }
                next.application_ids.push_back(id);
            }
        }

        if (!ReadOptionalKeys(group, "item_order", next.display.order) ||
            !ReadOptionalKeys(group, "favorite_items", next.display.favorites)) {
            return std::nullopt;
        }
    }

    return result;
}

auto FormatTitleId(u64 id) -> std::string {
    char text[17]{};
    std::snprintf(text, sizeof(text), "%016llX", static_cast<unsigned long long>(id));
    return text;
}

auto WriteOptionalKeys(yyjson_mut_doc* doc, yyjson_mut_val* group, const char* field,
    const std::vector<std::string>& keys) -> bool {
    if (keys.empty()) {
        return true;
    }

    auto* array = yyjson_mut_obj_add_arr(doc, group, field);
    return array && std::ranges::all_of(keys, [doc, array](const auto& key) {
        return yyjson_mut_arr_add_strcpy(doc, array, key.c_str());
    });
}

auto WriteGroups(const Groups& groups) -> bool {
    auto* doc = yyjson_mut_doc_new(nullptr);
    if (!doc) {
        return false;
    }
    ON_SCOPE_EXIT(yyjson_mut_doc_free(doc));

    auto* root = yyjson_mut_obj(doc);
    if (!root || !yyjson_mut_obj_add_int(doc, root, "version", 2)) {
        return false;
    }
    yyjson_mut_doc_set_root(doc, root);
    auto* array = yyjson_mut_obj_add_arr(doc, root, "groups");
    if (!array) {
        return false;
    }
    for (const auto& group : groups) {
        auto* object = yyjson_mut_obj(doc);
        if (!object || !yyjson_mut_arr_append(array, object) ||
            !yyjson_mut_obj_add_strcpy(doc, object, "name", group.name.c_str())) {
            return false;
        }
        if (!group.icon_name.empty() && !yyjson_mut_obj_add_strcpy(doc, object, "icon", group.icon_name.c_str())) {
            return false;
        }
        auto* paths = yyjson_mut_obj_add_arr(doc, object, "nro_paths");
        if (!paths) {
            return false;
        }
        for (const auto& path : group.paths) {
            if (!yyjson_mut_arr_add_strcpy(doc, paths, path.c_str())) {
                return false;
            }
        }
        auto* ids = yyjson_mut_obj_add_arr(doc, object, "application_ids");
        if (!ids) {
            return false;
        }
        for (const auto id : group.application_ids) {
            if (!yyjson_mut_arr_add_strcpy(doc, ids, FormatTitleId(id).c_str())) {
                return false;
            }
        }
        if (!WriteOptionalKeys(doc, object, "item_order", group.display.order) ||
            !WriteOptionalKeys(doc, object, "favorite_items", group.display.favorites)) {
            return false;
        }
    }

    size_t size{};
    auto* json = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &size);
    if (!json) {
        return false;
    }
    ON_SCOPE_EXIT(std::free(json));

    fs::FsNativeSd sd;
    if (R_FAILED(sd.write_entire_file(GROUPS_STAGING, {reinterpret_cast<const u8*>(json), size}))) {
        return false;
    }
    const auto had_main = sd.FileExists(GROUPS_PATH);
    if (had_main) {
        if (sd.FileExists(GROUPS_BACKUP) && R_FAILED(sd.DeleteFile(GROUPS_BACKUP))) {
            return false;
        }
        if (R_FAILED(sd.RenameFile(GROUPS_PATH, GROUPS_BACKUP))) {
            return false;
        }
    }
    if (R_FAILED(sd.RenameFile(GROUPS_STAGING, GROUPS_PATH))) {
        if (had_main) {
            sd.RenameFile(GROUPS_BACKUP, GROUPS_PATH);
        }
        return false;
    }
    return true;
}

auto InstalledLabel(u64 id) -> std::string {
    return (id & 0x0500000000000000ULL) == 0x0500000000000000ULL
        ? "Forwarder" : "Installed title"_i18n;
}

auto InstalledIds() -> std::optional<std::vector<u64>> {
    std::vector<u64> ids;
    const auto rc = title::ForEachApplicationRecord([&](auto records) {
        for (const auto& record : records) {
            ids.push_back(record.application_id);
        }
    });
    if (R_FAILED(rc)) {
        return std::nullopt;
    }
    return ids;
}

struct GroupGridEntry {
    std::string name;
    std::string author;
    std::string detail;
    std::optional<NroEntry> nro;
    std::optional<u64> application_id;
    bool available{};
    bool image_checked{};
    int image{};
    bool favorite{};

    auto Key() const -> std::string {
        return nro ? nro->path.toString() : "title:" + FormatTitleId(*application_id);
    }

};

class MixedGroupMenu final : public MenuBase {
public:
    using SaveDisplay = std::function<bool(const GroupDisplaySettings&)>;

    explicit MixedGroupMenu(const Group& group, SaveDisplay save_display)
    : MenuBase{group.name, MenuFlag_None}
    , m_list{PreviewList()}
    , m_save_display{std::move(save_display)}
    , m_display{group.display} {
        SetAction(Button::B, Action{"Back"_i18n, [this] { SetPop(); }});
        SetAction(Button::A, Action{"Launch"_i18n, [this] { Launch(); }});

        auto catalog = ScanNroCatalog();
        for (auto& nro : catalog) {
            if (std::ranges::find(group.paths, nro.path.toString()) == group.paths.end()) {
                continue;
            }
            const auto cores = ini_getl(nro.path, "cpu_cores", 3, App::PLAYLOG_PATH);
            nro.hbini.core_mode = cores == 4 ? CpuCoreMode::Four : CpuCoreMode::Three;
            m_entries.push_back({nro.GetName(), nro.GetAuthor(), nro.GetDisplayVersion(),
                std::move(nro), {}, true});
        }
        std::ranges::sort(m_entries, [](const auto& lhs, const auto& rhs) {
            return strcasecmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
        });

        if constexpr (!platform::IsSwitch2) {
            m_title_ready = R_SUCCEEDED(title::Init());
        }
        const auto installed = m_title_ready ? InstalledIds() : std::nullopt;
        for (const auto id : group.application_ids) {
            const auto available = installed && std::ranges::find(*installed, id) != installed->end();
            const auto* data = available ? title::Get(id) : nullptr;
            const auto name = data && *data->lang.name ? std::string(data->lang.name) : FormatTitleId(id);
            const auto author = data ? data->lang.author : "";
            auto detail = available ? InstalledLabel(id) : "Unavailable"_i18n;
            m_entries.push_back({name, author, std::move(detail), {}, id, available});
        }
        for (auto& entry : m_entries) {
            const auto key = entry.Key();
            m_default_order.push_back(key);
            entry.favorite = std::ranges::find(m_display.favorites, key) != m_display.favorites.end();
        }
        SortItems();
        if (m_entries.size() > 1) {
            SetAction(Button::X, Action{"Item order"_i18n, [this] { ReorderItems(); }});
        }
        if (!m_entries.empty()) {
            SetAction(Button::R3, Action{"Favorite"_i18n, [this] { ToggleFavorite(); }});
        }
        Select(0);
    }

    ~MixedGroupMenu() override {
        for (const auto& entry : m_entries) {
            if (entry.image > 0) {
                nvgDeleteImage(App::GetVg(), entry.image);
            }
        }
        if (m_title_ready) {
            title::Exit();
        }
    }

    auto GetShortTitle() const -> const char* override {
        return "Groups";
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        MenuBase::Update(controller, touch);
        const auto count = static_cast<s64>(m_entries.size());
        auto index = m_index;
        if (StepPreviewHorizontally(*m_list, *controller, index, count)) {
            Select(index);
            return;
        }
        m_list->OnUpdate(controller, touch, m_index, count, [this](bool touched, s64 index) {
            if (touched && index == m_index) {
                Launch();
            } else {
                App::PlaySoundEffect(SoundEffect::Focus);
                Select(index);
            }
        });
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        MenuBase::Draw(vg, theme);
        int image_budget = 2;
        m_list->Draw(vg, theme, m_entries.size(), [this, &image_budget](auto* vg, auto* theme, const Vec4& v, s64 index) {
            auto& entry = m_entries[index];
            if (image_budget && !entry.image_checked) {
                --image_budget;
                LoadImage(entry, vg);
            }

            const auto selected = index == m_index;
            if (selected) {
                gfx::drawRectOutline(vg, theme, 4.f, v);
            } else {
                DrawElement(v, ThemeEntryID_GRID);
            }
            const auto name = entry.favorite ? std::string("\u2605 ") + entry.name : entry.name;
            const auto icon = DrawPreviewTile(vg, theme, v, selected, entry.image, name);
            if (entry.nro && entry.nro->HasAbiWarning() && platform::ShowsAbiWarning &&
                App::GetApp()->m_show_abi_warning.Get()) {
                const auto size = std::clamp(icon.w * 0.16f, 20.f, 28.f);
                gfx::drawWarning(vg, v.x + v.w - size - 6.f, icon.y + icon.h - size, size);
            }
        });

        if (!m_entries.empty()) {
            const auto& entry = m_entries[m_index];
            DrawPreviewDetails(vg, theme, entry.image, entry.name.c_str(), entry.author.c_str(), entry.detail.c_str());
        }
    }

private:
    auto ItemOrder() const -> std::vector<std::string> {
        auto order = m_display.order;
        for (const auto& key : m_default_order) {
            if (std::ranges::find(order, key) == order.end()) {
                order.push_back(key);
            }
        }
        return order;
    }

    void SortItems() {
        const auto order = ItemOrder();
        const auto position = [&order](const GroupGridEntry& entry) {
            return std::pair{!entry.favorite, std::ranges::find(order, entry.Key()) - order.begin()};
        };
        std::ranges::stable_sort(m_entries, {}, position);
    }

    void FocusItem(const std::string& key) {
        const auto it = std::ranges::find(m_entries, key, &GroupGridEntry::Key);
        if (it == m_entries.end()) {
            return;
        }

        const auto index = static_cast<s64>(it - m_entries.begin());
        RevealPreviewItem(*m_list, index);
        Select(index);
    }

    void ReorderItems() {
        PopupList::Items positions;
        for (size_t index = 0; index < m_entries.size(); ++index) {
            const auto& entry = m_entries[index];
            positions.push_back(std::to_string(index + 1) + ". " +
                (entry.favorite ? std::string("\u2605 ") : std::string{}) + entry.name);
        }

        App::Push<PopupList>("Which item should be moved?"_i18n,
            positions, [this, positions](std::optional<s64> from) {
                if (from) {
                    ChooseItemPosition(*from, positions);
                }
            }, m_index);
    }

    void ChooseItemPosition(s64 from, const PopupList::Items& positions) {
        const auto favorite = m_entries[from].favorite;
        const auto title = "Move to which position?"_i18n + " " + m_entries[from].name;
        auto popup = std::make_unique<PopupList>(title, positions, [this, from](std::optional<s64> to) {
            if (to && *to != from) {
                MoveItem(from, *to);
            }
        }, from);
        popup->SetDisabled([this, favorite](s64 index) {
            return m_entries[index].favorite != favorite;
        });
        App::Push(std::move(popup));
    }

    void MoveItem(s64 from, s64 to) {
        const auto favorite = m_entries[from].favorite;
        std::vector<std::string> section_order;
        for (const auto& entry : m_entries) {
            if (entry.favorite == favorite) {
                section_order.push_back(entry.Key());
            }
        }

        const auto key = m_entries[from].Key();
        const auto source = std::ranges::find(section_order, key) - section_order.begin();
        const auto target = std::ranges::find(section_order, m_entries[to].Key()) - section_order.begin();
        section_order.erase(section_order.begin() + source);
        section_order.insert(section_order.begin() + target, key);

        auto display = m_display;
        display.order = ItemOrder();
        auto next = section_order.begin();
        for (auto& item : display.order) {
            if (std::ranges::find(section_order, item) != section_order.end()) {
                item = *next++;
            }
        }
        if (m_save_display(display)) {
            m_display = std::move(display);
            SortItems();
            FocusItem(key);
        }
    }

    void ToggleFavorite() {
        auto& entry = m_entries[m_index];
        auto display = m_display;
        const auto key = entry.Key();
        if (entry.favorite) {
            std::erase(display.favorites, key);
        } else {
            display.favorites.push_back(key);
        }

        if (m_save_display(display)) {
            m_display = std::move(display);
            entry.favorite = !entry.favorite;
            SortItems();
            FocusItem(key);
        }
    }

    void Select(s64 index) {
        m_index = index;
        SetSubHeading(std::to_string(m_entries.empty() ? 0 : m_index + 1) + " / " + std::to_string(m_entries.size()));
        const auto warning = !m_entries.empty() && m_entries[index].nro && m_entries[index].nro->HasAbiWarning()
            && platform::ShowsAbiWarning && App::GetApp()->m_show_abi_warning.Get();
        SetTitleWarning(warning ? "ABI warning: compatibility issues"_i18n : "");
    }

    static void LoadImage(GroupGridEntry& entry, NVGcontext* vg) {
        entry.image_checked = true;
        if (!entry.available) {
            return;
        }

        if (entry.nro) {
            const auto& nro = *entry.nro;
            if (nro.icon_size && nro.icon_offset) {
                const auto icon = nro_get_icon(nro.path, nro.icon_size, nro.icon_offset);
                const auto image = ImageLoadIcon(icon);
                if (!image.data.empty()) {
                    entry.image = nvgCreateImageRGBA(vg, image.w, image.h, 0, image.data.data());
                }
            }
        } else if (const auto* data = title::Get(*entry.application_id); data && !data->icon.empty()) {
            const auto image = ImageLoadFromMemory(data->icon, ImageFlag_JPEG);
            if (!image.data.empty()) {
                entry.image = nvgCreateImageRGBA(vg, image.w, image.h, 0, image.data.data());
            }
        }
    }

    void Launch() {
        if (m_entries.empty()) {
            return;
        }
        const auto& entry = m_entries[m_index];
        if (!entry.available) {
            App::Notify("This title is unavailable."_i18n);
            return;
        }
        if (entry.nro) {
            const auto& nro = *entry.nro;
            const auto rc = App::CanSetCpuCores()
                ? nro_launch(nro.path, {}, nro.hbini.core_mode) : nro_launch(nro.path);
            App::PushErrorBox(rc, "Failed to launch homebrew"_i18n);
        } else {
            game::Entry target{.app_id = *entry.application_id, .image = entry.image};
            std::snprintf(target.lang.name, sizeof(target.lang.name), "%s", entry.name.c_str());
            game::LaunchEntry(target);
        }
    }

    std::unique_ptr<List> m_list;
    std::vector<GroupGridEntry> m_entries;
    SaveDisplay m_save_display;
    GroupDisplaySettings m_display;
    std::vector<std::string> m_default_order;
    s64 m_index{};
    bool m_title_ready{};
};

class GroupsMenu final : public MenuBase {
public:
    explicit GroupsMenu(u32 flags)
    : MenuBase{"Groups"_i18n, flags}
    , m_list{PreviewList()} {
        if (!(flags & MenuFlag_Tab)) {
            SetAction(Button::B, Action{"Back"_i18n, [this] { SetPop(); }});
        }
        SetAction(Button::X, Action{"Manage groups"_i18n, [this] { Manage(); }});
    }

    ~GroupsMenu() override {
        ClearGroupIcons();
    }

    auto GetShortTitle() const -> const char* override {
        return "Groups";
    }

    void OnFocusGained() override {
        Widget::OnFocusGained();
        fs::FsNativeSd sd;
        m_groups = {};
        m_read_error = false;
        if (sd.FileExists(GROUPS_PATH)) {
            auto groups = ReadGroups(sd, GROUPS_PATH);
            if (groups) {
                m_groups = std::move(*groups);
            } else {
                m_read_error = true;
            }
        } else if (sd.FileExists(GROUPS_BACKUP)) {
            auto groups = ReadGroups(sd, GROUPS_BACKUP);
            if (groups) {
                m_groups = std::move(*groups);
            } else {
                m_read_error = true;
            }
        }
        RefreshActions();
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        if (m_begin_reorder) {
            BeginReorder();
        }
        MenuBase::Update(controller, touch);
        if (m_finish_reorder) {
            FinishReorder();
            return;
        }
        if (m_pick_reorder_item) {
            ConfirmReorderItem();
            return;
        }
        if (m_reorder_item_confirmed) {
            if (controller->GotDown(Button::LEFT | Button::UP)) {
                MoveGroup(-1);
            } else if (controller->GotDown(Button::RIGHT | Button::DOWN)) {
                MoveGroup(1);
            }
            return;
        }

        const auto count = static_cast<s64>(m_groups.size());
        if (StepPreviewHorizontally(*m_list, *controller, m_index, count)) {
            return;
        }
        m_list->OnUpdate(controller, touch, m_index, count, [this](bool touched, s64 index) {
            if (touched && index == m_index) {
                FireAction(Button::A);
            } else {
                App::PlaySoundEffect(SoundEffect::Focus);
                m_index = index;
            }
        });
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        MenuBase::Draw(vg, theme);
        if (m_groups.empty()) {
            const auto message = m_read_error
                ? "Could not read the group file."_i18n
                : "Press X to create a group."_i18n;
            gfx::drawText(vg, 90.f, 133.f, 23.f, theme->GetColour(ThemeEntryID_TEXT_INFO), message.c_str());
            return;
        }

        m_list->Draw(vg, theme, m_groups.size(), [this](auto* vg, auto* theme, const Vec4& v, s64 index) {
            const auto selected = index == m_index;
            if (selected) {
                gfx::drawRectOutline(vg, theme, 4.f, v);
            } else {
                DrawElement(v, ThemeEntryID_GRID);
            }

            DrawGroupIcon(vg, PreviewTileIcon(v), m_groups[index]);
            DrawPreviewTileLabel(vg, theme, v, selected, m_groups[index].name);
        });

        const auto& group = m_groups[m_index];
        const auto count = group.paths.size() + group.application_ids.size();
        const auto count_text = std::to_string(count) +
            (count == 1 ? " item"_i18n : " items"_i18n);
        DrawGroupIcon(vg, PREVIEW_ICON, group);
        DrawPreviewText(vg, theme, group.name.c_str(), count_text.c_str(), nullptr, 24.f);
    }

private:
    struct GroupIconTexture {
        int image{};
        int width{};
        int height{};
    };

    void ClearGroupIcons() {
        for (const auto& [name, icon] : m_icons) {
            if (icon.image > 0) {
                nvgDeleteImage(App::GetVg(), icon.image);
            }
        }
        m_icons.clear();
    }

    void DrawGroupIcon(NVGcontext* vg, const Vec4& bounds, const Group& group) {
        if (group.icon_name.empty()) {
            DrawElement(bounds, ThemeEntryID_ICON_FOLDER);
            return;
        }

        auto found = m_icons.find(group.icon_name);
        if (found == m_icons.end()) {
            if (m_icons.size() >= GROUP_ICON_CACHE_LIMIT) {
                ClearGroupIcons();
            }

            fs::FsNativeSd sd;
            const auto bytes = ReadGroupIconFile(sd, GroupIconPath(group.icon_name));
            const auto decoded = LoadGroupIcon(bytes);
            GroupIconTexture icon{};
            if (!decoded.data.empty()) {
                icon = {nvgCreateImageRGBA(vg, decoded.w, decoded.h, 0, decoded.data.data()), decoded.w, decoded.h};
            }
            found = m_icons.emplace(group.icon_name, icon).first;
        }

        const auto& icon = found->second;
        if (icon.image <= 0) {
            DrawElement(bounds, ThemeEntryID_ICON_FOLDER);
            return;
        }
        const auto scale = std::min(bounds.w / icon.width, bounds.h / icon.height);
        const auto width = icon.width * scale;
        const auto height = icon.height * scale;
        gfx::drawImage(vg, {bounds.x + (bounds.w - width) / 2.f,
            bounds.y + (bounds.h - height) / 2.f, width, height}, icon.image, 5);
    }

    void RefreshActions() {
        m_index = std::clamp<s64>(m_index, 0, m_groups.empty() ? 0 : m_groups.size() - 1);
        m_list->SetYoff(0);
        RevealPreviewItem(*m_list, m_index);
        if (m_groups.empty()) {
            RemoveAction(Button::A);
        } else {
            SetAction(Button::A, Action{"Open"_i18n, [this] { Open(); }});
        }
    }

    void Open() {
        if (!m_groups.empty()) {
            const auto index = m_index;
            const auto& group = m_groups[index];
            if (group.paths.empty() && group.application_ids.empty()) {
                App::Push<Menu>(group.name, group.paths);
            } else {
                App::Push<MixedGroupMenu>(group, [this, index](const GroupDisplaySettings& display) {
                    auto candidate = m_groups;
                    candidate[index].display = display;
                    return Commit(std::move(candidate));
                });
            }
        }
    }

    void Manage() {
        if (m_read_error) {
            return;
        }
        auto sidebar = std::make_unique<Sidebar>("Manage groups"_i18n, Sidebar::Side::LEFT);
        sidebar->Add<SidebarEntryCallback>("New group"_i18n, [this] { Edit(std::nullopt); }, true);
        if (!m_groups.empty()) {
            sidebar->Add<SidebarEntryCallback>("Edit group"_i18n, [this] { Edit(m_index); }, true);
            if (m_groups.size() > 1) {
                sidebar->Add<SidebarEntryCallback>("Reorder groups"_i18n, [this] { m_begin_reorder = true; }, true);
            }
            sidebar->Add<SidebarEntryCallback>("Delete group"_i18n, [this] { Delete(); }, true);
        }
        App::Push(std::move(sidebar));
    }

    void Edit(std::optional<size_t> index) {
        auto draft = std::make_shared<Group>(index ? m_groups[*index] : Group{});
        auto editor = std::make_unique<FormSidebar>(index
            ? "Edit group"_i18n : "New group"_i18n);
        auto* editor_view = editor.get();
        const auto name_label = "Group name"_i18n;
        editor->Add<SidebarEntryTextInput>(name_label, draft->name, name_label, name_label,
            1, 48, "", [draft](auto* input) { draft->name = input->GetValue(); });
        auto pending_icon = std::make_shared<std::vector<u8>>();
        const auto default_icon = "Default"_i18n;
        auto* icon_field = editor->Add<SidebarEntryTextBase>("Group icon"_i18n,
            draft->icon_name.empty() ? default_icon : "Custom"_i18n,
            SidebarEntryTextBase::Callback{},
            "PNG or JPEG, up to 1024 × 1024 and 4 MiB."_i18n);
        icon_field->SetCallback([draft, pending_icon, icon_field] {
            App::Push<filebrowser::picker::Menu>(
                [draft, pending_icon, icon_field](const fs::FsPath& path) {
                    fs::FsStdio fs;
                    auto bytes = ReadGroupIconFile(fs, path);
                    if (LoadGroupIcon(bytes).data.empty()) {
                        App::Notify("Choose a valid PNG or JPEG up to 1024 × 1024 and 4 MiB."_i18n);
                        return false;
                    }

                    draft->icon_name = GroupIconName(bytes);
                    *pending_icon = std::move(bytes);
                    icon_field->SetValue("Custom"_i18n);
                    return true;
                }, std::vector<std::string>{"png", "jpg", "jpeg"});
        });
        editor->Add<SidebarEntryCallback>("Restore default group icon"_i18n,
            [draft, pending_icon, icon_field, default_icon] {
                draft->icon_name.clear();
                pending_icon->clear();
                icon_field->SetValue(default_icon);
            });
        editor->Add<SidebarEntryCallback>("Save group"_i18n, [this, draft, index, editor_view, pending_icon] {
            if (draft->name.find_first_not_of(" \t\r\n") == std::string::npos) {
                App::Notify("Enter a group name."_i18n);
                return;
            }
            const auto removed = [&draft](const std::string& key) {
                if (key.starts_with("title:")) {
                    return std::ranges::none_of(draft->application_ids, [&key](u64 id) {
                        return key == "title:" + FormatTitleId(id);
                    });
                }
                return std::ranges::find(draft->paths, key) == draft->paths.end();
            };
            std::erase_if(draft->display.order, removed);
            std::erase_if(draft->display.favorites, removed);
            if (!pending_icon->empty() && !StoreGroupIcon(draft->icon_name, *pending_icon)) {
                App::Notify("Could not save group icon."_i18n);
                return;
            }

            auto candidate = m_groups;
            if (index) {
                candidate[*index] = *draft;
            } else {
                candidate.push_back(*draft);
            }
            if (Commit(std::move(candidate))) {
                m_index = index.value_or(m_groups.size() - 1);
                editor_view->SetPop();
            }
        });

        if constexpr (!platform::IsSwitch2) {
            editor->Add<SidebarEntryCallback>("Installed games and forwarders"_i18n,
                [draft] { EditInstalled(draft); });
        }

        auto catalog = ScanNroCatalog();
        std::ranges::sort(catalog, [](const auto& lhs, const auto& rhs) {
            return strcasecmp(lhs.GetName(), rhs.GetName()) < 0;
        });
        const auto add_membership = [&](std::string label, std::string path) {
            const auto included = std::ranges::find(draft->paths, path) != draft->paths.end();
            editor->Add<SidebarEntryBool>(label, included, [draft, path](bool& enabled) {
                if (enabled) {
                    draft->paths.push_back(path);
                } else {
                    std::erase(draft->paths, path);
                }
            }, path, "In group"_i18n, "Outside"_i18n);
        };
        for (const auto& entry : catalog) {
            add_membership(entry.GetName(), entry.path.toString());
        }
        for (const auto& path : draft->paths) {
            if (std::ranges::none_of(catalog, [&path](const auto& entry) { return entry.path == path.c_str(); })) {
                add_membership("Unavailable"_i18n, path);
            }
        }
        App::Push(std::move(editor));
    }

    static void EditInstalled(const std::shared_ptr<Group>& draft) {
        const auto error = "Could not read installed titles."_i18n;
        if (R_FAILED(title::Init())) {
            App::Notify(error);
            return;
        }
        ON_SCOPE_EXIT(title::Exit());

        const auto ids = InstalledIds();
        if (!ids) {
            App::Notify(error);
            return;
        }

        struct NamedTitle {
            u64 id;
            std::string name;
        };
        std::vector<NamedTitle> rows;
        rows.reserve(ids->size());
        for (const auto id : *ids) {
            const auto* data = title::Get(id);
            auto name = data && *data->lang.name ? std::string(data->lang.name) : FormatTitleId(id);
            rows.push_back({id, std::move(name)});
        }
        std::ranges::sort(rows, [](const auto& lhs, const auto& rhs) {
            return strcasecmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
        });

        auto sidebar = std::make_unique<FormSidebar>("Installed titles"_i18n);
        const auto add_membership = [&](u64 id, const std::string& name, const std::string& detail) {
            const auto included = std::ranges::find(draft->application_ids, id) != draft->application_ids.end();
            sidebar->Add<SidebarEntryBool>(name, included, [draft, id](bool& enabled) {
                if (enabled) {
                    draft->application_ids.push_back(id);
                } else {
                    std::erase(draft->application_ids, id);
                }
            }, detail + " · " + FormatTitleId(id), "In group"_i18n, "Outside"_i18n);
        };
        for (const auto& row : rows) {
            add_membership(row.id, row.name, InstalledLabel(row.id));
        }
        for (const auto id : draft->application_ids) {
            if (std::ranges::find(*ids, id) == ids->end()) {
                const auto unavailable = "Unavailable"_i18n;
                add_membership(id, unavailable, unavailable);
            }
        }
        if (rows.empty() && draft->application_ids.empty()) {
            App::Notify("There are no installed titles."_i18n);
            return;
        }
        App::Push(std::move(sidebar));
    }

    void BeginReorder() {
        m_begin_reorder = false;
        m_before_reorder = m_groups;
        m_before_reorder_index = m_index;
        m_normal_actions = GetActions();
        RemoveActions();
        SetTitle("Choose a group to move"_i18n);
        SetAction(Button::A, Action{"Select"_i18n, [this] {
            m_pick_reorder_item = true;
        }});
        SetAction(Button::B, Action{"Cancel"_i18n, [this] {
            m_finish_reorder = false;
        }});
    }

    void ConfirmReorderItem() {
        m_pick_reorder_item = false;
        m_reorder_item_confirmed = true;
        SetTitle("Move group with arrows"_i18n);
        SetAction(Button::A, Action{"Save order"_i18n, [this] {
            m_finish_reorder = true;
        }});
    }

    void MoveGroup(s64 delta) {
        const auto next = m_index + delta;
        if (next < 0 || next >= static_cast<s64>(m_groups.size())) {
            return;
        }
        std::swap(m_groups[m_index], m_groups[next]);
        m_index = next;
        RevealPreviewItem(*m_list, m_index);
        App::PlaySoundEffect(SoundEffect::Focus);
    }

    void FinishReorder() {
        const auto save = *m_finish_reorder;
        m_finish_reorder.reset();
        if (save && !WriteGroups(m_groups)) {
            App::Notify("Could not save groups."_i18n);
            return;
        }
        if (!save) {
            m_groups = std::move(*m_before_reorder);
            m_index = m_before_reorder_index;
        }
        m_before_reorder.reset();
        m_pick_reorder_item = false;
        m_reorder_item_confirmed = false;
        RemoveActions();
        for (const auto& [button, action] : m_normal_actions) {
            SetAction(button, action);
        }
        m_normal_actions.clear();
        SetTitle("Groups"_i18n);
        RefreshActions();
    }

    void Delete() {
        const auto index = m_index;
        App::Push<OptionBox>("Delete group?"_i18n + "\n" + m_groups[index].name,
            "Cancel"_i18n, "Delete"_i18n, 0, [this, index](auto option) {
                if (option && *option == 1) {
                    auto candidate = m_groups;
                    candidate.erase(candidate.begin() + index);
                    Commit(std::move(candidate));
                }
            });
    }

    auto Commit(Groups candidate) -> bool {
        if (!WriteGroups(candidate)) {
            App::Notify("Could not save groups."_i18n);
            return false;
        }
        m_groups = std::move(candidate);
        RefreshActions();
        return true;
    }

    Groups m_groups;
    std::unordered_map<std::string, GroupIconTexture> m_icons;
    std::unique_ptr<List> m_list;
    s64 m_index{};
    bool m_read_error{};
    bool m_begin_reorder{};
    bool m_pick_reorder_item{};
    bool m_reorder_item_confirmed{};
    s64 m_before_reorder_index{};
    std::optional<Groups> m_before_reorder;
    std::optional<bool> m_finish_reorder;
    Actions m_normal_actions;
};

} // namespace

auto CreateGroupsMenu(u32 flags) -> std::unique_ptr<MenuBase> {
    return std::make_unique<GroupsMenu>(flags);
}

} // namespace sphaira::ui::menu::homebrew
