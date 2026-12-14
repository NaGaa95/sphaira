#include "app.hpp"
#include "ui/menus/grid_menu_base.hpp"
#include "ui/nvg_util.hpp"

#include <algorithm>
#include <cmath>

namespace sphaira::ui::menu::grid {
namespace {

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
    constexpr Vec4 list_bounds{63.f, 107.f, 685.f, 496.f};
    constexpr Vec4 first_tile{72.f, 115.f, 124.f, 154.f};
    constexpr Vec2 spacing{10.f, 10.f};
    auto list = std::make_unique<List>(5, 15, list_bounds, first_tile, spacing);
    list->SetScrollBarPos(758.f, 115.f, 482.f);
    return list;
}

auto PreviewTileIcon(const Vec4& v) -> Vec4 {
    return {v.x + 6.f, v.y + 6.f, v.w - 12.f, v.w - 12.f};
}

void DrawPreviewTileLabel(NVGcontext* vg, Theme* theme, ScrollingText& scroll, const Vec4& v, bool selected, std::string name) {
    const auto icon = PreviewTileIcon(v);
    const auto text_id = selected ? ThemeEntryID_TEXT_SELECTED : ThemeEntryID_TEXT;
    nvgSave(vg);
    nvgIntersectScissor(vg, v.x + 5.f, v.y, v.w - 10.f, v.h);
    constexpr float name_size = 16.f;
    const auto name_y = icon.y + icon.h + 8.f;
    const auto name_width = v.w - 14.f;
    nvgFontSize(vg, name_size);
    if (selected && nvgTextBounds(vg, 0.f, 0.f, name.c_str(), nullptr, nullptr) > name_width) {
        scroll.Draw(vg, true, v.x + 7.f, name_y, name_width, name_size,
            NVG_ALIGN_LEFT | NVG_ALIGN_TOP, theme->GetColour(text_id), name);
    } else {
        FitTileName(vg, name, name_width, name_size);
        gfx::drawText(vg, v.x + v.w / 2.f, name_y, name_size,
            theme->GetColour(text_id), name.c_str(), NVG_ALIGN_CENTER | NVG_ALIGN_TOP);
    }
    nvgRestore(vg);
}

} // namespace

void Menu::RenderPreviewText(NVGcontext* vg, Theme* theme, const char* name, const char* author, const char* version, float name_size) {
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

void Menu::RenderPreview(NVGcontext* vg, Theme* theme, int image, const char* name, const char* author, const char* version) {
    gfx::drawImage(vg, PREVIEW_ICON, image > 0 ? image : App::GetDefaultImage(), 8);
    RenderPreviewText(vg, theme, name, author, version);
}

void Menu::RevealGridItem(List& list, s64 index) {
    const auto row = index / list.GetRow();
    const auto visible_rows = list.GetPage() / list.GetRow();
    const auto first_row = static_cast<s64>(list.GetYoff() / list.GetMaxY());
    if (row < first_row || row >= first_row + visible_rows) {
        const auto offset = std::min(row, std::max<s64>(row - visible_rows + 1, first_row));
        list.SetYoff(offset * list.GetMaxY());
    }
}

auto Menu::StepGridHorizontally(List& list, const Controller& controller, s64& index, s64 count) -> bool {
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


Vec4 Menu::DrawEntry(NVGcontext* vg, Theme* theme, int layout, const Vec4& v, bool selected, int image, const char* name, const char* author, const char* version) {
    return DrawEntry(vg, theme, true, layout, v, selected, image, name, author, version);
}

Vec4 Menu::DrawEntryNoImage(NVGcontext* vg, Theme* theme, int layout, const Vec4& v, bool selected, const char* name, const char* author, const char* version) {
    return DrawEntry(vg, theme, false, layout, v, selected, 0, name, author, version);
}

Vec4 Menu::DrawEntry(NVGcontext* vg, Theme* theme, bool draw_image, int layout, const Vec4& v, bool selected, int image, const char* name, const char* author, const char* version) {
    const auto& [x, y, w, h] = v;

    auto text_id = ThemeEntryID_TEXT;
    auto info_id = ThemeEntryID_TEXT_INFO;
    if (selected) {
        text_id = info_id = ThemeEntryID_TEXT_SELECTED;
        gfx::drawRectOutline(vg, theme, 4.f, v);
    } else {
        DrawElement(v, ThemeEntryID_GRID);
    }

    Vec4 image_v = v;

    if (layout == LayoutType_GridPreview) {
        image_v = PreviewTileIcon(v);
        if (draw_image) {
            gfx::drawImage(vg, image_v, image > 0 ? image : App::GetDefaultImage(), 5);
        }
        DrawPreviewTileLabel(vg, theme, m_scroll_name, v, selected, name);
        return image_v;
    }

    if (layout == LayoutType_GridDetail) {
        image_v.x += 20;
        image_v.y += 20;
        image_v.w = 115;
        image_v.h = 115;

        const auto text_off = 148;
        const auto text_x = x + text_off;
        const auto text_clip_w = w - 30.f - text_off;
        const float font_size = 18;
        m_scroll_name.Draw(vg, selected, text_x, y + 45, text_clip_w, font_size, NVG_ALIGN_LEFT, theme->GetColour(text_id), name);
        m_scroll_author.Draw(vg, selected, text_x, y + 80, text_clip_w, font_size, NVG_ALIGN_LEFT, theme->GetColour(info_id), author);
        m_scroll_version.Draw(vg, selected, text_x, y + 115, text_clip_w, font_size, NVG_ALIGN_LEFT, theme->GetColour(info_id), version);
    } else {
        if (selected) {
            gfx::drawAppLable(vg, theme, m_scroll_name, x, y, w, name);
        }
    }

    if (draw_image) {
        if (image > 0) {
            gfx::drawImage(vg, image_v, image, gfx::ICON_RADIUS);
        } else {
            // https://www.mathopenref.com/arcradius.html
            auto spinner = image_v;
            spinner.w /= 2;
            spinner.h /= 2;
            spinner.x += (image_v.w / 2);
            spinner.y += (image_v.h / 2);

            const auto rad = (spinner.h / 2) + (std::powf(spinner.w, 2) / (spinner.h * 8));
            gfx::drawSpinner(vg, theme, spinner.x, spinner.y, rad, armTicksToNs(armGetSystemTick()) / 1e+9);
        }
    }

    return image_v;
}

void Menu::OnLayoutChange(std::unique_ptr<List>& list, int layout) {
    m_scroll_name.Reset();
    m_scroll_author.Reset();
    m_scroll_version.Reset();

    switch (layout) {
        case LayoutType_List: {
            const Vec2 pad{14, 14};
            const Vec4 v{107, 232, 256, 256};
            const Vec4 pos{0, m_pos.y, SCREEN_WIDTH, m_pos.h};
            list = std::make_unique<List>(1, 4, pos, v, pad);
            list->SetLayout(List::Layout::HOME);
        }   break;

        case LayoutType_Grid: {
            const Vec2 pad{10, 10};
            const Vec4 v{93, 186, 174, 174};
            list = std::make_unique<List>(6, 6*2, m_pos, v, pad);
        }   break;

        case LayoutType_GridPreview: {
            list = PreviewList();
        } break;

        case LayoutType_GridDetail: {
            const Vec2 pad{10, 10};
            const Vec4 v{75, 110, 370, 155};
            list = std::make_unique<List>(3, 3*3, m_pos, v, pad);
        }   break;
    }
}

} // namespace sphaira::ui::menu::grid
