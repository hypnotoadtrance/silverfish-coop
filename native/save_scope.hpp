#pragma once

#include "fresh_clock.hpp"

#include <string>
#include <string_view>

namespace RC::LuaMadeSimple { class Lua; }
namespace RC::Unreal { class AActor; class UObject; class UWorld; }

namespace silverfish::native_save_scope
{
    struct TitleResult
    {
        bool accepted{}, mutated{};
        std::string_view message;
    };

    struct HostGenerationResult
    {
        RC::Unreal::UObject* save{};
        std::string_view reason;
    };

    struct HostPreparation
    {
        RC::Unreal::UObject *instance{}, *save{};
        std::int32_t seed{}, backpack_count{}, equipment_count{};
        std::optional<double> eather_remainder;
    };

    struct HostPreparationResult
    {
        std::optional<HostPreparation> preparation;
        std::string_view reason;
    };

    struct HostCapture
    {
        std::string slot, map, pawn;
        std::int32_t seed{}, backpack_count{}, equipment_count{};
        std::optional<double> eather_remainder;
    };

    struct HostCaptureResult
    {
        std::optional<HostCapture> capture;
        std::string_view reason;
        // Once the stock serializer was invoked, its output can exist even
        // when verification fails. The generation remains reserved either way.
        bool wrote{};
    };

    struct GuestStart
    {
        std::string_view session, visit, map;
        std::int32_t seed{};
        std::int64_t milliseconds{};
        native_fresh_clock::StaticSeed static_seed;
    };

    struct GuestGenerationResult
    {
        RC::Unreal::UObject* save{};
        std::string_view reason;
        bool mutated{};
    };

    // These objects are borrowed for the synchronous game-thread caller.
    struct GuestObservation
    {
        RC::Unreal::UObject *instance{}, *save{};
    };

    TitleResult select_at_title(RC::Unreal::UWorld* world, std::string_view id);
    TitleResult release_at_title(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller, std::string_view id);
    enum class CreatorMode { host, guest };
    struct CreatorView
    {
        RC::Unreal::UObject *instance{}, *save{};
    };
    TitleResult prepare_creator_save(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        std::string_view id, std::string_view slot, CreatorMode mode);
    std::optional<CreatorView> claim_creator_save(RC::Unreal::UWorld* source, std::string_view id);
    std::optional<CreatorView> observe_creator_save(RC::Unreal::UWorld* world, std::string_view id);
    bool creator_save_written(RC::Unreal::UWorld* world, std::string_view id, std::string_view level);
    std::optional<CreatorView> adopt_creator_host_save(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::AActor* pawn, std::string_view id, std::string_view slot, const RC::Unreal::UObject* expected_save);
    TitleResult restore_creator_save(RC::Unreal::UWorld* world, std::string_view id);
    GuestGenerationResult prepare_guest_start(RC::Unreal::UWorld* world, RC::Unreal::UObject* title_controller,
        std::string_view id, const GuestStart& start);
    // The selected route remains owned by the caller, including after a refused preparation.
    GuestGenerationResult prepare_ordinary_guest(RC::Unreal::UWorld* world, RC::Unreal::UObject* title_controller,
        std::string_view id, const std::optional<GuestStart>& start);
    std::optional<GuestObservation> observe_ordinary_guest(RC::Unreal::UWorld* world, std::string_view id);
    GuestGenerationResult bind_arrived_guest(RC::Unreal::UWorld* world, RC::Unreal::UObject* local_controller,
        RC::Unreal::AActor* expected_pawn, std::string_view id, const GuestStart& start);
    bool guest_view_matches(RC::Unreal::UWorld* world, std::string_view id, const RC::Unreal::UObject* expected_save);
    bool guest_prepared_at_title(RC::Unreal::UWorld* world, std::string_view id, const RC::Unreal::UObject* expected_save);
    bool guest_owned_at_title(RC::Unreal::UWorld* world, std::string_view id, const RC::Unreal::UObject* expected_save);
    GuestGenerationResult bind_prepared_guest(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::AActor* pawn, std::string_view id, const RC::Unreal::UObject* expected_save);
    bool prepared_guest_matches(RC::Unreal::UWorld* world, std::string_view id, const RC::Unreal::UObject* expected_save);
    HostPreparationResult prepare_host_generation(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        std::string_view id, std::string_view generation, std::optional<double> eather_remainder);
    HostGenerationResult prepare_host_resume(RC::Unreal::UWorld* world, std::string_view id, std::string_view generation);
    HostPreparationResult prepare_ordinary_host_resume(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        std::string_view id, std::string_view generation, std::optional<double> eather_remainder);
    std::optional<HostPreparation> observe_ordinary_host_resume(RC::Unreal::UWorld* world, std::string_view id,
        const RC::Unreal::UObject* expected_save);
    HostCaptureResult capture_host_generation(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::AActor* expected_pawn, std::string_view id, std::string_view generation, std::string_view expected_map);
    HostCaptureResult capture_ordinary_host_generation(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::AActor* expected_pawn, const RC::Unreal::UObject* expected_save, std::string_view id,
        std::string_view generation, std::string_view expected_map);
    struct DetachedGuestCapture
    {
        std::int32_t backpack{}, equipment{};
        double health{};
    };
    struct DetachedGuestCaptureResult
    {
        std::optional<DetachedGuestCapture> capture;
        std::string_view reason;
        bool wrote{};
    };
    // The caller owns the authenticated guest association and its reference.
    GuestGenerationResult prepare_detached_guest_generation(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::AActor* host_pawn, RC::Unreal::UObject* stock, std::string_view id, std::string_view generation);
    DetachedGuestCaptureResult capture_detached_guest_generation(RC::Unreal::UWorld* world, RC::Unreal::UObject* controller,
        RC::Unreal::AActor* host_pawn, RC::Unreal::UObject* stock, RC::Unreal::UObject* detached, std::string_view id,
        std::string_view generation);
    bool reference_detached_guest_save(RC::Unreal::UObject* instance, RC::Unreal::UObject* detached, bool keep);
    bool host_resume_installed(RC::Unreal::UWorld* world, std::string_view id, const RC::Unreal::UObject* expected_save);
    TitleResult rollback_host_resume_at_title(RC::Unreal::UWorld* world, std::string_view id);
    void cleanup_retired_host_resume();
    void register_lua(RC::LuaMadeSimple::Lua& lua);
    bool active();
    std::string selected_id();
    void clear();
    void uninstall_hooks();
}
