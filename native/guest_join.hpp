#pragma once

#include "save_scope.hpp"
#include "title_entry.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace RC::Unreal { class UPendingNetGame; }

namespace silverfish::native_guest_join
{
    // All state belongs to the native title command lane on Unreal's game thread.
    bool active();
    bool observation_due();
    bool awaiting_rejoin();
    native_save_scope::TitleResult begin(const native_title_entry::Input& title, std::string_view id,
        const native_save_scope::GuestStart& start, std::uint16_t port);
    // Leave the connected world via stock travel and retain the guest save at
    // title for exactly this next visit, map, and private relay port.
    native_save_scope::TitleResult prepare_rejoin(RC::Unreal::UWorld* world, std::string_view id,
        std::string_view session, std::string_view current_visit, std::string_view next_visit,
        std::string_view destination, std::uint16_t port);
    native_save_scope::TitleResult leave(RC::Unreal::UWorld* world,
        const std::optional<native_title_entry::Input>& title,
        std::string_view id, std::string_view session, std::string_view visit);
    bool accept_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen,
        std::wstring_view host, int port, RC::Unreal::UPendingNetGame* pending);
    bool poll(RC::Unreal::UWorld* world, const std::optional<native_title_entry::Input>& title);
    void close();
    std::string status_rows();
}
