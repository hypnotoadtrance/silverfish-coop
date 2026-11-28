#pragma once

#include "save_scope.hpp"
#include "session_observation.hpp"
#include "title_entry.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace silverfish::native_stock_creator
{
    enum class Stage { opening, creating, travelling, verified, returning, captured, cancelled, failed };

    struct GuestChoice
    {
        std::string model, profile, name;
    };

    using ResolveDestination = std::function<std::optional<std::string>(std::string_view stock_target)>;
    using ObserveGuestEditor = std::function<bool(RC::Unreal::UObject* editor)>;
    using CaptureGuest = std::function<std::optional<GuestChoice>(
        RC::Unreal::UObject* editor, RC::Unreal::UObject* save)>;

    struct Observation
    {
        native_save_scope::CreatorMode mode;
        Stage stage;
        std::string_view scope, slot, attempt, map, diagnostic;
        std::uint16_t port;
        // This is borrowed for the synchronous game-thread caller.
        const GuestChoice* guest{};
        std::optional<session_observation::Snapshot> connection;
    };

    bool active();
    native_save_scope::TitleResult begin_host(const native_title_entry::Input& title, std::string_view scope,
        std::string_view slot, std::uint16_t port, ResolveDestination resolve);
    native_save_scope::TitleResult begin_guest(const native_title_entry::Input& title, std::string_view scope,
        std::string_view attempt, ObserveGuestEditor observe_editor, CaptureGuest capture);
    bool accept_load(RC::Unreal::UWorld* source, std::wstring_view map, bool listen, bool remote);
    std::optional<Observation> observe(RC::Unreal::UWorld* world, const std::optional<native_title_entry::Input>& title);
    RC::Unreal::UObject* qualified_host_editor(RC::Unreal::UWorld* world, std::string_view scope);
    RC::Unreal::UObject* qualified_guest_editor(RC::Unreal::UWorld* world, std::string_view scope);
    // A successful transfer invalidates the borrowed creator observation.
    std::optional<native_save_scope::CreatorView> complete_host_adoption(
        const Observation& observed, const session_observation::HostRoster& current);
    native_save_scope::TitleResult cancel(RC::Unreal::UWorld* world, std::string_view scope);
    native_save_scope::TitleResult finish(const native_title_entry::Input& title, std::string_view scope);
    void uninstall_hooks();
}
