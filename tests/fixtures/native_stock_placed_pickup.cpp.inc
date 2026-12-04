// Private paired proof of ordinary stock loose pickup through Interact and Nearby.
#include "authored_pickup.hpp"
#include "guest_drop_projection.hpp"
#include "interaction_input.hpp"
#include "stock_quest_journal.hpp"
#include "zone_exit.hpp"
#include <tuple>
#include <Unreal/UObjectHashTables.hpp>

namespace silverfish::stock_door_fixture
{
    std::string_view press_with_focus(RC::Unreal::UObject*, RC::Unreal::UObject*,
                                      const std::array<double, 3>&, const char*, std::string&);
}

namespace
{
    namespace placed_pickup = silverfish::native_authored_pickup;
    constexpr auto stock_placed_flag = "SILVERFISH_COOP_NATIVE_STOCK_PLACED_PICKUP_PROOF";
    constexpr auto stock_placed_base = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr std::string_view stock_placed_book = ".Item_Book_FreshEpoc01_C_1";
    constexpr std::string_view stock_placed_board = ".Item_CompBoard_C_2";

    struct StockPlacedWitness
    {
        U::FWeakObjectPtr world, guest, nearby_screen, staged_board;
        std::optional<U::FVector> board_home;
        std::array<std::string, 2> sources, classes;
        std::array<std::size_t, 2> next_approach{};
        bool opening_inventory{};
    };

    StockPlacedWitness stock_placed_witness;

    bool stock_placed_pickup_fixture_enabled()
    {
        static const bool permitted = zone_fixture_enabled() && stock_inventory_fixture_enabled() &&
            stock_crate_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_PLACED_PICKUP_PROOF");
        return permitted;
    }

