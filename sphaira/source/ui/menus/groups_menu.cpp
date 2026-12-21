#include "ui/menus/groups_menu.hpp"
#include "app.hpp"
#include "fs.hpp"

#include "ui/menus/homebrew.hpp"
#include "ui/menus/game_menu.hpp"
#include "ui/menus/file_picker.hpp"

#include "ui/sidebar.hpp"
#include "ui/option_box.hpp"
#include "ui/nvg_util.hpp"

#include "utils/core.hpp"
#include "owo.hpp"

#include "defines.hpp"
#include "i18n.hpp"
#include "swkbd.hpp"
#include "image.hpp"
#include "platform.hpp"

#include <minIni.h>
#include <yyjson.h>
#include <stb_image.h>
#include <array>
#include <utility>
#include <algorithm>
#include <charconv>
#include <optional>
#include <unordered_map>

namespace sphaira::ui::menu::groups {
namespace {

using grid::PREVIEW_ICON;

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

void CleanupGroupIcons(fs::FsNativeSd& sd, const Groups& groups) {
    std::vector<FsDirectoryEntry> files;
    {
        fs::Dir dir;
        if (R_FAILED(sd.OpenDirectory(GROUP_ICON_DIR, FsDirOpenMode_ReadFiles | FsDirOpenMode_NoFileSize, &dir)) ||
            R_FAILED(dir.ReadAll(files)) || files.empty()) {
            return;
        }
    }

    const auto backup = ReadGroups(sd, GROUPS_BACKUP);
    if (!backup) {
        return;
    }
    for (const auto& file : files) {
        const std::string_view name = file.name;
        if (!ValidGroupIconName(name) ||
            std::ranges::find(groups, name, &Group::icon_name) != groups.end() ||
            std::ranges::find(*backup, name, &Group::icon_name) != backup->end()) {
            continue;
        }
        const auto path = GroupIconPath(name);
        const auto bytes = ReadGroupIconFile(sd, path);
        if (!bytes.empty() && GroupIconName(bytes) == name) {
            sd.DeleteFile(path);
        }
    }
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
    CleanupGroupIcons(sd, groups);
    return true;
}

auto IsForwarder(u64 id) -> bool {
    return (id & 0x0500000000000000ULL) == 0x0500000000000000ULL;
}

auto NroIcon(const fs::FsPath& path, u64 size, u64 offset) -> ImageResult {
    if (!size || !offset) {
        return {};
    }
    return ImageLoadIcon(nro_get_icon(path, size, offset));
}

auto TitleIcon(u64 id) -> ImageResult {
    const auto* data = title::Get(id);
    return data && !data->icon.empty() ? ImageLoadFromMemory(data->icon, ImageFlag_JPEG) : ImageResult{};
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
    std::string key;
    std::string name;
    std::string author;
    std::string detail;
    std::optional<NroEntry> nro;
    std::optional<u64> application_id;
    bool available{};
    bool image_checked{};
    int image{};
    bool favorite{};
};

class MixedGroupMenu final : public grid::Menu {
public:
    using SaveDisplay = std::function<bool(const GroupDisplaySettings&)>;

