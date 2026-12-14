#include "ui/menus/groups_menu.hpp"
#include "app.hpp"
#include "fs.hpp"

#include "ui/menus/homebrew.hpp"
#include "ui/menus/game_menu.hpp"
#include "ui/menus/file_picker.hpp"

#include "ui/sidebar.hpp"
#include "ui/popup_list.hpp"
#include "ui/option_box.hpp"
#include "ui/nvg_util.hpp"

#include "utils/core.hpp"
#include "owo.hpp"

#include "defines.hpp"
#include "i18n.hpp"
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

class MixedGroupMenu final : public grid::Menu {
public:
    using SaveDisplay = std::function<bool(const GroupDisplaySettings&)>;

    explicit MixedGroupMenu(const Group& group, SaveDisplay save_display)
    : grid::Menu{group.name, MenuFlag_None}
    , m_save_display{std::move(save_display)}
    , m_display{group.display} {
        SetAction(Button::B, Action{"Back"_i18n, [this] { SetPop(); }});
        SetAction(Button::A, Action{"Launch"_i18n, [this] { Launch(); }});
        OnLayoutChange(m_list, grid::LayoutType_GridPreview);

        auto catalog = homebrew::ScanCatalogForGroups();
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
        return "Collections";
    }

    void Update(Controller* controller, TouchInfo* touch) override {
        MenuBase::Update(controller, touch);
        const auto count = static_cast<s64>(m_entries.size());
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
            const auto icon = DrawEntry(vg, theme, grid::LayoutType_GridPreview, v, selected, entry.image, name.c_str(), "", "");
            if (entry.nro && entry.nro->HasAbiWarning() && platform::ShowsAbiWarning &&
                App::GetApp()->m_show_abi_warning.Get()) {
                const auto size = std::clamp(icon.w * 0.16f, 20.f, 28.f);
                gfx::drawWarning(vg, v.x + v.w - size - 6.f, icon.y + icon.h - size, size);
            }
        });

        if (!m_entries.empty()) {
            const auto& entry = m_entries[m_index];
            RenderPreview(vg, theme, entry.image, entry.name.c_str(), entry.author.c_str(), entry.detail.c_str());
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
        RevealGridItem(*m_list, index);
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
            const auto launch = [path = nro.path, core_mode = nro.hbini.core_mode, is_32bit = nro.is_32bit] {
                const auto rc = App::CanSetCpuCores() || is_32bit
                    ? nro_launch(path, {}, core_mode) : nro_launch(path);
                App::PushErrorBox(rc, "Failed to launch homebrew"_i18n);
            };
            if (nro.is_32bit) {
                offer_forwarder_update(launch);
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
    s64 m_index{};
    bool m_title_ready{};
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

        const auto count = static_cast<s64>(m_groups.size());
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
        if (m_groups.empty()) {
            const auto message = m_read_error
                ? "Could not read the collections file."_i18n
                : "Press X to create a collection."_i18n;
            gfx::drawText(vg, 90.f, 133.f, 23.f, theme->GetColour(ThemeEntryID_TEXT_INFO), message.c_str());
            return;
        }

        m_list->Draw(vg, theme, m_groups.size(), [this](auto* vg, auto* theme, const Vec4& v, s64 index) {
            const auto selected = index == m_index;
            const auto& group = m_groups[index];
            const auto icon = DrawEntryNoImage(vg, theme, grid::LayoutType_GridPreview, v, selected,
                group.name.c_str(), "", "");
            DrawGroupIcon(vg, icon, group);
        });

        const auto& group = m_groups[m_index];
        const auto count = group.paths.size() + group.application_ids.size();
        const auto count_text = std::to_string(count) +
            (count == 1 ? " item"_i18n : " items"_i18n);
        DrawGroupIcon(vg, PREVIEW_ICON, group);
        RenderPreviewText(vg, theme, group.name.c_str(), count_text.c_str(), nullptr, 24.f);
    }

private:
    struct GroupIconTexture {
        int image{};
        int width{};
        int height{};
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

    void DrawGroupIcon(NVGcontext* vg, const Vec4& bounds, const Group& group) {
        if (group.icon_name.empty()) {
            DrawElement(bounds, ThemeEntryID_ICON_FOLDER);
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
                DrawElement(bounds, ThemeEntryID_ICON_FOLDER);
                return;
            }

            fs::FsNativeSd sd;
            const auto bytes = ReadGroupIconFile(sd, GroupIconPath(group.icon_name));
            const auto decoded = LoadGroupIcon(bytes);
            GroupIconTexture icon{};
            if (!decoded.data.empty()) {
                icon = {nvgCreateImageRGBA(vg, decoded.w, decoded.h, 0, decoded.data.data()), decoded.w, decoded.h, 0};
            }
            found = m_icons.emplace(group.icon_name, icon).first;
        }

        found->second.last_used = ++m_icon_use_counter;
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
        RevealGridItem(*m_list, m_index);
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
            App::Push<MixedGroupMenu>(group, [this, index](const GroupDisplaySettings& display) {
                auto candidate = m_groups;
                candidate[index].display = display;
                return Commit(std::move(candidate));
            });
        }
    }

    void Manage() {
        if (m_read_error) {
            return;
        }
        auto sidebar = std::make_unique<Sidebar>("Manage collections"_i18n, Sidebar::Side::RIGHT);
        sidebar->Add<SidebarEntryCallback>("New collection"_i18n, [this] { Edit(std::nullopt); }, true);
        if (!m_groups.empty()) {
            sidebar->Add<SidebarEntryCallback>("Edit collection"_i18n, [this] { Edit(m_index); }, true);
            if (m_groups.size() > 1) {
                sidebar->Add<SidebarEntryCallback>("Reorder collections"_i18n, [this] { m_begin_reorder = true; }, true);
            }
            sidebar->Add<SidebarEntryCallback>("Delete collection"_i18n, [this] { Delete(); }, true);
        }
        App::Push(std::move(sidebar));
    }

    void Edit(std::optional<size_t> index) {
        auto draft = std::make_shared<Group>(index ? m_groups[*index] : Group{});
        auto editor = std::make_unique<FormSidebar>(index
            ? "Edit collection"_i18n : "New collection"_i18n);
        auto* editor_view = editor.get();
        const auto name_label = "Collection name"_i18n;
        editor->Add<SidebarEntryTextInput>(name_label, draft->name, name_label, name_label,
            1, 48, "", [draft](auto* input) { draft->name = input->GetValue(); });
        auto pending_icon = std::make_shared<std::vector<u8>>();
        const auto default_icon = "Default"_i18n;
        auto* icon_field = editor->Add<SidebarEntryTextBase>("Collection icon"_i18n,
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
        editor->Add<SidebarEntryCallback>("Restore default collection icon"_i18n,
            [draft, pending_icon, icon_field, default_icon] {
                draft->icon_name.clear();
                pending_icon->clear();
                icon_field->SetValue(default_icon);
            });
        editor->Add<SidebarEntryCallback>("Save collection"_i18n, [this, draft, index, editor_view, pending_icon] {
            if (draft->name.find_first_not_of(" \t\r\n") == std::string::npos) {
                App::Notify("Enter a collection name."_i18n);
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
                App::Notify("Could not save collection icon."_i18n);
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

        auto catalog = homebrew::ScanCatalogForGroups();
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
            }, path, "In collection"_i18n, "Outside"_i18n);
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
            }, detail + " · " + FormatTitleId(id), "In collection"_i18n, "Outside"_i18n);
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

    auto Commit(Groups candidate) -> bool {
        if (!WriteGroups(candidate)) {
            App::Notify("Could not save collections."_i18n);
            return false;
        }
        m_groups = std::move(candidate);
        RefreshActions();
        return true;
    }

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