    U::UObject* stock_placed_guest_save(const Seat& seat, std::string_view owner, U::AActor*& guest)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        const auto roster = session::observe_host_roster(world, stock_merchant_map, seat.controller.Get(), pawn, 1);
        if (!roster.roster || roster.roster->driver != seat.driver.Get() || roster.roster->guests.size() != 1)
            return nullptr;
        const auto guests = silverfish::native_host_guest_save::live_guests(
            *roster.roster, save, silverfish::native_save_scope::selected_id());
        if (guests.size() != 1 || guests.front().pawn_name != owner) return nullptr;
        const auto& peer = guests.front();
        if (!stock_actor(peer.pawn, world, 3) || !bool_field(peer.pawn, STR("Dead"), false) ||
            peer.save == save || !exact(peer.save, stock_merchant_save) || object_field(peer.pawn, STR("Save")) != peer.save)
            return nullptr;
        guest = peer.pawn;
        return peer.save;
    }

    U::AActor* stock_placed_actor(U::UWorld* world, std::string_view source)
    {
        if (!live(world) || !U::UnrealInitializer::ShouldUseHashTables()) return nullptr;
        const auto prefix = RC::to_utf8_string(world->GetPathName()) + ":PersistentLevel.";
        if (!source.starts_with(prefix) || source.size() <= prefix.size()) return nullptr;
        auto* level = object_field(world, STR("PersistentLevel"));
        if (!live(level) || level->GetOuterPrivate() != world || level->GetName() != STR("PersistentLevel")) return nullptr;
        const auto leaf = RC::to_generic_string(source.substr(prefix.size()));
        const U::FName name{leaf.c_str(), U::FNAME_Find};
        if (name.IsNone()) return nullptr;
        auto* actor = U::Cast<U::AActor>(U::FUObjectHashTables::Get().StaticFindObjectFast(nullptr, level, name));
        auto* base = find<U::UClass>(stock_placed_base);
        if (!live(actor) || !base || !actor->IsA(base) || RC::to_utf8_string(actor->GetPathName()) != source ||
            actor->GetWorld() != world || actor->GetOuterPrivate() != level ||
            !bool_field(actor, STR("bActorIsBeingDestroyed"), false)) return nullptr;
        return actor;
    }

    bool stock_placed_position_board(U::AActor* board, const U::FVector& location)
    {
        const auto facing = board->K2_GetActorRotation();
        if (!silverfish::native_actor_pose::set_location_rotation(board, {location.X(), location.Y(), location.Z()},
            {facing.GetPitch(), facing.GetYaw(), facing.GetRoll()})) return false;
        const auto at = board->K2_GetActorLocation();
        return std::hypot(at.X() - location.X(), at.Y() - location.Y(), at.Z() - location.Z()) < 0.5;
    }

    bool stock_placed_expose_board(U::UWorld* world, U::AActor* actor, std::string_view source)
    {
        if (!source.ends_with(stock_placed_board)) return true;
        auto& witness = stock_placed_witness;
        if (witness.board_home && witness.staged_board.Get() != actor) return false;
        auto* book = stock_placed_actor(world, RC::to_utf8_string(world->GetPathName()) +
            ":PersistentLevel" + std::string{stock_placed_book});
        if (!book || !bool_field(book, STR("bHidden"), true) || book->GetActorEnableCollision()) return false;
        if (!witness.board_home)
        {
            witness.staged_board = actor;
            witness.board_home = actor->K2_GetActorLocation();
        }
        // The exact Board begins inside a locked locker. Reuse the retired book's
        // exposed placement so stock Nearby can see it without skipping the UI.
        return stock_placed_position_board(actor, book->K2_GetActorLocation());
    }

    bool stock_placed_restore_board(U::UWorld* world)
    {
        auto& witness = stock_placed_witness;
        if (!witness.board_home) return true;
        auto* board = U::Cast<U::AActor>(witness.staged_board.Get());
        if (witness.world.Get() != world || !live(board) || board->GetWorld() != world ||
            !stock_placed_position_board(board, *witness.board_home)) return false;
        witness.staged_board.Reset();
        witness.board_home.reset();
        return true;
    }

    std::string stock_placed_stage(const Seat& seat, const ZoneFixtureRequest& request, U::UWorld* world,
        std::string_view mode, std::string_view owner)
    {
        U::AActor* guest{};
        if (!stock_placed_guest_save(seat, owner, guest)) return "stock_placed_waiting_exact_guest";
        auto& witness = stock_placed_witness;
        if (witness.world.Get() != world || witness.guest.Get() != guest)
        {
            witness = {};
            witness.world = world;
            witness.guest = guest;
        }
        if (mode == "nearby-restore")
            return stock_placed_restore_board(world) ? "stock-placed-board-restored" : "stock_placed_fixture_board_restore";
        const std::size_t index = mode == "nearby" ? 1 : 0;
        if (index && witness.sources[0].empty()) return "stock_placed_fixture_stage_f_first";

        std::vector<placed_pickup::ResidentSource> sources;
        if (!witness.sources[index].empty())
        {
            auto* actor = stock_placed_actor(world, witness.sources[index]);
            const auto source = placed_pickup::resident_source(world, object_field(actor, STR("Box")));
            if (!source || source->class_path != witness.classes[index]) return "stock_placed_fixture_source_changed";
            sources.push_back(*source);
        }
        else
        {
            auto* base = find<U::UClass>(stock_placed_base);
            if (!base) return "stock_placed_waiting_stock_class";
            std::vector<U::AActor*> actors;
            U::UGameplayStatics::GetAllActorsOfClass(world, base, actors);
            for (auto* actor : actors)
                if (auto source = placed_pickup::resident_source(world, object_field(actor, STR("Box")));
                    source && source->source != witness.sources[1 - index])
                    sources.push_back(std::move(*source));
            if (sources.empty()) return "stock_placed_fixture_qualified_sources_unavailable";
            constexpr std::array preferred{stock_placed_book, stock_placed_board};
            const auto origin = static_cast<U::AActor*>(seat.pawn.Get())->K2_GetActorLocation();
            const auto order = [&](const auto& source) {
                const auto location = static_cast<U::AActor*>(source.actor)->K2_GetActorLocation();
                const auto distance = std::hypot(location.X() - origin.X(), location.Y() - origin.Y(), location.Z() - origin.Z());
                return std::tuple{!source.source.ends_with(preferred[index]), index && source.class_path == witness.classes[0],
                    std::isfinite(distance) ? distance : 1e9, std::string_view{source.source}};
            };
            std::ranges::sort(sources, {}, order);
        }

        ZoneFixtureRequest approach{request.token, std::string{owner}, request.action, request.serial};
        for (const auto& source : sources)
        {
            auto* actor = static_cast<U::AActor*>(source.actor);
            if (index && !stock_placed_expose_board(world, actor, source.source))
                return "stock_placed_fixture_board_exposure";
            const auto point = zone_fixture_vector(source.box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!point) continue;
            const auto result = stock_board_approach(seat, approach, actor, *point,
                "stock-placed-approach", &witness.next_approach[index]);
            if (!result.starts_with("stock-placed-approach\t")) continue;
            witness.sources[index] = source.source;
            witness.classes[index] = source.class_path;
            return std::format("stock-placed-staged\t{}\t{}", source.source, source.class_path);
        }
        return "stock_placed_waiting_approach";
    }

    std::optional<MerchantGuid> stock_placed_floor_row(U::UWorld* world, U::UObject* screen, U::UObject* pawn,
        U::AActor* actor, const MerchantItems& items, std::string_view& state)
    {
        state = "floor-array-schema";
        auto* item_array = items.array(screen, STR("FloorItems"));
        ObjectArray actors(screen, STR("FloorActors"));
        if (!item_array || actors.size() < 0 || actors.size() > stock_merchant_row_limit) return {};
        U::FScriptArrayHelper rows(item_array, item_array->ContainerPtrToValuePtr<void>(screen));
        state = "floor-array-length";
        if (rows.Num() != actors.size()) return {};
        state = "actor-absent";
        for (int index = 0; index < rows.Num(); ++index)
        {
            if (actors.at(index) != actor) continue;
            const auto* row = rows.GetRawPtr(index);
            state = "row-class";
            if (items.type(row) != actor->GetClassPrivate()) return {};
            const auto guid = items.identity(row);
            state = "row-qualification";
            const auto qualified = placed_pickup::resident_nearby_source(world, screen, pawn, guid);
            if (qualified && qualified->actor == actor)
            {
                state = "card-absent";
                return guid;
            }
            return {};
        }
        return {};
    }

    U::UObject* stock_placed_floor_card(U::UObject* screen, U::UObject* manager,
        const MerchantItems& items, const MerchantGuid& guid)
    {
        auto* floor = object_field(screen, STR("FloorPanel"));
        ObjectArray cards(floor, STR("Cards"));
        if (cards.size() < 0 || cards.size() > stock_merchant_row_limit) return nullptr;
        for (int index = 0; index < cards.size(); ++index)
        {
            auto* card = cards.at(index);
            if (!exact(card, stock_merchant_card) || object_field(card, STR("InventoryWidget")) != floor ||
                object_field(card, STR("ItemManager")) != manager) continue;
            auto* item = field<U::FStructProperty>(card, STR("Item"));
            if (item && item->GetStruct().Get() == items.row &&
                items.identity(item->ContainerPtrToValuePtr<void>(card)) == guid) return card;
        }
        return nullptr;
    }

    std::string stock_placed_nearby(const Seat& seat, U::UWorld* world, U::AActor* actor,
        std::string_view source, std::string_view class_path, bool close)
    {
        auto* pawn = seat.pawn.Get();
        auto* controller = seat.controller.Get();
        auto& witness = stock_placed_witness;
        if (witness.world.Get() != world || witness.guest.Get() != pawn)
        {
            witness = {};
            witness.world = world;
            witness.guest = pawn;
        }
        const auto scene = session::observe(world, session::Seat::guest, stock_merchant_map, false);
        if (!scene || scene->pawns.empty() || scene->pawns.front().actor != pawn || scene->controller != controller ||
            scene->driver != seat.driver.Get() || scene->server_connection != seat.connection.Get())
            return "stock_placed_waiting_inventory_scope";

        if (!close && !witness.board_home && !stock_placed_expose_board(world, actor, source))
            return "stock_placed_fixture_board_exposure";
        const auto closed = [&]() {
            return stock_placed_restore_board(world) ? std::format("stock-placed-nearby-closed\t{}\t{}", source, class_path)
                                                     : std::string{"stock_placed_fixture_board_restore"};
        };
        ObjectArray stack(controller, STR("MenuStack"));
        constexpr auto opened = "stock_inventory_tab_invoked";
        if (stack.size() == 0)
        {
            witness.opening_inventory = false;
            witness.nearby_screen = U::FWeakObjectPtr{};
            if (close) return closed();
            const auto tap = silverfish::stock_door_fixture::press_stock_inventory_tab(pawn);
            if (tap != opened) return "stock_placed_waiting_inventory_input";
            witness.opening_inventory = true;
            return "stock_placed_waiting_inventory_menu";
        }
        const auto inventory = silverfish::native_inventory_view::observe_ordinary(*scene);
        if (!inventory || stack.size() != 1 || stack.at(0) != inventory->screen)
            return "stock_placed_waiting_inventory_menu";
        auto* screen = inventory->screen;
        if (witness.opening_inventory)
        {
            witness.nearby_screen = screen;
            witness.opening_inventory = false;
        }
        if (witness.nearby_screen.Get() != screen) return "stock_placed_fixture_inventory_not_owned";
        if (close)
        {
            if (silverfish::stock_door_fixture::press_stock_inventory_tab(pawn) != opened)
                return "stock_placed_waiting_inventory_close";
            return ObjectArray(controller, STR("MenuStack")).size() == 0
                ? closed()
                : "stock_placed_waiting_inventory_close";
        }

        const MerchantItems items;
        if (!items.valid()) return "stock_placed_fixture_item_schema";
        std::string_view row_state;
        const auto guid = stock_placed_floor_row(world, screen, pawn, actor, items, row_state);
        auto* manager = object_field(screen, STR("ItemManager"));
        if (!exact(manager, stock_merchant_manager) || object_field(manager, STR("ParentScreen")) != screen)
            return "stock_placed_waiting_nearby_manager";
        auto* card = guid ? stock_placed_floor_card(screen, manager, items, *guid) : nullptr;
        if (!card)
        {
            const auto at = actor->K2_GetActorLocation();
            const auto here = static_cast<U::AActor*>(pawn)->K2_GetActorLocation();
            return std::format("stock_placed_waiting_nearby_card\t{}\tdistance={:.1f}\tactors={}\tcards={}",
                row_state, std::hypot(at.X() - here.X(), at.Y() - here.Y(), at.Z() - here.Z()),
                ObjectArray(screen, STR("FloorActors")).size(),
                ObjectArray(object_field(screen, STR("FloorPanel")), STR("Cards")).size());
        }

        auto* open = stock_merchant_method(manager, STR("OpenContextMenu"), 1, sizeof(void*));
        auto* input = field<U::FObjectProperty>(open, STR("ItemCard"));
        auto* pickup = stock_merchant_method(manager, STR("ActionPickup"), 0, 0);
        if (!input || input->GetPropertyClass().Get() != find<U::UClass>(stock_merchant_card) ||
            input->GetOffset_Internal() != 0 || !input->HasAnyPropertyFlags(U::CPF_Parm) || !pickup)
            return "stock_placed_fixture_context_schema";
        manager->ProcessEvent(open, &card);
        auto* context = object_field(manager, STR("ItemContextMenu"));
        if (!exact(context, stock_merchant_context) || object_field(context, STR("Item Card")) != card ||
            object_field(context, STR("ItemManager")) != manager ||
            merchant_calls::read_bool(context, STR("/Script/UMG.Widget:IsVisible")) != true)
            return "stock_placed_waiting_nearby_context";
        manager->ProcessEvent(pickup, nullptr);
        return std::format("stock-placed-nearby\t{}\t{}", source, class_path);
    }

    std::string stock_placed_view(U::UObject* save, U::AActor* actor, std::string_view source, std::string_view class_path)
    {
        const MerchantItems items;
        auto* array = items.array(save, STR("PlayerBackpack"));
        if (!items.valid() || !array) return "stock_placed_fixture_item_schema";
        U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(save));
        if (rows.Num() > stock_merchant_row_limit) return "stock_placed_fixture_backpack_unavailable";
        std::vector<std::string> selected;
        for (int index = 0; index < rows.Num(); ++index)
        {
            const auto* row = rows.GetRawPtr(index);
            if (items.type(row) != actor->GetClassPrivate()) continue;
            const auto guid = items.identity(row);
            if (guid == MerchantGuid{}) return "stock_placed_fixture_item_identity";
            selected.push_back(std::format("{}:{}", stock_merchant_identity(guid), items.rounds->GetPropertyValueInContainer(row)));
        }
        std::ranges::sort(selected);
        std::string values;
        for (const auto& row : selected)
        {
            if (!values.empty()) values += ',';
            values += row;
        }
        const bool visible = bool_field(actor, STR("bHidden"), false);
        if (visible != actor->GetActorEnableCollision()) return "stock_placed_waiting_actor_visibility";
        return std::format("stock-placed-view\t{}\t{}\t{}\t{}", source, class_path, visible ? 1 : 0,
            values.empty() ? "-" : values);
    }

    std::string stock_pickup_press(const Seat& seat, U::UObject* actor, U::UObject* box, const char* flag)
    {
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        auto* camera = object_field(pawn, STR("Camera"));
        constexpr auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        const auto center = zone_fixture_vector(box, location);
        const auto control = stock_melee_control_rotation(controller);
        auto* relative = field<U::FStructProperty>(camera, STR("RelativeRotation"));
        if (!center || !control || !exact(camera, STR("/Script/Engine.CameraComponent")) ||
            camera->GetOuterPrivate() != pawn || object_field(pawn, STR("Controller")) != controller ||
            !relative || relative->GetSize() != sizeof(FixtureVector) ||
            relative->GetStruct().Get() != find<U::UScriptStruct>(melee_fixture_rotator))
            return "stock_placed_fixture_aim_schema";

        const auto original_facing = pawn->K2_GetActorRotation();
        melee_fixture::StockCameraPose original_camera;
        std::memcpy(original_camera.rotation.data(), relative->ContainerPtrToValuePtr<void>(camera), sizeof(FixtureVector));
        const U::FWeakObjectPtr pawn_ref{pawn}, controller_ref{controller}, camera_ref{camera}, actor_ref{actor};
        const auto restore = [&] {
            if (pawn_ref.Get() != pawn || controller_ref.Get() != controller || camera_ref.Get() != camera ||
                object_field(pawn, STR("Controller")) != controller || object_field(pawn, STR("Camera")) != camera)
                return false;
            const bool facing = pawn->K2_SetActorRotation(original_facing, false);
            const bool controlled = stock_melee_control(controller, *control);
            const bool viewed = melee_fixture::restore_stock_camera_pose(camera, original_camera);
            if (facing && controlled && viewed)
                if (auto* current = actor_ref.Get()) (void)stock_melee_focus(pawn, current);
            return facing && controlled && viewed;
        };

        std::vector<FixtureVector> points{*center};
        const auto extent = zone_fixture_vector(box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        if (extent)
        {
            constexpr std::array axes{STR("/Script/Engine.SceneComponent:GetForwardVector"),
                STR("/Script/Engine.SceneComponent:GetRightVector"), STR("/Script/Engine.SceneComponent:GetUpVector")};
            for (std::size_t axis = 0; axis < axes.size(); ++axis)
            {
                const auto direction = zone_fixture_vector(box, axes[axis]);
                if (!direction || (*extent)[axis] < 1. || std::abs(std::hypot(
                    (*direction)[0], (*direction)[1], (*direction)[2]) - 1.) > .01) continue;
                const double offset = std::min(20., (*extent)[axis] * .60);
                for (const double sign : {1., -1.})
                {
                    auto point = *center;
                    for (std::size_t component = 0; component < point.size(); ++component)
                        point[component] += sign * offset * (*direction)[component];
                    points.push_back(point);
                }
            }
        }

        std::string_view result = "door_fixture_guest_not_at_knob";
        std::string hit = "none";
        FixtureVector last_eye{};
        double reach{};
        for (const auto& point : points)
        {
            const auto eye = zone_fixture_vector(camera, location);
            if (!eye) return "stock_placed_fixture_camera_location";
            last_eye = *eye;
            const double x = point[0] - (*eye)[0], y = point[1] - (*eye)[1], z = point[2] - (*eye)[2];
            const double planar = std::hypot(x, y);
            reach = std::hypot(planar, z);
            if (planar < 1. || reach >= 250.) continue;
            constexpr double degrees = 180. / std::numbers::pi;
            auto facing = original_facing;
            facing.SetPitch(0.);
            facing.SetYaw(std::atan2(y, x) * degrees);
            facing.SetRoll(0.);
            const auto aimed_eye = pawn->K2_SetActorRotation(facing, false) ? zone_fixture_vector(camera, location) : std::nullopt;
            bool aligned = false;
            if (aimed_eye)
            {
                const double dx = point[0] - (*aimed_eye)[0], dy = point[1] - (*aimed_eye)[1], dz = point[2] - (*aimed_eye)[2];
                const FixtureVector aim{std::atan2(dz, std::hypot(dx, dy)) * degrees, std::atan2(dy, dx) * degrees, 0.};
                melee_fixture::StockCameraPose temporary;
                aligned = stock_melee_control(controller, aim) &&
                    melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{aim, {}}, temporary);
            }
            if (aligned)
            {
                hit = "none";
                result = silverfish::stock_door_fixture::press_with_focus(pawn, box, point, flag, hit);
            }
            if (!restore()) return "stock_placed_fixture_aim_restore_unverified";
            if (!aligned) return "stock_placed_fixture_aim_control_unavailable";
            if (result == "stock_interact_pressed")
                return std::string{result};
            if (result != "door_fixture_guest_not_at_knob" && result != "door_fixture_stock_focus_missed_exact_knob")
            {
                if (result == "door_fixture_guest_input_not_ready" || result == "door_fixture_stock_input_not_ready")
                    return std::format("stock_placed_waiting_interact\t{}", result);
                return std::format("stock_placed_fixture_interact_unverified\t{}", result);
            }
        }
        return std::format("stock_placed_waiting_interact\t{}\treach={:.0f}\tpoints={}\thit={}"
            "\teye={:.1f},{:.1f},{:.1f}\tbox={:.1f},{:.1f},{:.1f}",
            result, reach, points.size(), hit, last_eye[0], last_eye[1], last_eye[2],
            (*center)[0], (*center)[1], (*center)[2]);
    }

    std::string stock_placed_press(const Seat& seat, const placed_pickup::ResidentSource& source,
                                   const char* flag = stock_placed_flag)
    {
        auto result = stock_pickup_press(seat, source.actor, source.box, flag);
        if (result == "stock_interact_pressed")
            return std::format("stock-placed-fired\t{}\t{}", source.source, source.class_path);
        return result;
    }

