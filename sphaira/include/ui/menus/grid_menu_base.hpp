#pragma once

#include "ui/menus/menu_base.hpp"
#include "ui/scrolling_text.hpp"
#include "ui/list.hpp"
#include <string>
#include <memory>

namespace sphaira::ui::menu::grid {

enum LayoutType {
    LayoutType_List,
    LayoutType_Grid,
    LayoutType_GridDetail,
    LayoutType_GridPreview,
};

inline constexpr Vec4 PREVIEW_ICON{835.f, 110.f, 360.f, 360.f};

struct Menu : MenuBase {
    using MenuBase::MenuBase;

protected:
    static void RenderPreviewText(NVGcontext* vg, Theme* theme, const char* name, const char* author, const char* version, float name_size = 28.f);
    static void RenderPreview(NVGcontext* vg, Theme* theme, int image, const char* name, const char* author, const char* version);
    static void RevealGridItem(List& list, s64 index);
    static auto StepGridHorizontally(List& list, const Controller& controller, s64& index, s64 count) -> bool;

    void OnLayoutChange(std::unique_ptr<List>& list, int layout);
    Vec4 DrawEntry(NVGcontext* vg, Theme* theme, int layout, const Vec4& v, bool selected, int image, const char* name, const char* author, const char* version);
    // same as above but doesn't draw image and returns image dimension.
    Vec4 DrawEntryNoImage(NVGcontext* vg, Theme* theme, int layout, const Vec4& v, bool selected, const char* name, const char* author, const char* version);

private:
    Vec4 DrawEntry(NVGcontext* vg, Theme* theme, bool draw_image, int layout, const Vec4& v, bool selected, int image, const char* name, const char* author, const char* version);

private:
    ScrollingText m_scroll_name{};
    ScrollingText m_scroll_author{};
    ScrollingText m_scroll_version{};
};

} // namespace sphaira::ui::menu::grid