    explicit MixedGroupMenu(const Group& group, SaveDisplay save_display)
    : grid::Menu{group.name, MenuFlag_None}
    , m_save_display{std::move(save_display)}
    , m_display{group.display} {
        SetAction(Button::B, Action{"Back"_i18n, [this] {
            if (m_move_start) {
                m_toggle_move = true;
            } else {
                SetPop();
            }
        }});
        OnLayoutChange(m_list, grid::LayoutType_GridPreview);

        if (!group.paths.empty()) {
            auto catalog = homebrew::ScanCatalogForGroups(true);
            for (const auto& path : group.paths) {
                const auto it = std::ranges::find_if(catalog, [&](const auto& nro) { return nro.path == path.c_str(); });
                if (it == catalog.end()) {
                    m_entries.push_back({path, path.substr(path.find_last_of('/') + 1), path, "Unavailable"_i18n, {}, {}});
                    continue;
                }
                const auto cores = ini_getl(it->path, "cpu_cores", 3, App::PLAYLOG_PATH);
                it->hbini.core_mode = cores == 4 ? CpuCoreMode::Four : CpuCoreMode::Three;
                m_entries.push_back({path, it->GetName(), it->GetAuthor(), homebrew::FormatVersion(*it),
                    std::move(*it), {}, true});
            }
        }
        std::ranges::sort(m_entries, [](const auto& lhs, const auto& rhs) {
            return strcasecmp(lhs.name.c_str(), rhs.name.c_str()) < 0;
        });

        if constexpr (!platform::IsSwitch2) {
            m_title_ready = !group.application_ids.empty() && R_SUCCEEDED(title::Init());
        }
        const auto installed = m_title_ready ? InstalledIds() : std::nullopt;
        for (const auto id : group.application_ids) {
            const auto available = installed && std::ranges::find(*installed, id) != installed->end();
            const auto* data = available ? title::Get(id) : nullptr;
            const auto name = data && *data->lang.name ? std::string(data->lang.name) : FormatTitleId(id);
            const auto author = data ? data->lang.author : "";
            const auto label = IsForwarder(id) ? "Forwarder"_i18n : "Installed title"_i18n;
            m_entries.push_back({"title:" + FormatTitleId(id), name, author, available ? label : "Unavailable"_i18n,
                {}, id, available});
        }
        for (auto& entry : m_entries) {
            m_default_order.push_back(entry.key);
            entry.favorite = std::ranges::find(m_display.favorites, entry.key) != m_display.favorites.end();
        }
        SortItems();
        if (m_entries.size() > 1) {
            SetAction(Button::X, Action{"Edit"_i18n, [this] { m_toggle_move = true; }});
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
        return "Collections";
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        const auto count = static_cast<s64>(m_entries.size());
        if (count > 1 && HandleDrag(*touch, count)) {
            return;
        }
        MenuBase::Update(controller, touch);
        if (std::exchange(m_toggle_move, false)) {
            if (m_move_start) {
                FinishMove();
            } else {
                BeginMove(m_index);
            }
            return;
        }
        if (m_move_start) {
            const auto row = m_list->GetRow();
            if (controller->GotDown(Button::LEFT)) {
                MoveTo(m_index - 1);
            } else if (controller->GotDown(Button::RIGHT)) {
                MoveTo(m_index + 1);
            } else if (controller->GotDown(Button::UP) && m_index >= row) {
                MoveTo(m_index - row);
            } else if (controller->GotDown(Button::DOWN) && m_index / row < (count - 1) / row) {
                MoveTo(m_index + row);
            }
            return;
        }
        auto index = m_index;
        if (StepGridHorizontally(*m_list, *controller, index, count)) {
            App::PlaySoundEffect(SoundEffect::Focus);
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
            const auto name = entry.favorite ? std::string("\u2605 ") + entry.name : entry.name;
            const auto icon = DrawEntryNoImage(vg, theme, grid::LayoutType_GridPreview, v, selected, name.c_str(), "", "");
            if (selected && m_move_start) {
                gfx::drawRect(vg, icon, theme->GetColour(ThemeEntryID_TEXT_SELECTED), 7.f);
                if (!m_drag) {
                    DrawItemIcon(vg, entry, {icon.x + 5, icon.y + 5, icon.w - 10, icon.h - 10}, 4);
                }
            } else {
                DrawItemIcon(vg, entry, icon, 5);
            }
            if (entry.nro && entry.nro->HasAbiWarning() && platform::ShowsAbiWarning &&
                App::GetApp()->m_show_abi_warning.Get()) {
                const auto size = std::clamp(icon.w * 0.16f, 20.f, 28.f);
                gfx::drawWarning(vg, v.x + v.w - size - 6.f, icon.y + icon.h - size, size);
            }
        });

        if (m_drag) {
            const auto x = m_drag->x - 60.f;
            const auto y = m_drag->y - 82.f;
            gfx::drawRect(vg, x - 5, y - 5, 130, 130, theme->GetColour(ThemeEntryID_TEXT_SELECTED), 9.f);
            DrawItemIcon(vg, m_entries[m_index], {x, y, 120, 120}, 6);
        }

        if (!m_entries.empty()) {
            const auto& entry = m_entries[m_index];
            DrawItemIcon(vg, entry, PREVIEW_ICON, 8);
            if (entry.available) {
                RenderPreviewText(vg, theme, entry.name.c_str(), entry.author.c_str(), entry.detail.c_str());
            } else {
                constexpr auto align = NVG_ALIGN_LEFT | NVG_ALIGN_TOP;
                constexpr auto x = PREVIEW_ICON.x;
                constexpr auto y = PREVIEW_ICON.y + PREVIEW_ICON.h + 16.f;
                m_missing_name.Draw(vg, true, x, y, PREVIEW_ICON.w, 28.f, align, theme->GetColour(ThemeEntryID_TEXT), entry.name);
                m_missing_path.Draw(vg, true, x, y + 42.f, PREVIEW_ICON.w, 20.f, align, theme->GetColour(ThemeEntryID_TEXT_INFO), entry.author);
                gfx::drawText(vg, x, y + 74.f, 20.f, theme->GetColour(ThemeEntryID_ERROR), entry.detail.c_str(), align);
            }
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
            return std::pair{!entry.favorite, std::ranges::find(order, entry.key) - order.begin()};
        };
        std::ranges::stable_sort(m_entries, {}, position);
    }

    void FocusItem(const std::string& key) {
        const auto it = std::ranges::find(m_entries, key, &GroupGridEntry::key);
        if (it == m_entries.end()) {
            return;
        }

        const auto index = static_cast<s64>(it - m_entries.begin());
        RevealGridItem(*m_list, index);
        Select(index);
    }

    void BeginMove(s64 index) {
        m_move_start = index;
        RemoveAction(Button::R3);
        m_actions.at(Button::X).m_hint = "Done"_i18n;
        SetTitleSubHeading("Move item"_i18n);
        Select(index);
    }

    void MoveTo(s64 index) {
        const auto pinned = std::ranges::count_if(m_entries, &GroupGridEntry::favorite);
        const auto last = static_cast<s64>(m_entries.size()) - 1;
        const auto target = m_entries[m_index].favorite
            ? std::clamp<s64>(index, 0, pinned - 1) : std::clamp<s64>(index, pinned, last);
        if (target == m_index) {
            return;
        }

        auto first = m_entries.begin();
        if (target > m_index) {
            std::rotate(first + m_index, first + m_index + 1, first + target + 1);
        } else {
            std::rotate(first + target, first + m_index, first + m_index + 1);
        }
        RevealGridItem(*m_list, target);
        Select(target);
        App::PlaySoundEffect(SoundEffect::Focus);
    }

    void FinishMove() {
        if (m_index != *m_move_start) {
            auto display = m_display;
            display.order = ItemOrder();
            std::vector<std::string> section;
            for (const auto& entry : m_entries) {
                if (entry.favorite == m_entries[m_index].favorite) {
                    section.push_back(entry.key);
                }
            }
            auto next = section.begin();
            for (auto& key : display.order) {
                if (next != section.end() && std::ranges::find(section, key) != section.end()) {
                    key = *next++;
                }
            }
            if (m_save_display(display)) {
                m_display = std::move(display);
            } else {
                MoveTo(*m_move_start);
            }
        }

        m_move_start.reset();
        m_actions.at(Button::X).m_hint = "Edit"_i18n;
        SetAction(Button::R3, Action{"Favorite"_i18n, [this] { ToggleFavorite(); }});
        SetTitleSubHeading("");
        Select(m_index);
    }

