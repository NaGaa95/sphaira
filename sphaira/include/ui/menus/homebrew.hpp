#pragma once

#include "ui/menus/grid_menu_base.hpp"
#include "ui/list.hpp"
#include "nro.hpp"
#include "fs.hpp"
#include "option.hpp"
#include "owo.hpp"
#include "exefs32.hpp"
#include "utils/thread.hpp"
#include <atomic>

namespace sphaira::ui::menu::homebrew {

enum Filter {
    Filter_All,
    Filter_HideHidden,
    Filter_MAX,
};

enum SortType {
    SortType_Updated,
    SortType_Alphabetical,
    SortType_Size,
    SortType_UpdatedStar,
    SortType_AlphabeticalStar,
    SortType_SizeStar,
};

enum OrderType {
    OrderType_Descending,
    OrderType_Ascending,
};

using LayoutType = grid::LayoutType;

auto GetNroEntries() -> std::span<const NroEntry>;
void SignalChange();
auto ScanCatalogForGroups(bool include_overrides) -> std::vector<NroEntry>;
auto FormatVersion(const NroEntry& entry) -> std::string;
auto IsSearchPath(const fs::FsPath& path) -> bool;
auto AddSearchPath(const fs::FsPath& path) -> bool;
auto RemoveSearchPath(const fs::FsPath& path) -> bool;

struct Menu final : grid::Menu {
    Menu(u32 flags);
    ~Menu();

    auto GetShortTitle() const -> const char* override { return "Apps"; };
    void Update(Controller* controller, TouchInfo* touch) override;
    void Draw(NVGcontext* vg, Theme* theme) override;
    void OnFocusGained() override;

    auto GetHomebrewList() const -> const std::vector<NroEntry>& {
        return m_entries;
    }

    static Result InstallHomebrew(const fs::FsPath& path, const std::vector<u8>& icon, ForwarderAddressSpace address_space = ForwarderAddressSpace::Bit36);
    static Result InstallHomebrewFromPath(const fs::FsPath& path, ForwarderAddressSpace address_space = ForwarderAddressSpace::Bit36);
    static void ShowForwarderForm(const fs::FsPath& path, std::vector<u8> icon = {});

    auto GetEntry(s64 i) -> NroEntry& {
        return m_entries[m_entries_current[i]];
    }

    auto GetEntry() -> NroEntry& {
        return GetEntry(m_index);
    }

private:
    void SetIndex(s64 index);
    void InstallHomebrew();
    void CustomizeHomebrew();
    void ScanHomebrew();
    void Sort();
    void SortAndFindLastFile(bool scan = false);
    void FreeEntries();
    void OnLayoutChange();
    void DisplayOptions();
    void Show32BitPrograms();
    // finds the installed forwarders in a progress box, then done(rc, forwarders).
    void ScanForwarders(const std::function<void(Result, const std::vector<exefs32::Forwarder>&)>& done);
    void ShowForwardersWithoutNro(const std::vector<exefs32::Forwarder>& forwarders);
    void DeleteForwarders(const std::vector<exefs32::Forwarder>& forwarders);
    // deletes the nro and its 32-bit programs, after asking about its forwarders.
    void DeleteNro(const fs::FsPath& nro, const std::vector<exefs32::Override>& programs, const std::vector<exefs32::Forwarder>& forwarders);
    void DeleteNroPrograms(const std::vector<exefs32::Override>& programs, const std::vector<exefs32::Forwarder>& forwarders, bool delete_forwarders);

    auto IsStarEnabled() -> bool {
        return m_sort.Get() >= SortType_UpdatedStar;
    }

    Result MountNroFs();

    // the 32-bit programs are not needed to show the homebrew: they are found
    // in the background, and waited for by what uses them.
    void StartExefs32Scan();
    void FinishExefs32Scan();

private:
    static constexpr inline const char* INI_SECTION = "homebrew";

    std::vector<NroEntry> m_entries{};
    // 32-bit programs installed over titles (atmosphere/contents/<id>/exefs.nsp).
    std::vector<exefs32::Override> m_exefs32{};
    std::vector<u32> m_entries_index[Filter_MAX]{};
    std::span<u32> m_entries_current{};

    s64 m_index{}; // where i am in the array
    std::unique_ptr<List> m_list{};
    bool m_dirty{};

    option::OptionLong m_sort{INI_SECTION, "sort", SortType::SortType_AlphabeticalStar};
    option::OptionLong m_order{INI_SECTION, "order", OrderType::OrderType_Descending};
    option::OptionLong m_layout{INI_SECTION, "layout", LayoutType::LayoutType_GridDetail};
    option::OptionBool m_show_hidden{INI_SECTION, "show_hidden", false};

    std::vector<exefs32::Override> m_exefs32_found{};
    std::atomic_bool m_exefs32_done{};
    bool m_exefs32_pending{};
    // last, so that it has finished before the rest goes.
    std::unique_ptr<utils::Async> m_exefs32_scan{};
};

} // namespace sphaira::ui::menu::homebrew
