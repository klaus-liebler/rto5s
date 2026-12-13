// SPDX-License-Identifier: EUPL-1.2
//
// Colours of the dashboard and the menu on a colour canvas (rtos/display/color.hpp). On a monochrome
// canvas nothing here has an effect: the same drawing calls with the same Ink, only the pen changes.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "rtos/display/color.hpp"

namespace rtos::ui {

/// 0xRRGGBB. The paper (background, Ink::Off) is the frame buffer's own.
struct Theme {
    std::uint32_t background = 0x0A1628; ///< for backends that draw whole lines (menu_lines.hpp)
    std::uint32_t text = 0xF2F5F8;      ///< values, menu lines
    std::uint32_t label = 0x93A4B8;     ///< row labels, hints
    std::uint32_t frame = 0x34465C;     ///< tile frames, scroll bar
    std::uint32_t alert = 0xFF4A3D;     ///< a tile that needs attention
    std::uint32_t highlight = 0xFFB030; ///< the selected menu line, the editor, the menu title
    std::uint32_t value = 0x7FE0C8;     ///< a setting's value in the menu
    /// Title bars of the tiles, one after the other (text on them is drawn in the paper colour).
    std::array<std::uint32_t, 4> accents{0x2EB5C9, 0xFFB030, 0x9C7CF4, 0x5CCB6A};

    [[nodiscard]] constexpr std::uint32_t accent(std::size_t i) const noexcept { return accents[i % accents.size()]; }
};

/// Sets the pen of a colour canvas; nothing on a monochrome one.
template <class Canvas>
constexpr void pen(Canvas& c, std::uint32_t rgb) noexcept {
    if constexpr (requires { requires display::ColorTarget<std::remove_cvref_t<decltype(c.target())>>; }) {
        c.target().pen = display::rgb565(rgb);
    }
}

}  // namespace rtos::ui
