#include "resident_avatar_appearance.hpp"

#include "guest_join.hpp"
#include "host_resume.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"

#include <Helpers/String.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <chrono>
#include <limits>
#include <utility>

namespace
{
    namespace avatar = silverfish::resident_avatar_appearance;
    namespace census = silverfish::session_observation;
    namespace host_role = silverfish::native_host_resume;
    namespace guest_role = silverfish::native_guest_join;
    namespace reflect = silverfish::weather_reflection;
    namespace U = RC::Unreal;

    constexpr auto equipment_type = STR("/Game/Classes/Equipment/Equipment_Master_BP.Equipment_Master_BP_C");
    constexpr auto firearm_type = STR("/Game/Classes/Weapons/Weapon_Master_BP.Weapon_Master_BP_C");
    constexpr auto armor_type = STR("/Game/Classes/Armor_Items/Item_ArmorMaster_BP.Item_ArmorMaster_BP_C");
    constexpr auto helmet_type = STR("/Game/Classes/Armor_Items/Item_HelmetMaster_BP.Item_HelmetMaster_BP_C");
    constexpr auto camera_type = STR("/Game/Classes/Equipment/Eqp_Camera.Eqp_Camera_C");
    constexpr auto binocular_type = STR("/Game/Classes/Equipment/Eqp_Binoculars.Eqp_Binoculars_C");
    constexpr auto item_class = STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81");

    using reflect::field;
    using reflect::find;
    using reflect::live;

    template <typename T>
    T* checked_field(U::UStruct* owner, const U::TCHAR* name, int bytes)
    {
        auto* property = field<T>(owner, name);
        return property && property->GetSize() == bytes && property->GetOffset_Internal() >= 0 &&
            property->GetOffset_Internal() <= owner->GetPropertiesSize() - bytes ? property : nullptr;
    }