    auto HandleDrag(const TouchInfo& touch, s64 count) -> bool {
        if (!touch.is_touching) {
            m_pressed.reset();
            if (!m_drag) {
                return false;
            }
            m_drag.reset();
            FinishMove();
            return true;
        }

        if (!m_drag) {
            if (!touch.is_tap) {
                m_pressed.reset();
                return false;
            }
            const auto hit = m_list->GridIndexAt(touch, count);
            if (!hit || hit != m_pressed) {
                m_pressed = hit;
                m_hold_time.Update();
                return false;
            }
            if (m_hold_time.GetMs() < 420) {
                return false;
            }
            if (m_move_start && *hit != m_index) {
                FinishMove();
            }
            if (!m_move_start) {
                BeginMove(*hit);
            }
            App::PlaySoundEffect(SoundEffect::Focus);
            m_edge_time.Update();
        }

        m_drag = Vec2{static_cast<float>(touch.cur.x), static_cast<float>(touch.cur.y)};
        const auto bounds = m_list->GetPos();
        if (touch.in_range(bounds) && m_edge_time.GetMs() >= 320) {
            const auto step = m_list->GetMaxY();
            const auto rows = (count + m_list->GetRow() - 1) / m_list->GetRow();
            const auto max_y = std::max<s64>(0, rows - m_list->GetPage() / m_list->GetRow()) * step;
            if (m_drag->y < bounds.y + 36.f) {
                m_list->SetYoff(std::max(0.f, m_list->GetYoff() - step));
                m_edge_time.Update();
            } else if (m_drag->y > bounds.y + bounds.h - 36.f) {
                m_list->SetYoff(std::min(max_y, m_list->GetYoff() + step));
                m_edge_time.Update();
            }
        }
        if (const auto target = m_list->GridIndexAt(touch, count)) {
            MoveTo(*target);
        }
        return true;
    }

    void ToggleFavorite() {
        auto& entry = m_entries[m_index];
        auto display = m_display;
        const auto key = entry.key;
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
        if (!m_move_start && !m_entries.empty() && m_entries[index].available) {
            SetAction(Button::A, Action{"Launch"_i18n, [this] { Launch(); }});
        } else {
            RemoveAction(Button::A);
        }
        SetSubHeading(std::to_string(m_entries.empty() ? 0 : m_index + 1) + " / " + std::to_string(m_entries.size()));
        const auto warning = !m_entries.empty() && m_entries[index].nro && m_entries[index].nro->HasAbiWarning()
            && platform::ShowsAbiWarning && App::GetApp()->m_show_abi_warning.Get();
        SetTitleWarning(warning ? "ABI warning: compatibility issues"_i18n : "");
    }

    void DrawItemIcon(NVGcontext* vg, const GroupGridEntry& entry, const Vec4& bounds, float radius) {
        if (entry.available) {
            gfx::drawImage(vg, bounds, entry.image > 0 ? entry.image : App::GetDefaultImage(), radius);
        } else {
            DrawElement(bounds, ThemeEntryID_ICON_FILE);
            gfx::drawWarning(vg, bounds.x + bounds.w * .7f, bounds.y + bounds.h * .7f, bounds.w * .26f);
        }
    }

    static void LoadImage(GroupGridEntry& entry, NVGcontext* vg) {
        entry.image_checked = true;
        if (!entry.available) {
            return;
        }
        const auto image = entry.nro
            ? NroIcon(entry.nro->path, entry.nro->icon_size, entry.nro->icon_offset)
            : TitleIcon(*entry.application_id);
        if (!image.data.empty()) {
            entry.image = nvgCreateImageRGBA(vg, image.w, image.h, 0, image.data.data());
        }
    }

