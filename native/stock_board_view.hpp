#pragma once

#include <Unreal/Hooks/Hooks.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class UObject; class UFunction; class UWorld; }

namespace silverfish::stock_board_view
{
    inline constexpr std::size_t catalog_body_limit = 64 * 1024;

    // Pass only an admitted local co-op visit, on the Unreal game thread.
    std::string begin(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* board,
        std::string_view visit, std::uint64_t press_sequence, RC::Unreal::UObject* existing_menu = nullptr);
    std::string apply_ordinary(RC::Unreal::UWorld* world, std::span<const std::string_view> fields,
        std::string_view body);
    std::string rows(RC::Unreal::UWorld* world);
    std::string take_event(RC::Unreal::UWorld* world);
    void intercept(RC::Unreal::Hook::TCallbackIterationData<void>& iteration,
        RC::Unreal::UObject* receiver, RC::Unreal::UFunction* function);
    void clear(RC::Unreal::UWorld* world = nullptr);
}
