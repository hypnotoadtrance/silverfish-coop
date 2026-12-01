#pragma once

#include <span>
#include <string>
#include <string_view>

namespace RC::Unreal { class UWorld; }

namespace silverfish::native_resident_barter
{
    constexpr std::string_view catalog_action = "native-resident-barter-catalog";
    constexpr std::string_view exchange_action = "native-resident-barter-exchange";
    constexpr std::string_view paint_action = "native-resident-barter-paint";
    constexpr std::string_view settle_action = "native-resident-barter-settle";
    constexpr std::string_view refuse_action = "native-resident-barter-refuse";
    constexpr std::string_view busy_action = "native-resident-barter-busy";
    std::string dispatch(RC::Unreal::UWorld* world, bool catalog, std::span<const std::string_view> fields);
    std::string dispatch_guest(RC::Unreal::UWorld* world, std::span<const std::string_view> fields, std::string_view body);
    void clear_host();
}
