// Included only in the isolated stock zone verification translation unit, after the stock board fixture.
#include "guest_world_view.hpp"
#include "host_resume.hpp"
#include "host_travel.hpp"
#include "stock_rest.hpp"

namespace
{
    constexpr auto stock_rest_fixture_map = "/Game/Classes/Maps/Maps_OverWorld/Observitory_P";
    constexpr auto stock_rest_fixture_bed_path = STR("/Game/Classes/Maps/Maps_OverWorld/"
        "Observitory_P.Observitory_P:PersistentLevel.SavePoint_BP_C_3");
    constexpr auto stock_rest_fixture_bed_class = STR("/Game/Classes/Actors/SavePoint_BP.SavePoint_BP_C");
    constexpr auto stock_rest_fixture_sleep_menu = STR("/Game/Classes/GUI/New/SleepScreen.SleepScreen_C");
    constexpr auto stock_rest_fixture_interact = STR("/Game/Classes/Actors/SavePoint_BP."
        "SavePoint_BP_C:SendInteractionToActor");
    constexpr auto stock_rest_fixture_select = STR("/Game/Classes/GUI/New/SleepScreen.SleepScreen_C:SetCount");
    constexpr auto stock_rest_fixture_confirm = STR("/Game/Classes/GUI/New/SleepScreen.SleepScreen_C:ConfirmSleep");
    constexpr auto stock_rest_fixture_hours = 1;

    namespace stock_rest = silverfish::native_stock_rest;

#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
    U::UObject* stock_rest_fixture_streamed_bed(const Seat& seat)
    {
        static std::optional<DockDoorStream> stream;
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        if (!stream || !stream->current(seat))
        {
            auto* level = load_proof_level(world, STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P"),
                STR("CoopRestSublevel"));
            if (!level) return nullptr;
            stream.emplace(DockDoorStream{seat.world, seat.driver, level});
        }
        const auto loaded = read_dock_door_stream(stream->stream.Get());
        if (!loaded || !loaded->loaded || !loaded->visible || !live(loaded->level)) return nullptr;
        const auto path = loaded->level->GetPathName() + STR(".SavePoint_BP_C_1");
        auto* bed = silverfish::native_zone::find_streamed_level_actor(world, RC::to_utf8_string(path), true);
        return bed && bed->GetLevel() == loaded->level ? bed : nullptr;
    }
#endif

    struct StockRestFixtureMenuGuard
    {
        U::UWorld* world;
        U::UObject* pawn;
        U::UObject* bed;
        bool armed{};

        ~StockRestFixtureMenuGuard()
        {
            if (armed) stock_rest::set_ordinary_host_fixture_menu_guard(world, pawn, bed, false);
        }
    };

    std::string stock_rest_fixture_decisions(const std::optional<stock_rest::HostSelectionStatus>& status)
    {
        if (!status) return "unbound";
        return std::format("decision={} guard={} armed={} lease_fresh={} pending={} request_fresh={} hours={} insomnia={}",
            status->decision, status->guard_decision, status->armed, status->lease_fresh, status->pending,
            status->request_fresh, status->hours, status->insomnia);
    }

    bool stock_rest_fixture_enabled()
    {
        static const bool permitted = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_REST_PROOF");
        return permitted;
    }