#if defined(SILVERFISH_PRIVATE_STOCK_DOOR) && defined(SILVERFISH_PRIVATE_STOCK_CRATE)
    constexpr std::string_view quest_pickup_actor =
        "/Game/Classes/Maps/Maps_SafeZones/CoopQuestSublevel.Shop_Smuggler_P:PersistentLevel.Case_HandOff_01_C_1";
    constexpr auto quest_pickup_class = STR("/Game/Classes/Items/Key_Items/Case_HandOff_01.Case_HandOff_01_C");
    DockDoorStream quest_pickup_stream;
    std::size_t quest_pickup_approach{};
    bool quest_pickup_journal_created{};

    std::string stock_timed_pickup_fixture(const Seat& seat, const ZoneFixtureRequest& request, std::string_view verb, bool host)
    {
        static DockDoorStream primary, control;
        static std::size_t approach_index{};
        const bool is_control = verb.starts_with("control-");
        if (is_control) verb.remove_prefix(8);
        auto& slot = is_control ? control : primary;
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        const auto show = [](U::UObject* stream, bool visible) {
            stream_fields::Call call{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            if (!call.set_bool(STR("bInShouldBeVisible"), 0, visible)) return false;
            call.invoke(stream);
            return true;
        };
        if (verb == "load")
        {
            if (slot.current(seat)) return "stock_placed_fixture_timed_already_loaded";
            auto* stream = load_proof_level(world, dock_stream_package,
                is_control ? STR("CoopTimedPickupControl") : STR("CoopTimedPickup"),
                {is_control ? 85000. : 65000., 70000., 8000.});
            if (!stream || !show(stream, false)) return "stock_placed_fixture_timed_load";
            slot = {seat.world, seat.driver, U::FWeakObjectPtr{stream}};
            approach_index = 0;
            return "stock-placed-timed-load";
        }
        auto* stream = slot.current(seat) ? slot.stream.Get() : nullptr;
        const auto state = live(stream) ? read_dock_door_stream(stream) : std::nullopt;
        if (!state) return "stock_placed_fixture_timed_scope";
        if (verb == "unload" && host)
        {
            stream_fields::Call loaded{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            if (!loaded.set_bool(STR("bInShouldBeLoaded"), 0, false) ||
                !show(stream, false)) return "stock_placed_fixture_timed_setter";
            loaded.invoke(stream);
            return "stock-placed-timed-unload";
        }
        if (verb == "unloaded") return !state->loaded && !state->visible && !state->level ?
            "stock-placed-timed-unloaded" : "stock_placed_waiting_timed_unload";
        if (verb == "reload" && host && !state->loaded && !state->visible && !state->level)
        {
            stream_fields::Call loaded{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            if (!loaded.set_bool(STR("bInShouldBeLoaded"), 0, true)) return "stock_placed_fixture_timed_setter";
            loaded.invoke(stream);
            return "stock-placed-timed-reload";
        }
        if (!state->loaded || !live(state->level)) return "stock_placed_waiting_timed_level";
        const auto path = state->level->GetPathName() + STR(".Item_Bandage_C_1");
        auto* actor = find<U::AActor>(path.c_str());
        if (!live(actor) || actor->GetLevel() != state->level) return "stock_placed_waiting_timed_actor";
        if (verb == "activate")
        {
            auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
            auto* amount = field<U::FIntProperty>(actor, STR("Ammo"));
            if (!mode || !amount || state->visible) return "stock_placed_fixture_timed_respawn";
            // Author the test variant before Unreal runs the stock BeginPlay and HandleRespawn sequence.
            mode->SetPropertyValueInContainer(actor, 1);
            amount->SetPropertyValueInContainer(actor, 3);
            return show(stream, true) ? "stock-placed-timed-activate" : "stock_placed_fixture_timed_setter";
        }
        if (!state->visible) return "stock_placed_waiting_timed_visible";
        const auto source = std::format("{}|{}", stock_merchant_map, RC::to_utf8_string(path));
        const auto class_path = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
        if (verb == "observe")
            return std::format("stock-placed-timed-observed\t{}\t{}\t{}", source, class_path,
                !bool_field(actor, STR("bHidden"), true) && actor->GetActorEnableCollision());
        if (host) return "stock_placed_fixture_timed_argument";
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        if (verb == "view") return stock_placed_view(object_field(pawn, STR("Save")), actor, source, class_path);
        auto* box = object_field(actor, STR("Box"));
        if (verb == "approach")
        {
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!point) return "stock_placed_fixture_timed_box";
            const ZoneFixtureRequest approach{request.token, "local", request.action, request.serial};
            const auto result = stock_board_approach(seat, approach, actor, *point,
                "stock-placed-timed-approach", &approach_index);
            return result.starts_with("stock-placed-timed-approach\t") ? "stock-placed-timed-approach" : result;
        }
        if (verb != "press") return "stock_placed_fixture_timed_argument";
        const auto qualified = placed_pickup::resident_source(world, box);
        return qualified && qualified->source == source && qualified->class_path == class_path
            ? stock_placed_press(seat, *qualified) : "stock_placed_waiting_timed_source";
    }

    bool prepare_quest_pickup_journal(U::UObject* instance, U::UObject* save, U::AActor* actor, const U::FName& quest)
    {
        TurninMap active;
        auto* row = active.bind<U::FStructProperty>(save, STR("ActiveQuests"));
        auto* schema = row ? row->GetStruct().Get() : nullptr;
        auto* step = field<U::FIntProperty>(schema, STR("Current_Step_40_D0772E7742BFEF4B5AFE66AECB42B01A"));
        auto* final = field<U::FIntProperty>(schema, STR("Objective_FinalStep_57_F5A16DBF4E231A030BBD9F864F62A14B"));
        auto* items = field<U::FArrayProperty>(schema, STR("Objective_Items_56_9FD46BE9431873A188AED4B08F0AF083"));
        auto* item = items ? U::CastField<U::FClassProperty>(items->GetInner()) : nullptr;
        auto* bandage = find<U::UClass>(fixture_bandage_class);
        auto* method = instance->GetClassPrivate()->GetFunctionByNameInChain(U::FName{STR("AddQuest_ByName"), U::FNAME_Find});
        auto* key = field<U::FNameProperty>(method, STR("Quest_ID"));
        if (!step || !final || !item || !bandage || active.row(quest) || !key || key->GetOffset_Internal() ||
            !key->HasAnyPropertyFlags(U::CPF_Parm) || method->GetNumParms() != 1 ||
            method->GetParmsSize() != sizeof(U::FName) || method->GetReturnProperty()) return false;
        const U::FWeakObjectPtr case_lifetime{actor}, save_lifetime{save};
        U::FName arguments = quest;
        instance->ProcessEvent(method, &arguments);
        if (save_lifetime.Get() != save || object_field(instance, STR("SaveSlot_Ref")) != save) return false;
        auto* entry = active.row(quest);
        if (!entry) return false;
        U::FScriptArrayHelper objectives(items, items->ContainerPtrToValuePtr<void>(entry));
        const bool authored = case_lifetime.Get() == actor && step->GetPropertyValueInContainer(entry) == 1 &&
            objectives.Num() == 1 && item->GetObjectPropertyValue(objectives.GetRawPtr()) == actor->GetClassPrivate();
        if (authored)
        {
            item->SetObjectPropertyValue(objectives.GetRawPtr(objectives.AddValues(1)), bandage);
            final->SetPropertyValueInContainer(entry, 3);
            namespace journal = silverfish::native_stock_quest_journal;
            if (journal::active_item_objective(save, quest, bandage) &&
                journal::active_item_objective(save, quest, actor->GetClassPrivate())) return true;
        }
        (void)active.remove(quest, row);
        return false;
    }

    bool notify_quest_pickup(U::AActor* actor, U::AActor* pawn)
    {
        auto* ping = actor->GetFunctionByNameInChain(U::FName{STR("Send_GlobalPing_ToActor"), U::FNAME_Find});
        auto* key = field<U::FStrProperty>(ping, STR("Ping_ID"));
        auto* sender = field<U::FObjectProperty>(ping, STR("SendingActor"));
        if (!key || !sender || !pawn->IsA(sender->GetPropertyClass().Get()) || ping->GetNumParms() != 2 ||
            ping->GetParmsSize() != 24 || ping->GetReturnProperty() || key->GetOffset_Internal() != 0 ||
            key->GetSize() != sizeof(U::FString) || sender->GetOffset_Internal() != 16 ||
            !key->HasAnyPropertyFlags(U::CPF_Parm) || !sender->HasAnyPropertyFlags(U::CPF_Parm)) return false;
        alignas(8) std::array<std::byte, 24> arguments{};
        key->InitializeValue_InContainer(arguments.data());
        key->SetPropertyValueInContainer(arguments.data(), U::FString{STR("Ping_NewQuest")});
        sender->SetObjectPropertyValue(sender->ContainerPtrToValuePtr<void>(arguments.data()), pawn);
        const U::FWeakObjectPtr instance{actor};
        actor->ProcessEvent(ping, arguments.data());
        key->DestroyValue_InContainer(arguments.data());
        return instance.Get() == actor;
    }

    bool reveal_quest_pickup(U::UWorld* world, U::AActor* actor)
    {
        auto* book = stock_placed_actor(world, RC::to_utf8_string(world->GetPathName()) +
            ":PersistentLevel" + std::string{stock_placed_book});
        // Use the stock book's exposed position for the ordinary Interact approach.
        if (!book || !stock_placed_position_board(actor, book->K2_GetActorLocation())) return false;
        actor->SetActorHiddenInGame(false);
        actor->SetActorEnableCollision(true);
        return true;
    }

    std::string stock_quest_pickup_fixture(const Seat& seat, const ZoneFixtureRequest& request, bool host)
    {
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        const std::string_view verb = request.pawn;
        const U::FName quest{STR("Clct_HandOff_01"), U::FNAME_Find};
        if (verb == "quest-load")
        {
            if (quest_pickup_stream.current(seat)) return "stock_placed_fixture_quest_already_loaded";
            auto* stream = load_proof_level(world, STR("/Game/Classes/Maps/Maps_SafeZones/Shop_Smuggler_P"),
                STR("CoopQuestSublevel"), {host ? 67000. : 69000., 65000., 2000.});
            if (!stream) return "stock_placed_fixture_quest_load_unavailable";
            quest_pickup_stream = {seat.world, seat.driver, U::FWeakObjectPtr{stream}};
            quest_pickup_approach = 0;
            quest_pickup_journal_created = false;
            return "stock-placed-quest-load";
        }
        if (!quest_pickup_stream.current(seat)) return "stock_placed_fixture_quest_stream_scope";
        auto* stream = quest_pickup_stream.stream.Get();
        const auto state = live(stream) ? read_dock_door_stream(stream) : std::nullopt;
        if (!state) return "stock_placed_fixture_quest_stream_state";
        if (verb == "quest-hide" || verb == "quest-show" || verb == "quest-unload" || verb == "quest-reload")
        {
            const bool show = verb == "quest-show" || verb == "quest-reload";
            stream_fields::Call visible{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeVisible"), 1, 1};
            stream_fields::Call loaded{stream, STR("/Script/Engine.LevelStreaming:SetShouldBeLoaded"), 1, 1};
            if (!visible.set_bool(STR("bInShouldBeVisible"), 0, show) ||
                !loaded.set_bool(STR("bInShouldBeLoaded"), 0, show)) return "stock_placed_fixture_quest_stream_setter";
            if (verb == "quest-reload") loaded.invoke(stream);
            visible.invoke(stream);
            if (verb == "quest-unload") loaded.invoke(stream);
            return "stock-placed-" + std::string{verb};
        }
        if (verb == "quest-unloaded")
            return !state->loaded && !state->visible && !state->level ?
                "stock-placed-quest-unloaded" : "stock_placed_waiting_quest_unload";
        if (verb == "quest-hidden")
            return state->loaded && !state->visible ?
                "stock-placed-quest-hidden" : "stock_placed_waiting_quest_hide";
        if (verb == "quest-cleanup" && host)
        {
            if (!quest_pickup_journal_created) return "stock-placed-quest-cleanup";
            TurninMap active;
            auto* row = active.bind<U::FStructProperty>(save, STR("ActiveQuests"));
            if (!row || (active.row(quest) && !active.remove(quest, row))) return "stock_placed_fixture_quest_cleanup";
            quest_pickup_journal_created = false;
            return "stock-placed-quest-cleanup";
        }
        auto* actor = silverfish::native_zone::find_streamed_level_actor(world, quest_pickup_actor);
        if (!actor || !state->visible) return "stock_placed_waiting_quest_actor";
        auto* id = field<U::FNameProperty>(actor, STR("Quest_ID"));
        auto* mode = field<U::FByteProperty>(actor, STR("Item_RespawnMode"));
        if (!exact(actor, quest_pickup_class) || actor->GetLevel() != state->level || !id || quest.IsNone() ||
            id->GetPropertyValueInContainer(actor) != quest || !mode) return "stock_placed_fixture_quest_identity";
        if (verb == "quest-author" || (host && verb == "quest-activate"))
        {
            mode->SetPropertyValueInContainer(actor, 2);
            if (verb == "quest-author")
                return notify_quest_pickup(actor, pawn) ? "stock-placed-quest-author" : "stock_placed_fixture_quest_ping";
            if (!prepare_quest_pickup_journal(seat.instance.Get(), save, actor, quest))
                return "stock_placed_fixture_quest_journal";
            quest_pickup_journal_created = true;
            actor->SetActorHiddenInGame(false);
            actor->SetActorEnableCollision(true);
            return "stock-placed-quest-activate";
        }
        auto* box = object_field(actor, STR("Box"));
        const auto source = std::string{stock_merchant_map} + "|" + std::string{quest_pickup_actor};
        const auto class_path = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
        if (verb == "quest-stage" && host)
        {
            return reveal_quest_pickup(world, actor) ? "stock-placed-quest-stage" : "stock_placed_fixture_quest_stage";
        }
        if (verb == "quest-approach" && !host)
        {
            const auto point = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!point) return "stock_placed_fixture_quest_box";
            const ZoneFixtureRequest approach{request.token, "local", request.action, request.serial};
            const auto result = stock_board_approach(seat, approach, actor, *point,
                "stock-placed-quest-approach", &quest_pickup_approach);
            return result.starts_with("stock-placed-quest-approach\t") ? "stock-placed-quest-approach" : result;
        }
        if (verb == "quest-view" && !host)
            return stock_placed_view(save, actor, source, class_path);
        if (verb == "quest-press" && !host)
        {
            const auto qualified = placed_pickup::resident_source(world, box);
            return qualified && qualified->source == source && qualified->class_path == class_path
                ? stock_placed_press(seat, *qualified) : "stock_placed_waiting_quest_source";
        }
        if (verb != "quest-observe") return "stock_placed_fixture_quest_argument";
        const auto at = actor->K2_GetActorLocation();
        return std::format("stock-placed-quest-observed\t{}\t{}\t{}\t{:.4f}\t{:.4f}\t{:.4f}",
            bool_field(actor, STR("bHidden"), true), actor->GetActorEnableCollision(),
            mode->GetPropertyValueInContainer(actor), at.X(), at.Y(), at.Z());
    }
#endif

    std::string stock_placed_pickup_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
        auto* world = static_cast<U::UWorld*>(seat.world.Get());
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* save = object_field(pawn, STR("Save"));
        const bool host = role == Role::host;
        if (!stock_placed_pickup_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !stock_actor(pawn, world, host ? 3 : 2) || !bool_field(pawn, STR("Dead"), false) ||
            !exact(save, stock_merchant_save) || object_field(seat.instance.Get(), STR("SaveSlot_Ref")) != save)
            return "stock_placed_fixture_scope_unavailable";

        const auto argument = std::string_view{request.pawn};
#if defined(SILVERFISH_PRIVATE_STOCK_DOOR) && defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        if (request.action == 113 && argument.starts_with("timed-"))
            return stock_timed_pickup_fixture(seat, request, argument.substr(6), host);
        if (request.action == 113 && argument.starts_with("quest-"))
            return stock_quest_pickup_fixture(seat, request, host);
#endif
        const auto divider = argument.find('|');
        const auto first = argument.substr(0, divider);
        const auto second = divider == argument.npos ? std::string_view{} : argument.substr(divider + 1);
        if (second.find('|') != second.npos) return "stock_placed_fixture_argument";
        if (request.action == 110)
        {
            if (!host || second.empty() || (first != "f" && first != "nearby" && first != "nearby-restore"))
                return "stock_placed_fixture_stage_argument";
            return stock_placed_stage(seat, request, world, first, second);
        }

        auto* actor = stock_placed_actor(world, first);
        if (!actor) return "stock_placed_waiting_exact_actor";
        const auto path = RC::to_utf8_string(actor->GetClassPrivate()->GetPathName());
        if (request.action == 113)
        {
            if (second.empty()) return "stock_placed_fixture_view_argument";
            if (second != "local")
            {
                if (!host) return "stock_placed_fixture_view_owner";
                U::AActor* guest{};
                save = stock_placed_guest_save(seat, second, guest);
                if (!save) return "stock_placed_waiting_exact_guest";
            }
            return stock_placed_view(save, actor, first, path);
        }

        if (host || (request.action != 111 && request.action != 112) ||
            (!second.empty() && (request.action != 112 || second != "close")))
            return "stock_placed_fixture_input_argument";
        if (request.action == 112 && second == "close")
            return stock_placed_nearby(seat, world, actor, first, path, true);
        if (!silverfish::native_interaction_input::resident_loose_pickup_active(pawn))
            return "stock_placed_waiting_resident_input";
        const auto source = placed_pickup::resident_source(world, object_field(actor, STR("Box")));
        if (!source || source->source != first || source->class_path != path) return "stock_placed_fixture_source_unqualified";
        if (request.action == 112) return stock_placed_nearby(seat, world, actor, first, path, false);

        return stock_placed_press(seat, *source);
    }
}


