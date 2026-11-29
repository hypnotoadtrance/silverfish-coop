#pragma once

#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>
#include <string_view>

namespace silverfish::barter_row_text
{
    inline constexpr wchar_t weight_name[] = L"Weight_12_11AB9ED547504E78A849A692A36DC938";

    // Preserve all stock text apart from the top-level Weight scalar when its export loses precision.
    inline bool preserve_weight(std::wstring_view& text, std::wstring& replacement, double weight)
    {
        if (!std::isfinite(weight) || !text.starts_with(L'(') || !text.ends_with(L')')) return false;

        constexpr std::wstring_view name{weight_name};
        std::size_t field_start = 1;
        std::size_t weight_start = 0;
        std::size_t weight_end = 0;
        std::size_t depth = 0;
        wchar_t quote = 0;
        for (std::size_t index = 1; index < text.size(); ++index)
        {
            const auto character = text[index];
            if (quote)
            {
                if (character == L'\\') ++index;
                else if (character == quote) quote = 0;
                continue;
            }
            if (character == L'"' || character == L'\'') { quote = character; continue; }
            if (character == L'(') { ++depth; continue; }
            if (character == L')' && depth != 0) { --depth; continue; }
            if (depth != 0 || (character != L',' && character != L')')) continue;
            if (character == L')' && index != text.size() - 1) return false;

            const auto field = text.substr(field_start, index - field_start);
            if (field.size() > name.size() && field.starts_with(name) && field[name.size()] == L'=')
            {
                if (weight_start != 0 || field.size() == name.size() + 1) return false;
                weight_start = field_start + name.size() + 1;
                weight_end = index;
            }
            field_start = index + 1;
        }
        if (quote || depth != 0 || field_start != text.size()) return false;
        if (weight_start == 0) return true;

        constexpr auto precision = std::numeric_limits<double>::max_digits10;
        std::array<char, std::numeric_limits<double>::max_exponent10 + precision + 4> original{};
        const auto length = weight_end - weight_start;
        if (length > original.size()) return false;
        for (std::size_t index = 0; index < length; ++index)
        {
            const auto character = text[weight_start + index];
            if (character > 127) return false;
            original[index] = static_cast<char>(character);
        }
        double decoded{};
        const auto numeric = std::from_chars(original.data(), original.data() + length, decoded);
        if (numeric.ec != std::errc{} || numeric.ptr != original.data() + length || !std::isfinite(decoded)) return false;
        if (decoded == weight && std::signbit(decoded) == std::signbit(weight)) return true;

        std::array<char, precision + 10> exact{};
        const auto encoded = std::to_chars(exact.data(), exact.data() + exact.size(), weight, std::chars_format::general,
                                           precision);
        if (encoded.ec != std::errc{}) return false;
        replacement.assign(text.substr(0, weight_start));
        replacement.append(exact.data(), encoded.ptr);
        replacement.append(text.substr(weight_end));
        text = replacement;
        return true;
    }
}
