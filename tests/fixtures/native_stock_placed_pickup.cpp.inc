// Private paired proof of ordinary stock loose pickup through Interact and Nearby.
#include "authored_pickup.hpp"
#include "interaction_input.hpp"
#include <tuple>
#include <Unreal/UObjectHashTables.hpp>

namespace
{
    namespace placed_pickup = silverfish::native_authored_pickup;
    constexpr auto stock_placed_flag = "SILVERFISH_COOP_NATIVE_STOCK_PLACED_PICKUP_PROOF";
    constexpr auto stock_placed_base = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");

    struct StockPlacedWitness
    {
        U::FWeakObjectPtr world, guest, nearby_screen;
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
            // The Computer Board's stock locker and floor geometry obstructed direct Interact
            // from the fixture's four lanes. Use the two natural placements in the opposite order.
            constexpr std::array<std::string_view, 2> preferred{
                ".Item_Book_FreshEpoc01_C_1", ".Item_CompBoard_C_2"};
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
            const auto point = zone_fixture_vector(source.box, STR("/Script/Engine.SceneComponent:K2_GetComponentLocation"));
            if (!point) continue;
            auto* actor = static_cast<U::AActor*>(source.actor);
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
        U::AActor* actor, const MerchantItems& items)
    {
        auto* item_array = items.array(screen, STR("FloorItems"));
        ObjectArray actors(screen, STR("FloorActors"));
        if (!item_array || actors.size() < 0 || actors.size() > stock_merchant_row_limit) return {};
        U::FScriptArrayHelper rows(item_array, item_array->ContainerPtrToValuePtr<void>(screen));
        if (rows.Num() != actors.size()) return {};
        for (int index = 0; index < rows.Num(); ++index)
        {
            if (actors.at(index) != actor) continue;
            const auto* row = rows.GetRawPtr(index);
            if (items.type(row) != actor->GetClassPrivate()) return {};
            const auto guid = items.identity(row);
            const auto qualified = placed_pickup::resident_nearby_source(world, screen, pawn, guid);
            if (qualified && qualified->actor == actor) return guid;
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

        ObjectArray stack(controller, STR("MenuStack"));
        constexpr auto opened = "stock_inventory_tab_invoked";
        if (stack.size() == 0)
        {
            witness.opening_inventory = false;
            witness.nearby_screen = U::FWeakObjectPtr{};
            if (close) return std::format("stock-placed-nearby-closed\t{}\t{}", source, class_path);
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
                ? std::format("stock-placed-nearby-closed\t{}\t{}", source, class_path)
                : "stock_placed_waiting_inventory_close";
        }

        const MerchantItems items;
        if (!items.valid()) return "stock_placed_fixture_item_schema";
        const auto guid = stock_placed_floor_row(world, screen, pawn, actor, items);
        auto* manager = object_field(screen, STR("ItemManager"));
        if (!exact(manager, stock_merchant_manager) || object_field(manager, STR("ParentScreen")) != screen)
            return "stock_placed_waiting_nearby_manager";
        auto* card = guid ? stock_placed_floor_card(screen, manager, items, *guid) : nullptr;
        if (!card) return "stock_placed_waiting_nearby_card";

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

    std::string stock_placed_press(const Seat& seat, const placed_pickup::ResidentSource& source)
    {
        auto* pawn = static_cast<U::AActor*>(seat.pawn.Get());
        auto* controller = seat.controller.Get();
        auto* camera = object_field(pawn, STR("Camera"));
        constexpr auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        const auto center = zone_fixture_vector(source.box, location);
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
        const U::FWeakObjectPtr pawn_ref{pawn}, controller_ref{controller}, camera_ref{camera};
        const auto restore = [&] {
            if (pawn_ref.Get() != pawn || controller_ref.Get() != controller || camera_ref.Get() != camera ||
                object_field(pawn, STR("Controller")) != controller || object_field(pawn, STR("Camera")) != camera)
                return false;
            const bool facing = pawn->K2_SetActorRotation(original_facing, false);
            const bool controlled = stock_melee_control(controller, *control);
            const bool viewed = melee_fixture::restore_stock_camera_pose(camera, original_camera);
            if (facing && controlled && viewed) (void)stock_melee_focus(pawn, source.actor);
            return facing && controlled && viewed;
        };

        std::vector<FixtureVector> points{*center};
        const auto extent = zone_fixture_vector(source.box, STR("/Script/Engine.BoxComponent:GetScaledBoxExtent"));
        if (extent)
        {
            constexpr std::array axes{STR("/Script/Engine.SceneComponent:GetForwardVector"),
                STR("/Script/Engine.SceneComponent:GetRightVector"), STR("/Script/Engine.SceneComponent:GetUpVector")};
            for (std::size_t axis = 0; axis < axes.size(); ++axis)
            {
                const auto direction = zone_fixture_vector(source.box, axes[axis]);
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
        double reach{};
        for (const auto& point : points)
        {
            const auto eye = zone_fixture_vector(camera, location);
            if (!eye) return "stock_placed_fixture_camera_location";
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
                result = silverfish::stock_door_fixture::press(pawn, source.box, point, stock_placed_flag);
                auto* actor = pawn_ref.Get() == pawn ? object_field(pawn, STR("ActorBeingLookedAt")) : nullptr;
                hit = live(actor) ? RC::to_utf8_string(actor->GetFName().ToString()).substr(0, 40) : "none";
            }
            if (!restore()) return "stock_placed_fixture_aim_restore_unverified";
            if (!aligned) return "stock_placed_fixture_aim_control_unavailable";
            if (result == "stock_interact_pressed")
                return std::format("stock-placed-fired\t{}\t{}", source.source, source.class_path);
            if (result != "door_fixture_guest_not_at_knob" && result != "door_fixture_stock_focus_missed_exact_knob")
            {
                if (result == "door_fixture_guest_input_not_ready" || result == "door_fixture_stock_input_not_ready")
                    return std::format("stock_placed_waiting_interact\t{}", result);
                return std::format("stock_placed_fixture_interact_unverified\t{}", result);
            }
        }
        return std::format("stock_placed_waiting_interact\t{}\treach={:.0f}\tpoints={}\thit={}",
            result, reach, points.size(), hit);
    }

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
        const auto divider = argument.find('|');
        const auto first = argument.substr(0, divider);
        const auto second = divider == argument.npos ? std::string_view{} : argument.substr(divider + 1);
        if (second.find('|') != second.npos) return "stock_placed_fixture_argument";
        if (request.action == 110)
        {
            if (!host || second.empty() || (first != "f" && first != "nearby")) return "stock_placed_fixture_stage_argument";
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