namespace
{
    constexpr auto stock_mushroom_flag = "SILVERFISH_COOP_NATIVE_STOCK_MUSHROOM_PROOF";
    constexpr auto stock_mushroom_patch = STR("/Game/Assets/PCG_Brushes/MushroomPatch_BP.MushroomPatch_BP_C");

    struct MushroomApproach
    {
        U::FWeakObjectPtr world, guest;
        U::FVector original;
        U::FRotator facing;
        struct Attempt
        {
            U::FWeakObjectPtr patch, fruit;
            std::size_t lane{};
        };
        std::array<Attempt, 4> attempts{};
        std::size_t used{};
    };
    MushroomApproach stock_mushroom_approach;

    bool stock_mushroom_fixture_enabled()
    {
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        static const bool permitted = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_MUSHROOM_PROOF");
        return permitted;
#else
        return false;
#endif
    }

    void stock_mushroom_refresh_position(U::AActor* peer)
    {
        auto* update = find<U::UFunction>(STR("/Script/Engine.Actor:ForceNetUpdate"));
        if (update && !update->GetNumParms() && !update->GetParmsSize() && update->HasAnyFunctionFlags(U::FUNC_Native))
            peer->ProcessEvent(update, nullptr);
    }

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
    std::string stock_mushroom_stage(const Seat& seat, U::UWorld* world, U::AActor* guest)
    {
        auto* host = static_cast<U::AActor*>(seat.pawn.Get());
        auto* save = object_field(host, STR("Save"));
        auto* capsule = object_field(guest, STR("CapsuleComponent"));
        auto* height = find<U::UFunction>(STR("/Script/Engine.CapsuleComponent:GetScaledCapsuleHalfHeight"));
        auto* returned = height ? U::CastField<U::FFloatProperty>(height->GetReturnProperty()) : nullptr;
        auto* type = find<U::UClass>(stock_mushroom_patch);
        auto* item = find<U::UClass>(stock_placed_base);
        auto* guid = find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid"));
        auto* live_map = field<U::FMapProperty>(type, STR("SpawnedShrooms"));
        auto* key = live_map ? U::CastField<U::FObjectProperty>(live_map->GetKeyProp()) : nullptr;
        auto* value = live_map ? U::CastField<U::FStructProperty>(live_map->GetValueProp()) : nullptr;
        CrateFixtureFloor floor;
        if (!guest || !type || !item || !guid || !floor.qualified() ||
            !exact(capsule, STR("/Script/Engine.CapsuleComponent")) || capsule->GetOuterPrivate() != guest ||
            !returned || returned->GetOffset_Internal() || height->GetNumParms() != 1 ||
            height->GetParmsSize() != sizeof(float) || !height->HasAnyFunctionFlags(U::FUNC_Native) ||
            !key || key->GetOffset_Internal() || key->GetPropertyClass().Get() != item ||
            !value || value->GetStruct().Get() != guid || value->GetSize() != 16)
            return "stock_mushroom_waiting_patch_schema";
        const auto layout = U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
        if (value->GetOffset_Internal() != layout.ValueOffset) return "stock_mushroom_fixture_map_layout_changed";
        float half{};
        capsule->ProcessEvent(height, &half);
        if (!std::isfinite(half) || half < 20 || half > 150) return "stock_mushroom_fixture_bad_capsule";

        auto& state = stock_mushroom_approach;
        if (state.world.Get() != world || state.guest.Get() != guest)
            state = {world, guest, guest->K2_GetActorLocation(), guest->K2_GetActorRotation()};
        if (state.used == state.attempts.size()) return "stock_mushroom_fixture_approach_limit";
        auto* level = object_field(world, STR("PersistentLevel"));
        std::vector<U::AActor*> patches;
        U::UGameplayStatics::GetAllActorsOfClass(world, type, patches);
        if (patches.size() > 1024) return "stock_mushroom_fixture_patch_limit";
        const auto origin = host->K2_GetActorLocation();
        const auto distance = [&](U::AActor* patch) {
            auto at = patch->K2_GetActorLocation();
            return std::hypot(at.X() - origin.X(), at.Y() - origin.Y(), at.Z() - origin.Z());
        };
        std::erase_if(patches, [&](auto* patch) {
            return !stock_actor(patch, world, 3) || patch->GetClassPrivate() != type || patch->GetOuterPrivate() != level ||
                !patch->HasAnyFlags(U::RF_WasLoaded) || object_field(patch, STR("Save")) != save;
        });
        std::ranges::sort(patches, {}, distance);

        struct Fruit
        {
            U::AActor* patch;
            U::AActor* actor;
            FixtureVector center;
            std::size_t fruit_attempts, patch_attempts;
        };
        std::vector<Fruit> targets;
        for (auto* patch : patches)
        {
            auto* children = live_map->ContainerPtrToValuePtr<U::FScriptMap>(patch);
            if (!children || children->Num() <= 0 || children->Num() > 128 || children->GetMaxIndex() > 256) continue;
            const auto patch_attempts = std::count_if(state.attempts.begin(), state.attempts.end(),
                [&](const auto& attempt) { return attempt.patch.Get() == patch; });
            for (int index = 0; index < children->GetMaxIndex(); ++index)
            {
                if (!children->IsValidIndex(index)) continue;
                auto* fruit = U::Cast<U::AActor>(key->GetObjectPropertyValue(children->GetData(index, layout)));
                if (!stock_actor(fruit, world, 3) || fruit->GetOuterPrivate() != level || !fruit->IsA(item) ||
                    fruit->HasAnyFlags(U::RF_WasLoaded)) continue;
                auto* box = object_field(fruit, STR("Box"));
                const auto center = zone_fixture_vector(box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
                if (!center || !exact(box, stock_box_type) || box->GetOuterPrivate() != fruit) continue;
                const auto tried = std::count_if(state.attempts.begin(), state.attempts.end(),
                    [&](const auto& attempt) { return attempt.fruit.Get() == fruit; });
                targets.push_back({patch, fruit, *center, static_cast<std::size_t>(tried),
                    static_cast<std::size_t>(patch_attempts)});
            }
        }
        // Adjacent fruit can share the same occlusion. Try separate patches
        // before returning to one from a fresh angle.
        std::ranges::stable_sort(targets, {}, [](const Fruit& target) {
            return std::pair{target.fruit_attempts, target.patch_attempts};
        });
        constexpr std::array offsets{std::array{105., 0.}, std::array{-105., 0.},
                                     std::array{0., 105.}, std::array{0., -105.}};
        for (const auto& target : targets)
        {
            const auto& center = target.center;
            for (std::size_t lane = 0; lane < offsets.size(); ++lane)
            {
                if (std::ranges::any_of(state.attempts, [&](const auto& attempt) {
                    return attempt.fruit.Get() == target.actor && attempt.lane == lane;
                })) continue;
                const auto x = center[0] + offsets[lane][0], y = center[1] + offsets[lane][1];
                const auto ground = floor.ground(guest, host, target.actor, x, y, center[2] + 170., center[2] - 110.);
                if (!ground || !guest->K2_TeleportTo(U::FVector{x, y, *ground + half + 2.}, state.facing)) continue;
                state.attempts[state.used++] = {target.patch, target.actor, lane};
                stock_mushroom_refresh_position(guest);
                return std::format("stock-mushroom-staged\t{}\t{}", RC::to_utf8_string(target.patch->GetPathName()),
                    RC::to_utf8_string(target.actor->GetPathName()));
            }
        }
        return "stock_mushroom_waiting_live_fruit_and_safe_approach";
    }
#endif

    std::string stock_mushroom_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* pawn = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        if (!stock_mushroom_fixture_enabled() || session::world_package(world) != host_prop_map ||
            !stock_actor(pawn, world, host ? 3 : 2) || !bool_field(pawn, STR("Dead"), false) ||
            object_field(pawn, STR("Save")) != object_field(seat.instance.Get(), STR("SaveSlot_Ref")))
            return "stock_mushroom_fixture_scope_unavailable";

        if (host && (request.action == 143 || request.action == 145))
        {
            auto* guest = stock_guest_prop_remote(seat, request.pawn);
            if (!guest) return "stock_mushroom_waiting_bound_guest";
            if (request.action == 143) return stock_mushroom_stage(seat, world, guest);

            auto& state = stock_mushroom_approach;
            if (state.world.Get() != world || state.guest.Get() != guest ||
                !guest->K2_TeleportTo(state.original, state.facing)) return "stock_mushroom_fixture_restore_unverified";
            stock_mushroom_refresh_position(guest);
            state = {};
            return "stock-mushroom-restored";
        }
        if (!host && request.action == 144)
        {
            auto argument = std::string_view{request.pawn};
            if (argument.starts_with("inventory:"))
            {
                argument.remove_prefix(std::string_view{"inventory:"}.size());
                const auto guid = stock_merchant_identity(argument);
                auto* save = object_field(pawn, STR("Save"));
                const MerchantItems items;
                auto* array = items.array(save, STR("PlayerBackpack"));
                if (!guid || !items.valid() || !array) return "stock_mushroom_fixture_inventory_schema";
                U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(save));
                if (rows.Num() > stock_merchant_row_limit) return "stock_mushroom_fixture_inventory_size";
                std::optional<silverfish::loot_escrow::StockRow> row;
                auto* layout = U::CastField<U::FStructProperty>(array->GetInner());
                for (int index = 0; index < rows.Num(); ++index)
                {
                    const auto* entry = rows.GetRawPtr(index);
                    if (items.identity(entry) != *guid) continue;
                    if (row) return "stock_mushroom_fixture_duplicate_guid";
                    row = silverfish::loot_escrow::export_stock_inventory_row(save, layout, entry);
                    if (!row) return "stock_mushroom_fixture_inventory_export";
                }
                return row ? std::format("stock-mushroom-inventory\t{}\t{}\t{}", row->guid, row->class_path, row->text)
                    : "stock_mushroom_waiting_inventory";
            }
            const auto full = argument;
            const auto split = full.find(' ');
            if (split == full.npos) return "stock_mushroom_fixture_invalid_replica";
            const auto source = full.substr(split + 1);
            auto* actor = stock_placed_actor(world, source);
            auto* box = object_field(actor, STR("Box"));
            if (!actor || RC::to_utf8_string(actor->GetFullName()) != full ||
                !exact(box, stock_box_type) || box->GetOuterPrivate() != actor)
                return "stock_mushroom_waiting_exact_replica";
            return stock_placed_press(seat, {actor, box, std::string{source},
                RC::to_utf8_string(actor->GetClassPrivate()->GetPathName())}, stock_mushroom_flag);
        }
#endif
        return "stock_mushroom_fixture_action_unavailable";
    }
}