    U::UFunction* stock_rest_fixture_script(U::UObject* receiver, const U::TCHAR* function, int count, int size)
    {
        auto* candidate = find<U::UFunction>(function);
        return live(receiver) && live(candidate) && candidate->GetOuterPrivate() == receiver->GetClassPrivate() &&
            receiver->GetFunctionByNameInChain(candidate->GetFName()) == candidate &&
            !candidate->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) && !candidate->GetReturnProperty() &&
            candidate->GetNumParms() == count && candidate->GetParmsSize() == size ? candidate : nullptr;
    }

    template <typename T>
    T* stock_rest_fixture_input(U::UFunction* function, const U::TCHAR* name, int offset)
    {
        auto* value = field<T>(function, name);
        return value && value->GetArrayDim() == 1 && value->GetOffset_Internal() == offset &&
            value->HasAnyPropertyFlags(U::CPF_Parm) && !value->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm)
            ? value : nullptr;
    }

    std::optional<std::int64_t> stock_rest_fixture_clock(U::UObject* save)
    {
        auto* time = field<U::FStructProperty>(save, STR("GameTime"));
        if (!live(save) || !time || time->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/CoreUObject.Timespan")) ||
            time->GetSize() != sizeof(std::int64_t)) return {};
        std::int64_t ticks{};
        std::memcpy(&ticks, time->ContainerPtrToValuePtr<void>(save), sizeof(ticks));
        return ticks >= 0 ? std::optional{ticks} : std::nullopt;
    }

    bool stock_rest_fixture_at_bed(U::UObject* pawn, const FixtureVector& center)
    {
        auto* camera = object_field(pawn, STR("Camera"));
        const auto eye = exact(camera, STR("/Script/Engine.CameraComponent")) && camera->GetOuterPrivate() == pawn
            ? zone_fixture_vector(camera, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation")) : std::nullopt;
        return eye && std::hypot((*eye)[0] - center[0], (*eye)[1] - center[1], (*eye)[2] - center[2]) <= 235.;
    }

    bool stock_rest_fixture_interaction(U::UObject* pawn, U::UObject* bed, U::UObject* box)
    {
        auto* interaction = stock_rest_fixture_script(bed, stock_rest_fixture_interact, 2, 2 * sizeof(void*));
        auto* player = stock_rest_fixture_input<U::FObjectProperty>(interaction, STR("Player"), 0);
        auto* hit = stock_rest_fixture_input<U::FObjectProperty>(interaction, STR("HitComponent"), sizeof(void*));
        if (!player || !hit || player->GetPropertyClass().Get() != pawn->GetClassPrivate() ||
            hit->GetPropertyClass().Get() != find<U::UClass>(STR("/Script/Engine.SceneComponent"))) return false;
        alignas(void*) std::array<std::byte, 2 * sizeof(void*)> args{};
        player->SetObjectPropertyValue(player->ContainerPtrToValuePtr<void>(args.data()), pawn);
        hit->SetObjectPropertyValue(hit->ContainerPtrToValuePtr<void>(args.data()), box);
        bed->ProcessEvent(interaction, args.data());
        return true;
    }

    std::string stock_rest_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = seat.pawn.Get();
        auto* controller = seat.controller.Get();
        auto* instance = seat.instance.Get();
        auto* save = object_field(instance, STR("SaveSlot_Ref"));
        const bool streamed = request.action >= streamed_rest_first_action;
        const bool spawned = request.pawn == "runtime" || request.pawn.starts_with("runtime|");
        const auto action = streamed ? request.action - streamed_rest_first_action + 84 : request.action;
        auto* bed = streamed ? nullptr : find<U::UObject>(stock_rest_fixture_bed_path);
        static U::FWeakObjectPtr runtime_bed;
        if (spawned)
        {
            if (!stock_rest_fixture_enabled() || session::world_package(world) != stock_rest_fixture_map)
                return "stock_rest_fixture_scope_unavailable";
            if (action == 84 && request.pawn == "runtime")
            {
                if (!exact(bed, stock_rest_fixture_bed_class)) return "stock_rest_fixture_base_bed_unavailable";
                auto position = static_cast<U::AActor*>(bed)->K2_GetActorLocation();
                position.SetZ(position.Z() + 150.);
                runtime_bed = stock_weather_spawn(world, static_cast<U::AActor*>(pawn), bed->GetClassPrivate(),
                    position, role == Role::host ? 3 : 1, [](U::AActor*) { return true; });
                auto* created = runtime_bed.Get();
                if (!live(created) || created->HasAnyFlags(U::RF_WasLoaded)) return "stock_rest_fixture_spawn_failed";
                return "stock-rest-runtime-loaded\t" + RC::to_utf8_string(created->GetFullName());
            }
            bed = runtime_bed.Get();
        }
#ifdef SILVERFISH_PRIVATE_STOCK_DOOR
        if (streamed)
        {
            if (!stock_rest_fixture_enabled() || session::world_package(world) != stock_rest_fixture_map)
                return "stock_rest_fixture_scope_unavailable";
            bed = stock_rest_fixture_streamed_bed(seat);
            if (!bed) return "stock_rest_fixture_stream_loading";
            if (request.action == streamed_rest_load_action)
                return "stock-rest-stream-loaded\t" + RC::to_utf8_string(bed->GetFullName());
        }
#endif
        auto* box = object_field(bed, STR("Box"));
        const bool correct_bed_class = exact(bed, stock_rest_fixture_bed_class);
        const bool was_loaded = correct_bed_class && bed->HasAnyFlags(U::RF_WasLoaded);
        const bool same_world = streamed && correct_bed_class
            ? bool_field(bed, STR("bActorIsBeingDestroyed"), false) &&
                silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(bed), world)
            : silverfish::weather_reflection::live_actor(bed, world);
        const bool owned_box = exact(box, stock_box_type) && box->GetOuterPrivate() == bed;
        if (!stock_rest_fixture_enabled() || session::world_package(world) != stock_rest_fixture_map ||
            !correct_bed_class || was_loaded == spawned ||
            (!streamed && !spawned && bed->GetPathName() != stock_rest_fixture_bed_path) ||
            !same_world ||
            (role == Role::host && !streamed && !stock_actor(bed, world, 3)) ||
            !owned_box ||
            !exact(save, STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C")) ||
            object_field(pawn, STR("Save")) != save || !bool_field(pawn, STR("Dead"), false))
            return std::format("stock_rest_fixture_scope_unavailable class={} loaded={} world={} box={} save={} pawn_alive={}",
                correct_bed_class, was_loaded, same_world, owned_box, object_field(pawn, STR("Save")) == save,
                bool_field(pawn, STR("Dead"), false));
        const auto ticks = stock_rest_fixture_clock(save);
        if (!ticks) return "stock_rest_fixture_clock_unavailable";
        if (action == 87)
        {
            auto row = std::format("stock-rest-clock\t{}", *ticks);
            if (role == Role::client)
            {
                auto projected = silverfish::native_guest_world_view::rows(world);
                if (projected.empty()) return "stock_rest_waiting_guest_clock";
                row += "\n" + projected;
                if (spawned) static_cast<U::AActor*>(bed)->K2_DestroyActor();
            }
            else
            {
                auto* level = field<U::FStrProperty>(save, STR("RespawnLevel"));
                auto* marker = field<U::FStrProperty>(save, STR("Bed"));
                if (!level || !marker) return "stock_rest_fixture_saved_route_unavailable";
                const auto saved_level = level->GetPropertyValueInContainer(save);
                const auto saved_marker = marker->GetPropertyValueInContainer(save);
                row += std::format("\nstock-rest-route\t{}\t{}", RC::to_utf8_string(*saved_level),
                    RC::to_utf8_string(*saved_marker));
                if (streamed || spawned)
                {
                    auto* entrance = field<U::FStrProperty>(save, STR("Entrance"));
                    if (!entrance) return "stock_rest_fixture_saved_entrance_unavailable";
                    const auto stock_entrance = entrance->GetPropertyValueInContainer(save);
                    row += "\nstock-rest-entrance\t" + RC::to_utf8_string(*stock_entrance);
                    const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
                    if (!host || !host->roster) return "stock_rest_fixture_saved_scope_unavailable";
                    std::string_view diagnostic;
                    const auto route = stock_rest::inspect_saved_rest(*host, diagnostic);
                    const auto actor = spawned ? std::string("PlayerStart ") +
                        stock_rest_fixture_map + ".Observitory_P:PersistentLevel.PlayerStart_4" :
                        RC::to_utf8_string(bed->GetFullName());
                    if (spawned)
                    {
                        static_cast<U::AActor*>(bed)->K2_DestroyActor();
                        if (live(runtime_bed.Get()) &&
                            bool_field(runtime_bed.Get(), STR("bActorIsBeingDestroyed"), false))
                            return "stock_rest_fixture_actor_still_active";
                    }
                    const auto recover = stock_rest::inspect_recovery(*host, &diagnostic);
                    if (!route || !recover || recover->actor != actor ||
                        recover->bed != route->bed)
                        return "stock_rest_fixture_saved_anchor_unavailable " + std::string(diagnostic);
                    const auto warp = stock_rest::warp_saved_rest(*host->roster, save, *route, true, diagnostic);
                    if (!warp || warp->actor != recover->actor || warp->placement != recover->placement)
                        return "stock_rest_fixture_saved_warp_unavailable " + std::string(diagnostic);
                    row += std::format("\nstock-rest-anchor\t{}\t{}", recover->placement, recover->actor);
                }
            }
            return row;
        }

        ObjectArray menus(controller, STR("MenuStack"));
        if (menus.size() != 0) return "stock_rest_fixture_menu_busy";
        const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
        if (!center) return "stock_rest_fixture_bed_box_unavailable";
        if (action == 84 && role == Role::host)
        {
            std::size_t next{};
            auto* actor = static_cast<U::AActor*>(bed);
            const ZoneFixtureRequest host_approach{request.token, "local", request.action, request.serial};
            const auto local = stock_board_approach(seat, host_approach, actor, *center, "stock-rest-approach", &next);
            if (!local.starts_with("stock-rest-approach\t")) return local;
            const ZoneFixtureRequest remote_request{request.token,
                spawned ? request.pawn.substr(8) : request.pawn, request.action, request.serial};
            const auto remote = stock_board_approach(seat, remote_request, actor, *center, "stock-rest-approach", &next);
            if (!remote.starts_with("stock-rest-approach\t")) return remote;
            return std::format("stock-rest-staged\t{}\t{}", *ticks, RC::to_utf8_string(bed->GetFullName()));
        }
        const bool guest = action == 85 && role == Role::client;
        if (!guest && (action != 86 || role != Role::host)) return "stock_rest_fixture_action_unavailable";
        if (!stock_rest_fixture_at_bed(pawn, *center)) return "stock_rest_waiting_bed_approach";

        const auto veto = guest ? stock_rest::ordinary_guest_veto(world, pawn, bed) : std::nullopt;
        if (guest && !veto) return "stock_rest_fixture_guest_guard_not_armed";
        StockRestFixtureMenuGuard menu_guard{world, pawn, bed};
        if (!guest)
        {
            const auto status = stock_rest::ordinary_host_selection_status(world, pawn, bed);
            if (!status || status->pending)
                return "stock_rest_fixture_host_guard_unavailable " + stock_rest_fixture_decisions(status);
            menu_guard.armed = stock_rest::set_ordinary_host_fixture_menu_guard(world, pawn, bed, true);
            if (!menu_guard.armed) return "stock_rest_fixture_host_menu_guard_unavailable";
        }

        const U::FWeakObjectPtr previous_player{object_field(bed, STR("Player"))};
        if (!stock_rest_fixture_interaction(pawn, bed, box) || !live(controller) ||
            !live(pawn) || !live(save) || object_field(pawn, STR("Save")) != save)
            return "stock_rest_fixture_bed_interaction_unavailable";
        if (guest)
        {
            const auto after = stock_rest_fixture_clock(save);
            const auto denied = stock_rest::ordinary_guest_veto(world, pawn, bed);
            const auto depth = menus.size();
            const bool same_player = object_field(bed, STR("Player")) == previous_player.Get();
            if (!denied || denied->status != "guest_interaction_denied" || denied->count != veto->count + 1 ||
                depth != 0 || !same_player || after != ticks)
                return std::format("stock_rest_fixture_guest_bed_not_denied depth={} owner_unchanged={} clock_unchanged={} veto={}",
                                   depth, same_player, after == ticks, denied ? denied->status : "unbound");
            const U::FVector isolated{(*center)[0], (*center)[1], (*center)[2] + 5000.};
            auto* extra = stock_weather_spawn(world, static_cast<U::AActor*>(pawn),
                bed->GetClassPrivate(), isolated, 1, [](U::AActor*) { return true; });
            if (!extra) return "stock_rest_fixture_extra_bed_unavailable";
            const U::FWeakObjectPtr extra_ref{extra};
            auto* extra_box = object_field(extra, STR("Box"));
            const auto extra_name = RC::to_utf8_string(extra->GetFullName());
            const U::FWeakObjectPtr extra_owner{object_field(extra, STR("Player"))};
            const bool invoked = extra != bed && !extra->HasAnyFlags(U::RF_WasLoaded) &&
                exact(extra_box, stock_box_type) && extra_box->GetOuterPrivate() == extra &&
                stock_rest_fixture_interaction(pawn, extra, extra_box);
            const auto extra_denial = stock_rest::ordinary_guest_veto(world, pawn, extra_ref.Get());
            const bool verified = invoked && extra_ref.Get() == extra && extra_denial &&
                extra_denial->status == "guest_interaction_denied" && extra_denial->count == denied->count + 1 &&
                live(controller) && menus.size() == 0 && object_field(extra, STR("Player")) == extra_owner.Get() &&
                stock_rest_fixture_clock(save) == ticks;
            if (extra_ref.Get() == extra && live(extra)) extra->K2_DestroyActor();
            if (!verified) return "stock_rest_fixture_extra_bed_not_denied";
            return std::format("stock-rest-guest-denied\t{}\t{}\t{}", *ticks, *after, extra_name);
        }

        auto* screen = menus.size() == 1 ? menus.at(0) : nullptr;
        auto* maximum = field<U::FIntProperty>(screen, STR("Max"));
        auto* count = field<U::FIntProperty>(screen, STR("Count"));
        if (!exact(screen, stock_rest_fixture_sleep_menu) || screen->GetWorld() != world ||
            object_field(screen, STR("Bed")) != bed || object_field(screen, STR("As Game Instance FP")) != instance ||
            object_field(bed, STR("Player")) != pawn || !maximum || maximum->GetPropertyValueInContainer(screen) != 10 ||
            !count) return "stock_rest_fixture_sleep_menu_unavailable";
        const auto owner = widget_player(screen);
        if (!owner || (*owner && *owner != controller)) return "stock_rest_fixture_sleep_menu_owner_unavailable";

        auto* select = stock_rest_fixture_script(screen, stock_rest_fixture_select, 1, sizeof(std::int32_t));
        auto* confirm = stock_rest_fixture_script(screen, stock_rest_fixture_confirm, 0, 0);
        U::FIntProperty* input{};
        if (select)
            for (auto* candidate : U::TFieldRange<U::FProperty>(select, U::EFieldIterationFlags::None))
                if (candidate->HasAnyPropertyFlags(U::CPF_Parm))
                    input = stock_rest_fixture_input<U::FIntProperty>(select, candidate->GetFName().ToString().c_str(), 0);
        if (!input || !confirm) return "stock_rest_fixture_sleep_menu_schema_unavailable";
        std::int32_t argument{};
        input->SetPropertyValueInContainer(&argument, stock_rest_fixture_hours);
        screen->ProcessEvent(select, &argument);
        if (menus.size() != 1 || menus.at(0) != screen || !live(screen) ||
            count->GetPropertyValueInContainer(screen) != stock_rest_fixture_hours)
            return "stock_rest_fixture_sleep_value_unverified";
        const auto selected_ticks = stock_rest_fixture_clock(save);
        if (!selected_ticks || selected_ticks != ticks) return "stock_rest_fixture_clock_changed_before_confirmation";
        screen->ProcessEvent(confirm, nullptr);
        const auto selection = stock_rest::ordinary_host_selection_status(world, pawn, bed);
        const auto confirmed_ticks = stock_rest_fixture_clock(save);
        if (!live(controller) || !live(pawn) || object_field(controller, STR("Pawn")) != pawn || menus.size() != 0 ||
            !selection || !selection->armed || !selection->lease_fresh || !selection->request_fresh ||
            !selection->pending || selection->decision != "selected" || selection->hours != stock_rest_fixture_hours ||
            selection->insomnia || confirmed_ticks != selected_ticks)
            return std::format("stock_rest_fixture_sleep_handoff_unverified clock_unchanged={} {}",
                confirmed_ticks == selected_ticks, stock_rest_fixture_decisions(selection));
        return std::format("stock-rest-confirmed\t{}\t{}\t{}\t{}\t{}\t{}", selection->hours, *selected_ticks,
            *confirmed_ticks, selection->decision, RC::to_utf8_string(bed->GetFullName()), RC::to_utf8_string(pawn->GetFullName()));
    }
}