    U::UObject* read(U::FObjectProperty* property, const void* instance)
    {
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(instance));
    }

    U::UClass* cached_type(U::FWeakObjectPtr& slot, const U::TCHAR* path)
    {
        if (auto* type = static_cast<U::UClass*>(slot.Get())) return type;
        auto* type = find<U::UClass>(path);
        slot = type;
        return type;
    }

    struct Schema
    {
        U::FWeakObjectPtr pawn, controller, save, player_state, instance, character, inventory_row, linear_color;
        U::FObjectProperty *pawn_controller{}, *pawn_save{}, *pawn_state{}, *controller_pawn{}, *controller_state{},
            *state_pawn{}, *world_instance{}, *current_save{}, *held{};
        U::FByteProperty* pawn_role{};
        U::FIntProperty *player_id{}, *eye{};
        U::FStructProperty* look{};
        U::FClassProperty* worn_class{};
        std::array<U::FStructProperty*, 2> worn{};
        std::array<U::FObjectProperty*, static_cast<std::size_t>(avatar::Part::count)> parts{};
        std::array<U::FStructProperty*, static_cast<std::size_t>(avatar::Tint::count)> tints{};
        std::array<U::FFloatProperty*, avatar::Color{}.size()> channels{};
        bool ready{};

        bool bound(const census::Pawn& seat, U::UObject* private_save) const
        {
            return ready && pawn.Get() == seat.actor->GetClassPrivate() && controller.Get() == seat.controller->GetClassPrivate() &&
                save.Get() == private_save->GetClassPrivate() && player_state.Get() && instance.Get() &&
                character.Get() && inventory_row.Get() && linear_color.Get();
        }

        bool bind(const census::Pawn& seat, U::UWorld* world, U::UObject* private_save)
        {
            auto* player = find<U::UClass>(STR("/Game/Classes/Player/Player_FP.Player_FP_C"));
            auto* control = find<U::UClass>(STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C"));
            auto* record = find<U::UClass>(STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C"));
            auto* state = find<U::UClass>(STR("/Script/Engine.PlayerState"));
            auto* game = find<U::UClass>(STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C"));
            auto* appearance = find<U::UScriptStruct>(
                STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct"));
            auto* item = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct"));
            auto* color = find<U::UScriptStruct>(STR("/Script/CoreUObject.LinearColor"));
            if (!player || player != seat.actor->GetClassPrivate() || !control || control != seat.controller->GetClassPrivate() ||
                !record || record != private_save->GetClassPrivate() || !state || !game || !appearance || !item || !color)
                return false;

            constexpr int pointer = sizeof(void*);
            pawn_controller = checked_field<U::FObjectProperty>(player, STR("Controller"), pointer);
            pawn_save = checked_field<U::FObjectProperty>(player, STR("Save"), pointer);
            pawn_state = checked_field<U::FObjectProperty>(player, STR("PlayerState"), pointer);
            controller_pawn = checked_field<U::FObjectProperty>(control, STR("Pawn"), pointer);
            controller_state = checked_field<U::FObjectProperty>(control, STR("PlayerState"), pointer);
            state_pawn = checked_field<U::FObjectProperty>(state, STR("PawnPrivate"), pointer);
            world_instance = checked_field<U::FObjectProperty>(world->GetClassPrivate(), STR("OwningGameInstance"), pointer);
            current_save = checked_field<U::FObjectProperty>(game, STR("SaveSlot_Ref"), pointer);
            held = checked_field<U::FObjectProperty>(player, STR("EquipedItem"), pointer);
            pawn_role = checked_field<U::FByteProperty>(player, STR("Role"), 1);
            player_id = checked_field<U::FIntProperty>(state, STR("PlayerId"), sizeof(std::int32_t));
            if (!pawn_controller || !pawn_save || !pawn_state || !controller_pawn || !controller_state || !state_pawn ||
                !world_instance || !current_save || !held || !pawn_role || !player_id) return false;

            look = checked_field<U::FStructProperty>(record, STR("Character"), appearance->GetStructureSize());
            if (!look || look->GetStruct().Get() != appearance) return false;
            constexpr std::array part_names{
                STR("Mesh_Head_60_630BB776410363C64BE2C89A3F72B1C5"),
                STR("Mesh_Plumage_80_4B6C3DD94D27DEC901D6829472D5F546"),
                STR("Mesh_SK_Nude_63_AD8A03C54B40D56768EBA7AAA1E67E6D"),
                STR("Mesh_Tail_SM_74_4FD875FB4D8D71A94E98888810B6EA64"),
                STR("Mesh_Tail_SK_77_F2B7A1A441682020D88D3AA95D84A47E"),
                STR("ScalePattern_89_1A2997C4406AB83801A3CAA377A49D3A"),
            };
            for (std::size_t index = 0; index < parts.size(); ++index)
                if (!(parts[index] = checked_field<U::FObjectProperty>(appearance, part_names[index], pointer))) return false;
            constexpr std::array tint_names{
                STR("Color_Skin_53_0B756DAC41D1CF33A2BB2480770F4445"),
                STR("Color_Plumage_57_ACF2841E464A4898A5B12393FB251ADD"),
                STR("Color_Eyes_55_02AD749F4DFCA95AC2AF72B4F045099B"),
            };
            for (std::size_t index = 0; index < tints.size(); ++index)
            {
                tints[index] = checked_field<U::FStructProperty>(appearance, tint_names[index], sizeof(avatar::Color));
                if (!tints[index] || tints[index]->GetStruct().Get() != color) return false;
            }
            constexpr std::array channel_names{STR("R"), STR("G"), STR("B"), STR("A")};
            for (std::size_t index = 0; index < channels.size(); ++index)
            {
                channels[index] = checked_field<U::FFloatProperty>(color, channel_names[index], sizeof(float));
                if (!channels[index] || channels[index]->GetOffset_Internal() != index * sizeof(float)) return false;
            }
            eye = checked_field<U::FIntProperty>(appearance, STR("EyeType_83_470E782541AF25166B548AA28A834625"),
                sizeof(std::int32_t));
            worn_class = checked_field<U::FClassProperty>(item, item_class, pointer);
            worn = {checked_field<U::FStructProperty>(record, STR("PlayerArmor"), item->GetStructureSize()),
                checked_field<U::FStructProperty>(record, STR("PlayerHelmet"), item->GetStructureSize())};
            if (!eye || !worn_class || !worn[0] || !worn[1] ||
                worn[0]->GetStruct().Get() != item || worn[1]->GetStruct().Get() != item) return false;

            pawn = player;
            controller = control;
            save = record;
            player_state = state;
            instance = game;
            character = appearance;
            inventory_row = item;
            linear_color = color;
            ready = true;
            return true;
        }
    } schema;
    std::chrono::steady_clock::time_point next_schema_attempt{};

    struct CachedObject
    {
        U::FWeakObjectPtr value;
        bool present{};
    };

    struct Lane
    {
        U::FWeakObjectPtr world, pawn, controller, save, driver;
        avatar::Descriptor descriptor;
        std::array<CachedObject, static_cast<std::size_t>(avatar::Part::count)> parts;
        std::array<CachedObject, 2> worn;
        CachedObject held_class;
        U::FWeakObjectPtr held_actor, held_actor_class;
        U::FObjectProperty *held_user{}, *held_owner{};
        U::FBoolProperty* held_destroying{};
        U::FByteProperty* item_type{};
    };
    std::array<Lane, 2> lanes;
    std::array<std::uint64_t, 2> revisions{};

    Lane& lane(census::Seat seat) { return lanes[seat == census::Seat::host ? 0 : 1]; }
    std::uint64_t& revision(census::Seat seat) { return revisions[seat == census::Seat::host ? 0 : 1]; }

    bool token(std::string_view id)
    {
        return id.size() == 32 && id.find_first_not_of('0') != id.npos && std::ranges::all_of(id, [](char ch) {
            return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
        });
    }

    bool name_char(char ch)
    {
        return ch == '_' || ch == '-' || (ch >= '0' && ch <= '9') ||
            (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
    }

    std::string path(U::UObject* object, bool type)
    {
        auto name = RC::to_utf8_string(object->GetPathName());
        if (name.size() < 5 || name.size() > 256 || name.front() != '/' || name.contains("//")) return {};
        const auto slash = name.rfind('/');
        const auto dot = name.find('.');
        if (slash == 0 || dot == name.npos || dot <= slash + 1) return {};
        const auto package = std::string_view{name}.substr(0, dot);
        const auto leaf = package.substr(slash + 1);
        auto asset = std::string_view{name}.substr(dot + 1);
        if (type)
        {
            if (!asset.ends_with("_C")) return {};
            asset.remove_suffix(2);
        }
        if (asset != leaf || !std::ranges::all_of(package, [](char ch) { return ch == '/' || name_char(ch); })) return {};
        return name;
    }

    // Raw references are read from the exact stock row. Resolve their layout
    // and paths only if their object identity changes.
    bool current(CachedObject& sample, U::UObject* object)
    {
        if (sample.present == (object != nullptr) && sample.value.Get() == object) return true;
        sample = {object, object != nullptr};
        return false;
    }

    bool update_part(CachedObject& sample, std::string& destination, U::UObject* object, std::size_t index)
    {
        if (!live(object)) object = nullptr;
        if (current(sample, object)) return false;
        static U::FWeakObjectPtr mesh, skeletal, texture;
        auto* expected = index == static_cast<std::size_t>(avatar::Part::scale_pattern)
            ? cached_type(texture, STR("/Script/Engine.Texture2D"))
            : index == static_cast<std::size_t>(avatar::Part::nude_body) ||
                index == static_cast<std::size_t>(avatar::Part::skeletal_tail)
                ? cached_type(skeletal, STR("/Script/Engine.SkeletalMesh"))
                : cached_type(mesh, STR("/Script/Engine.StaticMesh"));
        auto resolved = object && expected && object->IsA(expected) ? path(object, false) : std::string{};
        if (resolved == destination) return false;
        destination = std::move(resolved);
        return true;
    }

    template <typename Value>
    bool update(Value& previous, Value value)
    {
        if (previous == value) return false;
        previous = std::move(value);
        return true;
    }

    std::optional<avatar::Color> tint(const void* look, std::size_t index)
    {
        const auto* raw = schema.tints[index]->ContainerPtrToValuePtr<void>(look);
        avatar::Color rgba{};
        for (std::size_t i = 0; i < rgba.size(); ++i) rgba[i] = schema.channels[i]->GetPropertyValueInContainer(raw);
        return std::ranges::all_of(rgba, [](float value) { return value >= 0 && value <= 8; }) &&
            std::ranges::any_of(rgba, [](float value) { return value > 0; }) ? std::optional{rgba} : std::nullopt;
    }

    bool update_worn(Lane& cache, const void* save, std::size_t index, std::string& destination)
    {
        auto* object = read(schema.worn_class, schema.worn[index]->ContainerPtrToValuePtr<void>(save));
        if (!live(object)) object = nullptr;
        if (current(cache.worn[index], object)) return false;
        static std::array<U::FWeakObjectPtr, 2> bases;
        auto* base = cached_type(bases[index], index == 0 ? armor_type : helmet_type);
        auto* type = U::Cast<U::UClass>(object);
        return update(destination, type && base && type != base && type->IsChildOf(base) ? path(type, true) : std::string{});
    }

    bool update_held(Lane& cache, U::AActor* pawn, U::UWorld* world)
    {
        auto* actor = read(schema.held, pawn);
        auto* type = live(actor) ? actor->GetClassPrivate() : nullptr;
        if (cache.held_actor_class.Get() != type)
        {
            cache.held_actor_class = type;
            constexpr int bytes = sizeof(void*);
            cache.held_user = checked_field<U::FObjectProperty>(type, STR("User"), bytes);
            cache.held_owner = checked_field<U::FObjectProperty>(type, STR("Owner"), bytes);
            cache.held_destroying = checked_field<U::FBoolProperty>(type, STR("bActorIsBeingDestroyed"), 1);
            cache.item_type = checked_field<U::FByteProperty>(type, STR("ItemType"), 1);
        }
        static U::FWeakObjectPtr equipment, firearm, camera, binoculars;
        if (type)
        {
            auto* base = cached_type(equipment, equipment_type);
            if (!base || !type->IsChildOf(base) || !cache.held_destroying || cache.held_destroying->GetPropertyValueInContainer(actor) ||
                static_cast<U::AActor*>(actor)->GetWorld() != world ||
                ((!cache.held_user || read(cache.held_user, actor) != pawn) &&
                    (!cache.held_owner || read(cache.held_owner, actor) != pawn)))
                type = nullptr;
        }
        auto& look = cache.descriptor.look;
        const auto lighter_mode = [&] {
            return type && look.held_class == silverfish::resident_lighter::item
                ? silverfish::resident_lighter::capture(world, pawn, actor) : silverfish::resident_lighter::Mode::none;
        };
        bool changed = false;
        if (current(cache.held_class, type))
        {
            if (!type || cache.held_actor.Get() == actor) return update(look.lighter, lighter_mode());
        }
        else
        {
            changed = update(look.held_class, type ? path(type, true) : std::string{});
        }
        cache.held_actor = type ? actor : nullptr;
        auto kind = avatar::Held::none;
        if (type && !look.held_class.empty())
        {
            auto* gun = cached_type(firearm, firearm_type);
            auto* finder = cached_type(camera, camera_type);
            auto* lenses = cached_type(binoculars, binocular_type);
            if (gun && type->IsChildOf(gun))
                kind = cache.item_type && cache.item_type->GetPropertyValueInContainer(actor) == 3
                    ? avatar::Held::handgun : avatar::Held::long_gun;
            else if ((finder && type->IsChildOf(finder)) || (lenses && type->IsChildOf(lenses)))
                kind = avatar::Held::optic;
            else kind = avatar::Held::utility;
        }
        changed |= update(look.held_kind, kind);
        changed |= update(look.lighter, lighter_mode());
        return changed;
    }

    const avatar::Descriptor* capture(census::Seat seat, const census::Snapshot& snapshot, std::string_view session,
        std::string_view visit, std::string_view scope, U::UObject* expected_save)
    {
        const bool host = seat == census::Seat::host;
        if (!live(snapshot.world) || !live(snapshot.driver) || snapshot.pawns.empty() ||
            (host ? snapshot.server_connection != nullptr : !live(snapshot.server_connection)) ||
            !token(session) || !token(visit) || !token(scope) || snapshot.map.empty()) return nullptr;
        const auto& local = snapshot.pawns.front();
        if (local.guest_slot != 0 || local.controller != snapshot.controller || (host && local.save != expected_save) ||
            local.name.empty() || !live(local.actor) || !live(local.controller) || !live(expected_save) ||
            local.actor->GetWorld() != snapshot.world || !live(snapshot.controller)) return nullptr;
        // A guest census deliberately omits replica save pointers. The admitted
        // private save is supplied by OrdinaryVisit and checked on the pawn below.
        if (!schema.bound(local, expected_save))
        {
            const auto now = std::chrono::steady_clock::now();
            if (now < next_schema_attempt) return nullptr;
            schema = {};
            if (!schema.bind(local, snapshot.world, expected_save))
            {
                next_schema_attempt = now + std::chrono::seconds{1};
                return nullptr;
            }
            next_schema_attempt = {};
        }
        auto* instance = read(schema.world_instance, snapshot.world);
        if (!live(instance) || instance->GetClassPrivate() != schema.instance.Get() ||
            read(schema.current_save, instance) != expected_save || read(schema.pawn_save, local.actor) != expected_save ||
            read(schema.pawn_controller, local.actor) != local.controller ||
            read(schema.controller_pawn, local.controller) != local.actor ||
            schema.pawn_role->GetPropertyValueInContainer(local.actor) != (host ? 3 : 2)) return nullptr;

        auto* state = read(schema.pawn_state, local.actor);
        if (!live(state) || !state->IsA(static_cast<U::UClass*>(schema.player_state.Get())) ||
            read(schema.controller_state, local.controller) != state ||
            static_cast<U::AActor*>(state)->GetWorld() != snapshot.world) return nullptr;
        auto* state_pawn = read(schema.state_pawn, state);
        if (state_pawn && state_pawn != local.actor) return nullptr;
        const auto player_id = schema.player_id->GetPropertyValueInContainer(state);
        if (player_id < 0) return nullptr;

        auto& cache = lane(seat);
        auto& descriptor = cache.descriptor;
        bool changed = cache.world.Get() != snapshot.world || cache.driver.Get() != snapshot.driver ||
            cache.pawn.Get() != local.actor || cache.controller.Get() != local.controller || cache.save.Get() != expected_save ||
            descriptor.session != session || descriptor.visit != visit || descriptor.save_scope != scope ||
            descriptor.map != snapshot.map || descriptor.pawn != local.name || descriptor.player_id != player_id;
        if (changed)
        {
            cache = {};
            cache.world = snapshot.world;
            cache.driver = snapshot.driver;
            cache.pawn = local.actor;
            cache.controller = local.controller;
            cache.save = expected_save;
            descriptor = {std::string{session}, std::string{visit}, std::string{scope}, snapshot.map, local.name, player_id};
        }
        const auto* source = schema.look->ContainerPtrToValuePtr<void>(expected_save);
        auto& look = descriptor.look;
        for (std::size_t i = 0; i < schema.parts.size(); ++i)
            changed |= update_part(cache.parts[i], look.parts[i], read(schema.parts[i], source), i);
        for (std::size_t i = 0; i < look.tints.size(); ++i) changed |= update(look.tints[i], tint(source, i));
        const auto eye = schema.eye->GetPropertyValueInContainer(source);
        changed |= update(look.eye_style, eye >= 0 && eye <= 20 ? std::optional{eye} : std::nullopt);
        look.tail = !look.parts[static_cast<std::size_t>(avatar::Part::static_tail)].empty() ? avatar::Tail::static_mesh :
            !look.parts[static_cast<std::size_t>(avatar::Part::skeletal_tail)].empty() ? avatar::Tail::skeletal_mesh :
            avatar::Tail::none;
        changed |= update_worn(cache, expected_save, 0, look.armor);
        changed |= update_worn(cache, expected_save, 1, look.helmet);
        changed |= update_held(cache, local.actor, snapshot.world);
        changed |= update(look.flashlight, silverfish::resident_flashlight::capture(
            snapshot.world, local.actor, expected_save, cache.held_actor.Get(),
            look.helmet.empty() ? nullptr : U::Cast<U::UClass>(cache.worn[1].value.Get())));
        auto& sequence = revision(seat);
        if (changed && sequence != std::numeric_limits<std::uint64_t>::max()) descriptor.revision = ++sequence;
        return &descriptor;
    }
}

const avatar::Descriptor* avatar::capture_host(const host_role::OrdinaryObservation& host, std::string_view visit)
{
    if (!U::IsInGameThreadRaw() || host.phase != census::Phase::hosting || !host_role::ordinary_active() ||
        !host.connection || host.connection->pawns.empty() || host.connection->map != host.map) return nullptr;
    constexpr std::string_view slot_prefix = "SFCoop_";
    const auto generation = host.generation.starts_with(slot_prefix) ?
        host.generation.substr(slot_prefix.size()) : host.generation;
    return capture(census::Seat::host, *host.connection, generation, visit, host.scope,
        host.connection->pawns.front().save);
}

const avatar::Descriptor* avatar::capture_guest(const census::Snapshot& guest, const guest_role::OrdinaryVisit& visit)
{
    if (!U::IsInGameThreadRaw() || !guest_role::ordinary_active() || visit.map != guest.map) return nullptr;
    const auto& scope = lane(census::Seat::guest);
    if ((scope.world.Get() != guest.world || scope.save.Get() != visit.save ||
         scope.descriptor.session != visit.session || scope.descriptor.visit != visit.visit ||
         scope.descriptor.save_scope != visit.scope || scope.descriptor.map != visit.map) &&
        !guest_role::ordinary_visit_matches(guest.world, visit.session, visit.visit, visit.map, visit.scope))
        return nullptr;
    return capture(census::Seat::guest, guest, visit.session, visit.visit, visit.scope, visit.save);
}

void avatar::clear(census::Seat seat)
{
    if (U::IsInGameThreadRaw()) lane(seat) = {};
}