namespace
{
    constexpr auto lockpick_flag = "SILVERFISH_COOP_NATIVE_STOCK_LOCKPICK_PROOF";
    constexpr auto lockpick_type = STR("/Game/Classes/Equipment/Eqp_LockPick_Hev.Eqp_LockPick_Hev_C");
    constexpr auto lockpick_asset = STR("/Game/Classes/Equipment/Eqp_LockPick_Hev.Eqp_LockPick_Hev");
    constexpr std::string_view lockpick_guid_text{"825C2B1216A1475AACD0D8A241B37176"};
    constexpr MerchantGuid lockpick_guid{0x825c2b12, 0x16a1475a, 0xacd0d8a2, 0x41b37176};
    struct LockpickWitness
    {
        U::FWeakObjectPtr world, pawn, save, locker;
        U::FVector position;
        U::FRotator facing;
        double chance{};
        int slot{-1}, previous{-1};
        std::size_t approach{};
    };
    LockpickWitness lockpick_witness;

    bool stock_lockpick_fixture_enabled()
    {
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        static const bool permitted = zone_fixture_enabled() && enabled(L"SILVERFISH_COOP_NATIVE_STOCK_LOCKPICK_PROOF");
        return permitted;
#else
        return false;
#endif
    }

#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
    bool stock_lockpick_seed(const MerchantItems& items, U::FStructProperty* layout, U::AActor* pawn, U::UObject* save,
        U::UClass* type, U::FScriptArrayHelper& slots, int index)
    {
        auto* item = slots.GetRawPtr(index);
        auto* defaults = type->GetClassDefaultObject().Get();
        auto* pack = items.array(save, STR("PlayerBackpack"));
        if (!pack || !defaults || defaults->GetClassPrivate() != type || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            items.type(item) || items.identity(item) != MerchantGuid{}) return false;
        U::FScriptArrayHelper backpack(pack, pack->ContainerPtrToValuePtr<void>(save));
        if (backpack.Num() > stock_merchant_row_limit) return false;
        for (int cursor = 0; cursor < backpack.Num(); ++cursor)
            if (items.identity(backpack.GetRawPtr(cursor)) == lockpick_guid) return false;
        for (int cursor = 0; cursor < slots.Num(); ++cursor)
            if (items.identity(slots.GetRawPtr(cursor)) == lockpick_guid) return false;
        const auto free_row = [layout](void* row) { layout->DestroyAndFreeValue(row); };
        std::unique_ptr<void, decltype(free_row)> staged{layout->AllocateAndInitializeValue(), free_row};
        if (!staged || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, staged.get()) ||
            items.type(staged.get()) != type || object_field(pawn, STR("Save")) != save ||
            index >= slots.Num() || slots.GetRawPtr(index) != item || items.type(item)) return false;
        std::memcpy(items.guid->ContainerPtrToValuePtr<void>(staged.get()), lockpick_guid.data(), sizeof(lockpick_guid));
        items.rounds->SetPropertyValueInContainer(staged.get(), 2);
        layout->CopyCompleteValue(item, staged.get());
        return layout->Identical(item, staged.get());
    }

    std::string stock_lockpick_primary(const Seat& seat, U::AActor* pawn, U::UObject* locker, const FixtureVector& center)
    {
        auto* tool = object_field(pawn, STR("EquipedItem"));
        if (!exact(tool, lockpick_type) || !bool_field(locker, STR("Locked"), true) ||
            silverfish::native_guest_item::local_equipped_identity(pawn, tool) != lockpick_guid_text)
            return "stock_lockpick_waiting_equipped_tool";
        auto* action = tool->GetFunctionByNameInChain(U::FName{STR("Use_Item_Primary"), U::FNAME_Find});
        auto* held = field<U::FBoolProperty>(action, STR("Held"));
        auto* variance = field<U::FDoubleProperty>(action, STR("VarianceScaler"));
        struct { bool held{}; double variance{}; } args;
        if (!action || action->GetOuterPrivate() != tool->GetClassPrivate() || action->GetNumParms() != 2 ||
            action->GetParmsSize() != sizeof(args) || action->GetReturnProperty() ||
            action->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) || !held || !variance ||
            held->GetOffset_Internal() != 0 || variance->GetOffset_Internal() != 8 ||
            !held->HasAnyPropertyFlags(U::CPF_Parm) || !variance->HasAnyPropertyFlags(U::CPF_Parm) ||
            held->HasAnyPropertyFlags(U::CPF_OutParm) || variance->HasAnyPropertyFlags(U::CPF_OutParm))
            return "stock_lockpick_fixture_primary_schema";

        auto* controller = seat.controller.Get();
        auto* camera = object_field(pawn, STR("Camera"));
        const auto prior_control = stock_melee_control_rotation(controller);
        auto* relative = field<U::FStructProperty>(camera, STR("RelativeRotation"));
        const auto position = zone_fixture_vector(camera, melee_fixture_location);
        if (!position || !prior_control || !relative || relative->GetSize() != sizeof(FixtureVector) ||
            relative->GetStruct().Get() != find<U::UScriptStruct>(melee_fixture_rotator))
            return "stock_lockpick_fixture_camera_schema";
        const auto original = pawn->K2_GetActorRotation();
        auto facing = original;
        melee_fixture::StockCameraPose original_camera;
        std::memcpy(original_camera.rotation.data(), relative->ContainerPtrToValuePtr<void>(camera), sizeof(FixtureVector));

        const double dx = center[0] - (*position)[0], dy = center[1] - (*position)[1];
        constexpr double degrees = 180. / std::numbers::pi;
        if (std::hypot(dx, dy, center[2] - (*position)[2]) > 240.)
            return "stock_lockpick_fixture_focus_miss";
        facing.SetPitch(0.);
        facing.SetYaw(std::atan2(dy, dx) * degrees);
        facing.SetRoll(0.);
        const auto eye = pawn->K2_SetActorRotation(facing, false) ?
            zone_fixture_vector(camera, melee_fixture_location) : std::nullopt;
        bool dispatched{}, targeted{};
        if (eye)
        {
            const double x = center[0] - (*eye)[0], y = center[1] - (*eye)[1], z = center[2] - (*eye)[2];
            const FixtureVector aim{std::atan2(z, std::hypot(x, y)) * degrees, std::atan2(y, x) * degrees, 0.};
            melee_fixture::StockCameraPose previous;
            if (stock_melee_control(controller, aim) &&
                melee_fixture::apply_stock_camera_pose(camera, controller, melee_fixture::StockCameraPose{aim, {}}, previous) &&
                stock_melee_focus(pawn, locker))
            {
                held->SetPropertyValueInContainer(&args, true);
                tool->ProcessEvent(action, &args);
                dispatched = true;
                targeted = live(tool) && object_field(tool, STR("TargetActor")) == locker &&
                    object_field(tool, STR("LockRef")) == locker;
                if (live(tool))
                {
                    held->SetPropertyValueInContainer(&args, false);
                    tool->ProcessEvent(action, &args);
                }
            }
        }
        if (!pawn->K2_SetActorRotation(original, false) || !stock_melee_control(controller, *prior_control) ||
            !melee_fixture::restore_stock_camera_pose(camera, original_camera))
            return "stock_lockpick_fixture_camera_restore_unverified";
        (void)stock_melee_focus(pawn, locker);
        if (!dispatched) return "stock_lockpick_fixture_focus_miss";
        return targeted ? "stock-lockpick-started" : "stock_lockpick_fixture_exact_target_unverified";
    }
