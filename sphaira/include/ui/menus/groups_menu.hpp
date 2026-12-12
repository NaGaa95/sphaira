#pragma once

#include "ui/menus/menu_base.hpp"
#include <memory>

namespace sphaira::ui::menu::groups {

auto CreateMenu(u32 flags) -> std::unique_ptr<MenuBase>;

} // namespace sphaira::ui::menu::groups