    void Launch() {
        if (m_move_start || m_entries.empty()) {
            return;
        }
        const auto& entry = m_entries[m_index];
        if (!entry.available) {
            App::Notify("This title is unavailable."_i18n);
            return;
        }
        if (entry.nro) {
            const auto& nro = *entry.nro;
            const auto is_low39 = nro.xenosphere_layout == XenosphereLayout::Low39;
            const auto launch = [path = nro.path, core_mode = nro.hbini.core_mode, is_32bit = nro.is_32bit, is_low39] {
                const auto rc = App::CanSetCpuCores() || is_32bit || is_low39
                    ? nro_launch(path, {}, core_mode) : nro_launch(path);
                App::PushErrorBox(rc, "Failed to launch homebrew"_i18n);
            };
            if (nro.is_32bit || is_low39) {
                if (platform::SupportsForwarders && App::IsApplet()) {
                    const auto path = nro.path;
                    const auto name = std::string{nro.GetName()};
                    App::Push<ui::OptionBox>(
                        (nro.is_32bit
                            ? "32-bit homebrew cannot run in Applet Mode."_i18n
                            : "This homebrew requires Application Mode."_i18n) + "\n\n" +
                        i18n::Reorder("Install a HOME Menu forwarder for ", name) + '?',
                        "Cancel"_i18n, "Install Forwarder"_i18n, 1, [path](auto op_index){
                            if (op_index && *op_index) {
                                homebrew::Menu::ShowForwarderForm(path);
                            }
                        }
                    );
                } else {
                    offer_forwarder_update(launch);
                }
            } else {
                launch();
            }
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
    ScrollingText m_missing_name{};
    ScrollingText m_missing_path{};
    std::optional<s64> m_move_start;
    std::optional<s64> m_pressed;
    std::optional<Vec2> m_drag;
    TimeStamp m_hold_time;
    TimeStamp m_edge_time;
    bool m_toggle_move{};
    s64 m_index{};
    bool m_title_ready{};
};

using SaveGroup = std::function<bool()>;

class MembershipSidebar final : public FormSidebar {
    using LoadIcon = std::function<ImageResult()>;

    class Row final : public SidebarEntryBool {
    public:
        Row(const std::string& name, const std::string& detail, bool included, const Callback& toggle,
            LoadIcon load, MembershipSidebar& sidebar)
        : SidebarEntryBool{name, included, toggle}
        , m_detail{detail}, m_load{std::move(load)}, m_sidebar{sidebar} {}

        ~Row() override {
            FreeImage();
        }

        void FreeImage() {
            if (m_image > 0) {
                nvgDeleteImage(App::GetVg(), m_image);
                m_image = 0;
            }
        }

        void OnFocusLost() noexcept override {
            SidebarEntryBool::OnFocusLost();
            m_scroll_detail.Reset();
        }

        void DrawLabel(NVGcontext* vg, Theme* theme, const Vec4& bounds) override {
            visible = true;
            if (m_load && !m_image && m_sidebar.m_budget > 0) {
                --m_sidebar.m_budget;
                const auto image = m_load();
                if (!image.data.empty()) {
                    m_image = nvgCreateImageRGBA(vg, image.w, image.h, 0, image.data.data());
                }
                if (m_image > 0) {
                    m_sidebar.m_loaded.push_back(this);
                } else {
                    m_load = {};
                }
            }

            const auto cy = bounds.y + bounds.h / 2;
            gfx::drawImage(vg, bounds.x, cy - 26.f, 52.f, 52.f, m_image > 0 ? m_image : App::GetDefaultImage(), 5);
            constexpr auto align = NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE;
            m_scolling_title.Draw(vg, HasFocus(), bounds.x + 64.f, cy - 12.f, bounds.w - 64.f, 20.f, align,
                theme->GetColour(HasFocus() ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT), m_title);
            m_scroll_detail.Draw(vg, HasFocus(), bounds.x + 64.f, cy + 13.f, bounds.w - 64.f, 16.f, align,
                theme->GetColour(ThemeEntryID_TEXT_INFO), m_detail);
        }

        bool visible{};

    private:
        std::string m_detail;
        LoadIcon m_load;
        MembershipSidebar& m_sidebar;
        ScrollingText m_scroll_detail{};
        int m_image{};
    };

public:
    MembershipSidebar(const std::string& title, SidebarEntryTextBase* count, GroupDisplaySettings& display, const SaveGroup& save)
    : FormSidebar{title}, m_count{count}, m_display{display}, m_save{save} {}

    ~MembershipSidebar() override {
        if (m_titles) {
            title::Exit();
        }
    }

    auto InitTitles() -> bool {
        m_titles = R_SUCCEEDED(title::Init());
        return m_titles;
    }

    template<typename T>
    void AddItem(std::vector<T>& members, const T& key, const std::string& name,
        const std::string& detail, LoadIcon load = {}) {
        const auto included = std::ranges::find(members, key) != members.end();
        Add<Row>(name, detail, included, [this, &members, key](bool& enabled) {
            if (enabled) {
                members.push_back(key);
            } else {
                std::erase(members, key);
                const auto item = [&] {
                    if constexpr (std::same_as<T, u64>) {
                        return "title:" + FormatTitleId(key);
                    } else {
                        return key;
                    }
                }();
                std::erase(m_display.favorites, item);
                std::erase(m_display.order, item);
            }
            if (!m_save()) {
                enabled = !enabled;
                return;
            }
            m_count->SetValue(std::to_string(members.size()));
        }, std::move(load), *this);
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        std::erase_if(m_loaded, [](Row* row) {
            if (row->visible) {
                return false;
            }
            row->FreeImage();
            return true;
        });
        FormSidebar::Update(controller, touch);
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        for (auto* row : m_loaded) {
            row->visible = false;
        }
        m_budget = 2;
        FormSidebar::Draw(vg, theme);
    }

private:
    SidebarEntryTextBase* m_count;
    GroupDisplaySettings& m_display;
    SaveGroup m_save;
    std::vector<Row*> m_loaded;
    int m_budget{};
    bool m_titles{};
};

void DrawFolder(NVGcontext* vg, Theme* theme, const Vec4& bounds, std::span<const int> covers = {}) {
    if (!theme->default_folder) {
        DrawElement(bounds, ThemeEntryID_ICON_FOLDER);
    } else {
        const auto& tint = theme->elements[ThemeEntryID_ICON_COLOUR];
        nvgSave(vg);
        nvgTranslate(vg, bounds.x, bounds.y);
        nvgScale(vg, bounds.w / 50.f, bounds.h / 50.f);
        nvgBeginPath(vg);
        nvgMoveTo(vg, 3, 17);
        nvgLineTo(vg, 3, 6);
        nvgQuadTo(vg, 3, 5, 4, 5);
        nvgLineTo(vg, 14, 5);
        nvgLineTo(vg, 18, 9);
        nvgLineTo(vg, 46, 9);
        nvgQuadTo(vg, 47, 9, 47, 10);
        nvgLineTo(vg, 47, 17);
        nvgRoundedRect(vg, 3, 14, 44, 31, 1.5f);
        nvgLineJoin(vg, NVG_ROUND);
        nvgStrokeWidth(vg, 2.f);
        nvgStrokeColor(vg, tint.type == ElementType::Colour ? tint.colour : nvgRGB(255, 255, 255));
        nvgStroke(vg);
        nvgRestore(vg);
    }

    const auto size = bounds.w * .41f;
    for (int i = static_cast<int>(covers.size()) - 1; i >= 0; --i) {
        const auto side = covers.size() == 2 ? (i ? 0.62f : -0.62f) : (i == 0 ? 0.f : i == 1 ? -1.f : 1.f);
        nvgSave(vg);
        nvgTranslate(vg, bounds.x + bounds.w * (.5f + side * .165f), bounds.y + bounds.h * .59f);
        nvgRotate(vg, side * .12f);
        const auto edge = size * .535f;
        gfx::drawRect(vg, -edge, -edge, 2 * edge, 2 * edge, theme->GetColour(ThemeEntryID_SIDEBAR), size * .1f);
        gfx::drawImage(vg, -size / 2, -size / 2, size, size, covers[i], size * .08f);
        nvgRestore(vg);
    }
}

void DrawCollectionIcon(NVGcontext* vg, Theme* theme, const Vec4& bounds, int image) {
    if (image <= 0) {
        DrawFolder(vg, theme, bounds);
        return;
    }
    int w{}, h{};
    nvgImageSize(vg, image, &w, &h);
    const auto scale = std::min(bounds.w / w, bounds.h / h);
    const auto width = w * scale;
    const auto height = h * scale;
    gfx::drawImage(vg, {bounds.x + (bounds.w - width) / 2.f,
        bounds.y + (bounds.h - height) / 2.f, width, height}, image, 5);
}

class IconSidebar final : public Sidebar {
public:
    IconSidebar(Group& draft, SidebarEntryTextBase* field, const SaveGroup& save)
    : Sidebar{"Collection icon"_i18n, "", Side::LEFT, 540.f, 350.f}
    , m_custom{!draft.icon_name.empty()} {
        if (m_custom) {
            fs::FsNativeSd sd;
            const auto icon = LoadGroupIcon(ReadGroupIconFile(sd, GroupIconPath(draft.icon_name)));
            if (!icon.data.empty()) {
                m_image = nvgCreateImageRGBA(App::GetVg(), icon.w, icon.h, 0, icon.data.data());
            }
        }

        Add<SidebarEntryCallback>("Choose image…"_i18n, [this, &draft, field, save] {
            App::Push<filebrowser::picker::Menu>(
                [this, &draft, field, save](const fs::FsPath& path) {
                    fs::FsStdio fs;
                    auto bytes = ReadGroupIconFile(fs, path);
                    if (LoadGroupIcon(bytes).data.empty()) {
                        App::Notify("Choose a valid PNG or JPEG up to 1024 × 1024 and 4 MiB."_i18n);
                        return false;
                    }
                    const auto name = GroupIconName(bytes);
                    if (!StoreGroupIcon(name, bytes)) {
                        App::Notify("Could not save collection icon."_i18n);
                        return false;
                    }
                    draft.icon_name = name;
                    if (!save()) {
                        return false;
                    }
                    field->SetValue("Custom"_i18n);
                    SetPop();
                    return true;
                }, std::vector<std::string>{"png", "jpg", "jpeg"});
        }, false, "PNG or JPEG, up to 1024 × 1024 and 4 MiB."_i18n);
        auto* restore = Add<SidebarEntryCallback>("Restore default collection icon"_i18n, [this, &draft, field, save] {
            draft.icon_name.clear();
            if (save()) {
                field->SetValue("Default"_i18n);
                SetPop();
            }
        });
        restore->Depends([this] { return m_custom; }, "");
    }

    ~IconSidebar() override {
        if (m_image > 0) {
            nvgDeleteImage(App::GetVg(), m_image);
        }
    }

    void Draw(NVGcontext* vg, Theme* theme) override {
        Sidebar::Draw(vg, theme);
        const auto cx = m_pos.x + m_pos.w / 2;
        DrawCollectionIcon(vg, theme, {cx - 84.f, 110.f, 168.f, 168.f}, m_image);
        const auto label = m_custom ? "Custom"_i18n : "Default"_i18n;
        gfx::drawText(vg, cx, 305.f, 19.f, theme->GetColour(ThemeEntryID_TEXT_INFO),
            label.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_MIDDLE);
    }

private:
    bool m_custom;
    int m_image{};
};

class GroupsMenu final : public grid::Menu {
public:
    explicit GroupsMenu(u32 flags)
    : grid::Menu{"Collections"_i18n, flags}
    {
        OnLayoutChange(m_list, grid::LayoutType_GridPreview);
        if (!(flags & MenuFlag_Tab)) {
            SetAction(Button::B, Action{"Back"_i18n, [this] { SetPop(); }});
        }
        SetAction(Button::X, Action{"Manage collections"_i18n, [this] { Manage(); }});
    }

    ~GroupsMenu() override {
        m_previews.clear();
        if (m_title_ready) {
            title::Exit();
        }
        ClearGroupIcons();
    }

    auto GetShortTitle() const -> const char* override {
        return "Collections";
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
        if (m_title_ready) {
            m_installed = InstalledIds();
        }
        std::erase_if(m_previews, [this](const auto& item) { return item.first >= m_groups.size(); });
        for (auto& [index, preview] : m_previews) {
            preview.Sync(m_groups[index], [&](const auto& item) {
                return item.second
                    ? !m_installed || std::ranges::find(*m_installed, item.second) != m_installed->end()
                    : sd.FileExists(item.first);
            });
        }
        RefreshActions();
        if (auto action = m_actions.find(Button::X); action != m_actions.end()) {
            action->second.m_hint = m_read_error ? std::string{} : "Manage collections"_i18n;
        }
    }

    void OnFocusLost() override {
        MenuBase::OnFocusLost();
        if (auto action = m_actions.find(Button::X); action != m_actions.end()) {
            action->second.m_hint.clear();
        }
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        std::erase_if(m_previews, [](const auto& item) { return !item.second.visible; });
        if (m_pending_icon_eviction) {
            const auto icon = m_icons.find(*m_pending_icon_eviction);
            if (icon != m_icons.end()) {
                if (icon->second.image > 0) {
                    nvgDeleteImage(App::GetVg(), icon->second.image);
                }
                m_icons.erase(icon);
            }
            m_pending_icon_eviction.reset();
        }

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

        const auto count = m_groups.empty() && !m_read_error ? 1 : static_cast<s64>(m_groups.size());
        if (StepGridHorizontally(*m_list, *controller, m_index, count)) {
            App::PlaySoundEffect(SoundEffect::Focus);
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
        if (m_read_error) {
            gfx::drawText(vg, 90.f, 133.f, 23.f, theme->GetColour(ThemeEntryID_TEXT_INFO),
                "Could not read the collections file."_i18n.c_str());
            return;
        }
        if (m_groups.empty()) {
            m_list->Draw(vg, theme, 1, [](auto* vg, auto* theme, const Vec4& v, s64) {
                const Vec4 square{v.x, v.y, v.w, v.w};
                gfx::drawRectOutline(vg, theme, 4.f, square);
                const auto x = v.x + v.w / 2;
                const auto y = v.y + v.w / 2;
                const auto colour = theme->GetColour(ThemeEntryID_TEXT_SELECTED);
                gfx::drawRect(vg, x - 24, y - 3, 48, 6, colour, 3);
                gfx::drawRect(vg, x - 3, y - 24, 6, 48, colour, 3);
            });
            return;
        }

        m_cover_budget = 2;
        for (auto& [index, preview] : m_previews) {
            preview.visible = false;
        }
        const auto& group = m_groups[m_index];
        const auto count = group.paths.size() + group.application_ids.size();
        const auto count_text = std::to_string(count) +
            (count == 1 ? " item"_i18n : " items"_i18n);
        DrawGroupIcon(vg, theme, PREVIEW_ICON, m_index);
        RenderPreviewText(vg, theme, group.name.c_str(), count_text.c_str(), nullptr, 24.f);

        m_list->Draw(vg, theme, m_groups.size(), [this](auto* vg, auto* theme, const Vec4& v, s64 index) {
            const auto selected = index == m_index;
            const auto& group = m_groups[index];
            const auto icon = DrawEntryNoImage(vg, theme, grid::LayoutType_GridPreview, v, selected,
                group.name.c_str(), "", "");
            DrawGroupIcon(vg, theme, icon, index);
        });
    }

private:
    struct FolderPreview {
        using Item = std::pair<std::string, u64>;

        explicit FolderPreview(const Group& group) : items{Items(group)} {}
        FolderPreview(const FolderPreview&) = delete;

        ~FolderPreview() {
            for (size_t i = 0; i < count; ++i) {
                nvgDeleteImage(App::GetVg(), covers[i]);
            }
        }

        static auto Items(const Group& group) -> std::vector<Item> {
            std::vector<Item> items;
            for (const auto id : group.application_ids) {
                items.emplace_back("title:" + FormatTitleId(id), id);
            }
            for (const auto& path : group.paths) {
                items.emplace_back(path, 0);
            }
            const auto& display = group.display;
            std::ranges::stable_sort(items, {}, [&](const auto& item) {
                const auto pinned = std::ranges::find(display.favorites, item.first) != display.favorites.end();
                return std::pair{!pinned, std::ranges::find(display.order, item.first)};
            });
            return items;
        }

        // keeps the covers already shown, unless their item is gone.
        void Sync(const Group& group, const std::function<bool(const Item&)>& available = {}) {
            auto updated = Items(group);
            size_t kept{};
            for (size_t i = 0; i < count; ++i) {
                const auto start = updated.begin() + kept;
                const auto it = std::find(start, updated.end(), items[i]);
                if (it == updated.end() || (available && !available(*it))) {
                    nvgDeleteImage(App::GetVg(), covers[i]);
                    continue;
                }
                std::rotate(start, it, it + 1);
                covers[kept++] = covers[i];
            }
            items = std::move(updated);
            count = next = kept;
        }

        auto HasSameCovers(const Group& group) const -> bool {
            const auto updated = Items(group);
            return updated.size() == items.size() && std::equal(items.begin(), items.begin() + next, updated.begin());
        }

        // the first count items are the ones in covers.
        std::vector<Item> items;
        std::array<int, 3> covers{};
        size_t count{};
        size_t next{};
        bool visible{};
    };

    auto LoadCover(const std::string& key, u64 id) -> ImageResult {
        if (!id) {
            if (key.size() >= PATH_MAX) {
                return {};
            }
            return ImageLoadIcon(nro_get_icon(key));
        }
        if constexpr (!platform::IsSwitch2) {
            if (!m_title_ready) {
                m_title_ready = R_SUCCEEDED(title::Init());
                if (m_title_ready) {
                    m_installed = InstalledIds();
                }
            }
            if (m_installed && std::ranges::find(*m_installed, id) != m_installed->end()) {
                return TitleIcon(id);
            }
        }
        return {};
    }

    void DrawFolderPreview(NVGcontext* vg, Theme* theme, const Vec4& bounds, size_t index) {
        auto& preview = m_previews.try_emplace(index, m_groups[index]).first->second;
        preview.visible = true;
        while (m_cover_budget && preview.count < preview.covers.size() && preview.next < preview.items.size()) {
            --m_cover_budget;
            const auto& [name, id] = preview.items[preview.next++];
            auto icon = LoadCover(name, id);
            if (icon.data.empty()) {
                continue;
            }
            if (std::max(icon.w, icon.h) > 160) {
                icon = ImageResize(icon.data, icon.w, icon.h, 160, 160);
            }
            if (!icon.data.empty()) {
                const auto image = nvgCreateImageRGBA(vg, icon.w, icon.h, 0, icon.data.data());
                if (image > 0) {
                    std::swap(preview.items[preview.count], preview.items[preview.next - 1]);
                    preview.covers[preview.count++] = image;
                }
            }
        }
        DrawFolder(vg, theme, bounds, std::span(preview.covers).first(preview.count));
    }

    struct GroupIconTexture {
        int image{};
        u64 last_used{};
    };

    void ClearGroupIcons() {
        for (const auto& [name, icon] : m_icons) {
            if (icon.image > 0) {
                nvgDeleteImage(App::GetVg(), icon.image);
            }
        }
        m_icons.clear();
    }

    void DrawGroupIcon(NVGcontext* vg, Theme* theme, const Vec4& bounds, size_t index) {
        const auto& group = m_groups[index];
        if (group.icon_name.empty()) {
            DrawFolderPreview(vg, theme, bounds, index);
            return;
        }

        auto found = m_icons.find(group.icon_name);
        if (found == m_icons.end()) {
            if (m_icons.size() >= GROUP_ICON_CACHE_LIMIT) {
                if (!m_pending_icon_eviction) {
                    const auto least_recently_used = std::ranges::min_element(m_icons, {},
                        [](const auto& item) { return item.second.last_used; });
                    if (least_recently_used != m_icons.end()) {
                        m_pending_icon_eviction = least_recently_used->first;
                    }
                }
                DrawFolder(vg, theme, bounds);
                return;
            }

            fs::FsNativeSd sd;
            const auto bytes = ReadGroupIconFile(sd, GroupIconPath(group.icon_name));
            const auto decoded = LoadGroupIcon(bytes);
            GroupIconTexture icon{};
            if (!decoded.data.empty()) {
                icon.image = nvgCreateImageRGBA(vg, decoded.w, decoded.h, 0, decoded.data.data());
            }
            found = m_icons.emplace(group.icon_name, icon).first;
        }

        found->second.last_used = ++m_icon_use_counter;
        DrawCollectionIcon(vg, theme, bounds, found->second.image);
    }

    void RefreshActions() {
        m_index = std::clamp<s64>(m_index, 0, m_groups.empty() ? 0 : m_groups.size() - 1);
        m_list->SetYoff(0);
        RevealGridItem(*m_list, m_index);
        if (m_read_error) {
            RemoveAction(Button::A);
        } else if (m_groups.empty()) {
            SetAction(Button::A, Action{"New collection"_i18n, [this] { NewCollection(); }});
        } else {
            SetAction(Button::A, Action{"Open"_i18n, [this] { Open(); }});
        }
    }

    void Open() {
        if (!m_groups.empty()) {
            const auto index = m_index;
            const auto& group = m_groups[index];
            App::Push<MixedGroupMenu>(group, [this, index](const GroupDisplaySettings& display) {
                auto candidate = m_groups;
                candidate[index].display = display;
                return Commit(std::move(candidate), true);
            });
        }
    }

    void Manage() {
        if (m_read_error) {
            return;
        }
        auto sidebar = std::make_unique<Sidebar>("Manage collections"_i18n, Sidebar::Side::RIGHT);
        sidebar->Add<SidebarEntryCallback>("New collection"_i18n, [this] { NewCollection(); }, true);
        if (!m_groups.empty()) {
            sidebar->Add<SidebarEntryCallback>("Edit collection"_i18n, [this] { Edit(m_index); }, true);
            if (m_groups.size() > 1) {
                sidebar->Add<SidebarEntryCallback>("Reorder collections"_i18n, [this] { m_begin_reorder = true; }, true);
            }
            sidebar->Add<SidebarEntryCallback>("Delete collection"_i18n, [this] { Delete(); }, true);
        }
        App::Push(std::move(sidebar));
    }

    void NewCollection() {
        const auto label = "Collection name"_i18n;
        std::string name;
        if (R_FAILED(swkbd::ShowText(name, label.c_str(), label.c_str(), "", 1, 48))) {
            return;
        }
        if (name.find_first_not_of(" \t\r\n") == std::string::npos) {
            App::Notify("Enter a collection name."_i18n);
            return;
        }
        auto candidate = m_groups;
        candidate.emplace_back().name = std::move(name);
        if (Commit(std::move(candidate))) {
            m_index = m_groups.size() - 1;
            Edit(m_index);
        }
    }

    void Edit(size_t index) {
        auto draft = std::make_shared<Group>(m_groups[index]);
        const SaveGroup save = [this, draft, index] {
            auto candidate = m_groups;
            candidate[index] = *draft;
            if (!Commit(std::move(candidate))) {
                *draft = m_groups[index];
                return false;
            }
            return true;
        };
        auto editor = std::make_unique<FormSidebar>("Edit collection"_i18n);
        const auto name_label = "Collection name"_i18n;
        editor->Add<SidebarEntryTextInput>(name_label, draft->name, name_label, name_label,
            1, 48, "", [draft, save](auto* input) {
                if (input->GetValue().find_first_not_of(" \t\r\n") == std::string::npos) {
                    App::Notify("Enter a collection name."_i18n);
                } else if (input->GetValue() != draft->name) {
                    draft->name = input->GetValue();
                    save();
                }
                input->SetValue(draft->name);
            });

        auto* icon = editor->Add<SidebarEntryTextBase>("Collection icon"_i18n,
            draft->icon_name.empty() ? "Default"_i18n : "Custom"_i18n, SidebarEntryTextBase::Callback{});
        icon->SetCallback([draft, icon, save] {
            App::Push<IconSidebar>(*draft, icon, save);
        });

        if constexpr (!platform::IsSwitch2) {
            auto* installed = editor->Add<SidebarEntryTextBase>("Installed games and forwarders"_i18n,
                std::to_string(draft->application_ids.size()), SidebarEntryTextBase::Callback{});
            installed->SetCallback([draft, installed, save] { EditInstalled(*draft, installed, save); });
        }
        auto* homebrew = editor->Add<SidebarEntryTextBase>("Homebrew"_i18n,
            std::to_string(draft->paths.size()), SidebarEntryTextBase::Callback{});
        homebrew->SetCallback([draft, homebrew, save] { EditHomebrew(*draft, homebrew, save); });
        App::Push(std::move(editor));
    }

    static void EditHomebrew(Group& draft, SidebarEntryTextBase* count, const SaveGroup& save) {
        auto catalog = homebrew::ScanCatalogForGroups(false);
        if (catalog.empty() && draft.paths.empty()) {
            App::Notify("No homebrew found."_i18n);
            return;
        }
        std::ranges::sort(catalog, [](const auto& lhs, const auto& rhs) {
            return strcasecmp(lhs.GetName(), rhs.GetName()) < 0;
        });
        auto sidebar = std::make_unique<MembershipSidebar>("Homebrew"_i18n, count, draft.display, save);
        for (const auto& entry : catalog) {
            const auto path = entry.path.toString();
            const auto saved = std::ranges::find_if(draft.paths, [&](const auto& p) { return entry.path == p; });
            sidebar->AddItem(draft.paths, saved == draft.paths.end() ? path : *saved, entry.GetName(), path,
                [path, size = entry.icon_size, offset = entry.icon_offset] { return NroIcon(path, size, offset); });
        }
        for (const auto& path : draft.paths) {
            if (std::ranges::none_of(catalog, [&](const auto& entry) { return entry.path == path.c_str(); })) {
                sidebar->AddItem(draft.paths, path, path.substr(path.find_last_of('/') + 1), "Unavailable"_i18n + " · " + path);
            }
        }
        App::Push(std::move(sidebar));
    }

    static void EditInstalled(Group& draft, SidebarEntryTextBase* count, const SaveGroup& save) {
        auto sidebar = std::make_unique<MembershipSidebar>("Installed titles"_i18n, count, draft.display, save);
        const auto error = "Could not read installed titles."_i18n;
        if (!sidebar->InitTitles()) {
            App::Notify(error);
            return;
        }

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

        for (const auto& row : rows) {
            auto detail = FormatTitleId(row.id);
            if (IsForwarder(row.id)) {
                detail = "Forwarder"_i18n + " · " + detail;
            }
            sidebar->AddItem(draft.application_ids, row.id, row.name, detail, [id = row.id] { return TitleIcon(id); });
        }
        for (const auto id : draft.application_ids) {
            if (std::ranges::find(*ids, id) == ids->end()) {
                sidebar->AddItem(draft.application_ids, id, "Unavailable"_i18n, FormatTitleId(id));
            }
        }
        if (rows.empty() && draft.application_ids.empty()) {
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
        SetTitle("Choose a collection to move"_i18n);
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
        SetTitle("Move collection with arrows"_i18n);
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
        m_previews.clear();
        m_index = next;
        RevealGridItem(*m_list, m_index);
        App::PlaySoundEffect(SoundEffect::Focus);
    }

    void FinishReorder() {
        const auto save = *m_finish_reorder;
        m_finish_reorder.reset();
        if (save && !WriteGroups(m_groups)) {
            App::Notify("Could not save collections."_i18n);
            return;
        }
        if (!save) {
            m_groups = std::move(*m_before_reorder);
            m_index = m_before_reorder_index;
        }
        m_previews.clear();
        m_before_reorder.reset();
        m_pick_reorder_item = false;
        m_reorder_item_confirmed = false;
        RemoveActions();
        for (const auto& [button, action] : m_normal_actions) {
            SetAction(button, action);
        }
        m_normal_actions.clear();
        SetTitle("Collections"_i18n);
        RefreshActions();
    }

    void Delete() {
        const auto index = m_index;
        App::Push<OptionBox>("Delete collection?"_i18n + "\n" + m_groups[index].name,
            "Cancel"_i18n, "Delete"_i18n, 0, [this, index](auto option) {
                if (option && *option == 1) {
                    auto candidate = m_groups;
                    candidate.erase(candidate.begin() + index);
                    Commit(std::move(candidate));
                }
            });
    }

    auto Commit(Groups candidate, bool reordered = false) -> bool {
        if (!WriteGroups(candidate)) {
            App::Notify("Could not save collections."_i18n);
            return false;
        }
        if (candidate.size() < m_groups.size()) {
            m_previews.clear();
        } else if (const auto it = m_previews.find(m_index); it != m_previews.end()) {
            if (!reordered) {
                it->second.Sync(candidate[m_index]);
            } else if (!it->second.HasSameCovers(candidate[m_index])) {
                m_previews.erase(it);
            }
        }
        m_groups = std::move(candidate);
        m_index = std::min<s64>(m_index, m_groups.empty() ? 0 : m_groups.size() - 1);
        return true;
    }

    std::unordered_map<size_t, FolderPreview> m_previews;
    std::optional<std::vector<u64>> m_installed;
    int m_cover_budget{};
    bool m_title_ready{};
    Groups m_groups;
    std::unordered_map<std::string, GroupIconTexture> m_icons;
    std::optional<std::string> m_pending_icon_eviction;
    u64 m_icon_use_counter{};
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

auto CreateMenu(u32 flags) -> std::unique_ptr<MenuBase> {
    return std::make_unique<GroupsMenu>(flags);
}

} // namespace sphaira::ui::menu::groups