#endif

    std::string stock_lockpick_fixture_run(const Seat& seat, const ZoneFixtureRequest& request, Role role)
    {
#if defined(SILVERFISH_PRIVATE_STOCK_CRATE)
        auto* world = U::Cast<U::UWorld>(seat.world.Get());
        auto* local = U::Cast<U::AActor>(seat.pawn.Get());
        const bool host = role == Role::host;
        if (!stock_lockpick_fixture_enabled() || session::world_package(world) != stock_merchant_map ||
            !stock_actor(local, world, host ? 3 : 2) || !bool_field(local, STR("Dead"), false))
            return "stock_lockpick_fixture_scope_unavailable";
        auto* pawn = local;
        auto* save = object_field(local, STR("Save"));
        if (host)
        {
            save = stock_placed_guest_save(seat, request.pawn, pawn);
            if (!save) return "stock_lockpick_waiting_bound_guest";
        }
        else if (save != object_field(seat.instance.Get(), STR("SaveSlot_Ref")))
            return "stock_lockpick_fixture_guest_save_unavailable";

        const auto path = world->GetPathName() + STR(":PersistentLevel.LootLocker_Small_BP_C_0");
        auto* locker = find<U::AActor>(path.c_str());
        auto* box = object_field(locker, STR("Box"));
        auto* locked = field<U::FBoolProperty>(locker, STR("Locked"));
        auto* chance = field<U::FDoubleProperty>(locker, STR("Pick Chance"));
        const auto center = zone_fixture_vector(box, melee_fixture_location);
        auto* type = load_fixture_item_class(lockpick_type, lockpick_asset);
        const MerchantItems items;
        auto* array = items.array(save, STR("PlayerEquipment"));
        auto* layout = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
        auto* selected = field<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (!live(locker) || !locker->HasAnyFlags(U::RF_WasLoaded) ||
            silverfish::shared_loot::authored_crate_world(locker) != world ||
            !silverfish::shared_loot::authored_profile(locker) || !exact(box, stock_box_type) ||
            box->GetOuterPrivate() != locker || !locked || !chance || !center || !type || !items.valid() ||
            !layout || !selected || locker->GetPathName() != path)
            return "stock_lockpick_fixture_locker_schema";
        U::FScriptArrayHelper slots(array, array->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 8 || slots.Num() > 64) return "stock_lockpick_fixture_slot_schema";

        auto& proof = lockpick_witness;
        const bool current = proof.world.Get() == world && proof.pawn.Get() == pawn && proof.save.Get() == save &&
            proof.locker.Get() == locker && proof.slot >= 4 && proof.slot < 8;
        if ((host && request.action == 146) || (!host && request.action == 147))
        {
            if (!bool_field(locker, STR("Looted"), false)) return "stock_lockpick_fixture_locker_already_looted";
            if (!current)
            {
                int index = -1;
                if (host)
                {
                    const auto previous = selected->GetPropertyValueInContainer(save);
                    for (int slot = 4; slot < 8; ++slot)
                        if (slot != previous && !items.type(slots.GetRawPtr(slot))) { index = slot; break; }
                }
                else if (request.pawn.size() == 1 && request.pawn.front() >= '4' && request.pawn.front() <= '7')
                    index = request.pawn.front() - '0';
                const int previous = selected->GetPropertyValueInContainer(save);
                if (index < 4 || index >= 8 || previous < 0 || previous >= 8 || previous == index)
                    return "stock_lockpick_fixture_seed_refused";
                const auto* existing = slots.GetRawPtr(index);
                const bool projected = !host && items.identity(existing) == lockpick_guid &&
                    items.type(existing) == type && items.rounds->GetPropertyValueInContainer(existing) == 2;
                if (!projected && !stock_lockpick_seed(items, layout, pawn, save, type, slots, index))
                    return "stock_lockpick_fixture_seed_refused";
                proof = {world, pawn, save, locker, pawn->K2_GetActorLocation(), pawn->K2_GetActorRotation(),
                         chance->GetPropertyValueInContainer(locker), index, previous};
                locked->SetPropertyValueInContainer(locker, true);
                chance->SetPropertyValueInContainer(locker, 1.0);
            }
            if (host)
            {
                const auto approach = stock_board_approach(seat, request, locker, *center, "stock-lockpick-approach",
                                                            &proof.approach);
                if (!approach.starts_with("stock-lockpick-approach\t")) return approach;
                return std::format("stock-lockpick-staged\t{}\t{}\t{}", proof.slot, lockpick_guid_text,
                                   RC::to_utf8_string(locker->GetFullName()));
            }
            if (selected->GetPropertyValueInContainer(save) != proof.slot && !stock_melee_select(pawn, proof.slot))
                return "stock_lockpick_fixture_select_refused";
            return selected->GetPropertyValueInContainer(save) == proof.slot &&
                silverfish::native_guest_item::local_equipped_identity(pawn, object_field(pawn, STR("EquipedItem"))) ==
                    lockpick_guid_text ? "stock-lockpick-equipped" : "stock_lockpick_waiting_equipped_tool";
        }
        if (!current) return "stock_lockpick_fixture_not_staged";
        const auto* row = slots.GetRawPtr(proof.slot);
        if (items.identity(row) != lockpick_guid || items.type(row) != type)
            return "stock_lockpick_fixture_inventory_identity_changed";
        if (request.action == 148)
        {
            auto* holding = object_field(pawn, STR("EquipedItem"));
            auto* ammo = field<U::FIntProperty>(holding, STR("Ammo"));
            return std::format("stock-lockpick-state\t{}\t{}\t{}\t{}\t{}",
                locked->GetPropertyValueInContainer(locker) ? 1 : 0,
                bool_field(locker, STR("Looted"), true) ? 1 : 0,
                items.rounds->GetPropertyValueInContainer(row),
                selected->GetPropertyValueInContainer(save) == proof.slot && exact(holding, lockpick_type) && ammo ?
                    ammo->GetPropertyValueInContainer(holding) : -1, proof.slot);
        }
        if (!host && request.action == 149) return stock_lockpick_primary(seat, pawn, locker, *center);
        if (!host && request.action == 151 && !locked->GetPropertyValueInContainer(locker))
            return stock_placed_press(seat, {locker, box, RC::to_utf8_string(path),
                RC::to_utf8_string(locker->GetClassPrivate()->GetPathName())}, lockpick_flag);
        if (request.action == 150)
        {
            if (selected->GetPropertyValueInContainer(save) == proof.slot &&
                (!stock_melee_select(pawn, proof.previous) || selected->GetPropertyValueInContainer(save) == proof.slot))
                return "stock_lockpick_fixture_restore_selection_unverified";
            auto* remove = slots.GetRawPtr(proof.slot);
            if (items.identity(remove) != lockpick_guid || items.type(remove) != type)
                return "stock_lockpick_fixture_restore_inventory_changed";
            const auto free_row = [layout](void* value) { layout->DestroyAndFreeValue(value); };
            std::unique_ptr<void, decltype(free_row)> empty{layout->AllocateAndInitializeValue(), free_row};
            if (!empty) return "stock_lockpick_fixture_restore_schema";
            layout->CopyCompleteValue(remove, empty.get());
            chance->SetPropertyValueInContainer(locker, proof.chance);
            if (host)
            {
                if (!pawn->K2_TeleportTo(proof.position, proof.facing))
                    return "stock_lockpick_fixture_restore_position_unverified";
                silverfish::weather_reflection::invoke_empty(pawn, STR("/Script/Engine.Actor:ForceNetUpdate"));
            }
            proof = {};
            return "stock-lockpick-restored";
        }
#endif
        return "stock_lockpick_fixture_action_unavailable";
    }
}
