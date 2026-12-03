#include "dream_travel.hpp"

#include "host_resume.hpp"
#include "resident_avatar_equipment.hpp"
#include "save_scope.hpp"
#include "session_observation.hpp"
#include "stock_rest.hpp"
#include "weather_reflection.hpp"
#include "zone_exit.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <iterator>
#include <limits>

#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/FStrProperty.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/NameTypes.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace dream = silverfish::native_dream_travel;
    namespace reflect = silverfish::weather_reflection;
    namespace session = silverfish::session_observation;
    using reflect::field;
    using reflect::find;
    using reflect::live;
    using reflect::object_field;

    constexpr auto instance_class = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_class = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto code_class = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.FL_CodeLib01_C");
    constexpr auto code_default = STR("/Game/Classes/Libraries/Fuctions_Lib/FL_CodeLib01.Default__FL_CodeLib01_C");
    constexpr std::array<std::string_view, 6> dream_maps{
        "/Game/Classes/Maps/Maps_Dungeons/Exchange_01_P",
        "/Game/Classes/Maps/Dreams/TheRook_P",
        "/Game/Classes/Maps/Dreams/Pyroclast_P",
        "/Game/Classes/Maps/Dreams/Slate_P",
        "/Game/Classes/Maps/Dreams/BlackOcean_P",
        "/Game/Classes/Maps/Dreams/Nothing_P",
    };
    struct Tarot { const U::TCHAR* name; std::string_view token; std::size_t destination; };
    constexpr std::array tarot{
        Tarot{STR("Tarot_Obelisk"), "Tarot_Obelisk", 2},
        Tarot{STR("Tarot_Night"), "Tarot_Night", 3},
        Tarot{STR("Tarot_BlackStag"), "Tarot_BlackStag", 4},
        Tarot{STR("Tarot_Rook"), "Tarot_Rook", 1},
    };
    struct Use { int duration, reputation; std::string_view item_class; };

    std::optional<Use> item(std::string_view kind)
    {
        if (kind == "stardust")
            return Use{90, 10, "/Game/Classes/Items/Artifacts/Art_DreamDust.Art_DreamDust_C"};
        if (kind == "fruiting-stardust")
            return Use{180, 20, "/Game/Classes/Items/Artifacts/Art_FruitingDreamDust.Art_FruitingDreamDust_C"};
        return {};
    }

    struct Seat
    {
        U::UWorld* world;
        U::UObject *driver, *controller, *instance, *save;
        U::AActor* pawn;
        std::string_view campaign;
    };

    bool current(const Seat& seat)
    {
        return U::IsInGameThreadRaw() && U::UnrealInitializer::ShouldUseHashTables() &&
            silverfish::native_host_resume::ordinary_active() &&
            silverfish::native_save_scope::selected_id() == seat.campaign &&
            live(seat.world) && live(seat.driver) && live(seat.controller) && live(seat.instance) && live(seat.save) &&
            reflect::live_actor(seat.pawn, seat.world) && object_field(seat.world, STR("NetDriver")) == seat.driver &&
            object_field(seat.driver, STR("World")) == seat.world && !object_field(seat.driver, STR("ServerConnection")) &&
            object_field(seat.world, STR("OwningGameInstance")) == seat.instance &&
            object_field(seat.instance, STR("SaveSlot_Ref")) == seat.save &&
            object_field(seat.pawn, STR("Save")) == seat.save && object_field(seat.pawn, STR("Controller")) == seat.controller &&
            object_field(seat.controller, STR("Pawn")) == seat.pawn;
    }

    std::optional<Seat> qualified(const silverfish::native_host_resume::OrdinaryObservation& host)
    {
        if (!U::IsInGameThreadRaw() || host.phase != session::Phase::hosting || host.scope.empty() ||
            !host.roster || !host.connection || host.connection->pawns.empty()) return {};
        const auto& roster = *host.roster;
        const auto& connection = *host.connection;
        const auto& pawn = connection.pawns.front();
        auto* instance = object_field(roster.world, STR("OwningGameInstance"));
        if (connection.server_connection || roster.world != connection.world || roster.driver != connection.driver ||
            roster.controller != connection.controller || roster.pawn != pawn.actor || roster.map != host.map ||
            !live(instance) || instance->GetClassPrivate() != find<U::UClass>(instance_class) ||
            !live(pawn.save) || pawn.save->GetClassPrivate() != find<U::UClass>(save_class)) return {};
        const Seat seat{roster.world, roster.driver, roster.controller, instance, pawn.save, roster.pawn, host.scope};
        return current(seat) ? std::optional{seat} : std::nullopt;
    }

    U::UFunction* script(U::UClass* owner, const U::TCHAR* name, int parameters, int bytes)
    {
        auto* function = owner ? owner->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find}) : nullptr;
        return function && function->GetOuterPrivate() == owner && function->GetNumParms() == parameters &&
            function->GetParmsSize() == bytes && !function->GetReturnProperty() &&
            !function->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ? function : nullptr;
    }

    template<typename T>
    T* parameter(U::UFunction* function, const U::TCHAR* name, int offset, bool output = false)
    {
        auto* property = field<T>(function, name);
        return property && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            !property->HasAnyPropertyFlags(U::CPF_ReturnParm) &&
            property->HasAnyPropertyFlags(U::CPF_OutParm) == output && property->GetOffset_Internal() == offset &&
            offset + property->GetSize() <= function->GetParmsSize() ? property : nullptr;
    }

    struct ReadFlag
    {
        U::UFunction* check;
        U::FNameProperty* key = parameter<U::FNameProperty>(check, STR("Key"), 0);
        U::FBoolProperty* found = parameter<U::FBoolProperty>(check, STR("Found"), 8, true);
        U::FIntProperty* value = parameter<U::FIntProperty>(check, STR("Value"), 12, true);

        explicit operator bool() const { return key && found && value; }
        std::optional<int> read(U::UObject* instance, const U::TCHAR* name) const
        {
            alignas(8) std::array<std::byte, 16> args{};
            key->SetPropertyValueInContainer(args.data(), U::FName{name, U::FNAME_Add});
            instance->ProcessEvent(check, args.data());
            if (!found->GetPropertyValueInContainer(args.data())) return {};
            return value->GetPropertyValueInContainer(args.data());
        }
    };

    std::optional<dream::Route> route(const Seat& seat, const ReadFlag& flags, std::string_view source,
        const silverfish::native_stock_rest::SavedRestRoute& rest)
    {
        for (const auto& choice : tarot)
        {
            const auto value = flags.read(seat.instance, choice.name);
            if (!current(seat)) return {};
            if (value && *value >= 1)
            {
                if (dream_maps[choice.destination] == source) return {};
                return dream::Route{std::string{dream_maps[choice.destination]}, std::string{choice.token},
                    rest.destination, rest.bed};
            }
        }
        auto current_map = std::ranges::find(dream_maps, source);
        const auto next = current_map == dream_maps.end() ? dream_maps.begin() : std::next(current_map);
        if (next == dream_maps.end()) return {};
        return dream::Route{std::string{*next}, {}, rest.destination, rest.bed};
    }

    struct EffectCalls
    {
        U::UClass* type;
        U::UFunction* find_reputation = script(type, STR("Find_PlayerReputation"), 4, 8);
        U::UFunction* add_reputation = script(type, STR("AddPlayerRep"), 2, 8);
        U::UFunction* set_flag = script(type, STR("Add_PointTo_SaveFlag"), 4, 14);
        U::FByteProperty* query_faction = parameter<U::FByteProperty>(find_reputation, STR("Faction"), 0);
        U::FIntProperty* points = parameter<U::FIntProperty>(find_reputation, STR("Points"), 4, true);
        U::FByteProperty* award_faction = parameter<U::FByteProperty>(add_reputation, STR("Faction"), 0);
        U::FIntProperty* award = parameter<U::FIntProperty>(add_reputation, STR("RepDifference"), 4);
        U::FNameProperty* flag = parameter<U::FNameProperty>(set_flag, STR("KeyID"), 0);
        U::FIntProperty* value = parameter<U::FIntProperty>(set_flag, STR("Value"), 8);
        U::FBoolProperty* overwrite = parameter<U::FBoolProperty>(set_flag, STR("Overwrite"), 12);
        U::FBoolProperty* decrease = parameter<U::FBoolProperty>(set_flag, STR("Force_Decrease"), 13);
        U::UClass* code = find<U::UClass>(code_class);
        U::UObject* library = find<U::UObject>(code_default);
        U::UFunction* global_ping = script(code, STR("GlobalPing"), 3, 32);
        U::FStrProperty* ping = parameter<U::FStrProperty>(global_ping, STR("Ping_ID"), 0);
        U::FObjectProperty* sender = parameter<U::FObjectProperty>(global_ping, STR("Sending_Actor"), 16);
        U::FObjectProperty* world_context = parameter<U::FObjectProperty>(global_ping, STR("__WorldContext"), 24);

        bool ready(const Seat& seat) const
        {
            return query_faction && points && award_faction && award && flag && value && overwrite && decrease &&
                query_faction->GetEnum() && query_faction->GetEnum().Get() == award_faction->GetEnum().Get() &&
                parameter<U::FByteProperty>(find_reputation, STR("Relationship"), 1, true) &&
                parameter<U::FByteProperty>(find_reputation, STR("Reputation"), 2, true) &&
                code && library && library->HasAnyFlags(U::RF_ClassDefaultObject) && library->GetClassPrivate() == code &&
                ping && sender && world_context && sender->GetPropertyClass() && world_context->GetPropertyClass() &&
                seat.pawn->IsA(sender->GetPropertyClass().Get()) && seat.instance->IsA(world_context->GetPropertyClass().Get());
        }

        int reputation(U::UObject* instance) const
        {
            alignas(8) std::array<std::byte, 8> args{};
            query_faction->SetPropertyValueInContainer(args.data(), 3);
            instance->ProcessEvent(find_reputation, args.data());
            return points->GetPropertyValueInContainer(args.data());
        }

        void reset_tarot(U::UObject* instance, const U::TCHAR* name) const
        {
            alignas(8) std::array<std::byte, 16> args{};
            flag->SetPropertyValueInContainer(args.data(), U::FName{name, U::FNAME_Add});
            value->SetPropertyValueInContainer(args.data(), -1);
            overwrite->SetPropertyValueInContainer(args.data(), true);
            decrease->SetPropertyValueInContainer(args.data(), true);
            instance->ProcessEvent(set_flag, args.data());
        }

        void grant(U::UObject* instance, int change) const
        {
            alignas(8) std::array<std::byte, 8> args{};
            award_faction->SetPropertyValueInContainer(args.data(), 3);
            award->SetPropertyValueInContainer(args.data(), change);
            instance->ProcessEvent(add_reputation, args.data());
        }

        void notify(const Seat& seat) const
        {
            alignas(8) std::array<std::byte, 32> args{};
            ping->InitializeValue_InContainer(args.data());
            ping->SetPropertyValueInContainer(args.data(), U::FString{STR("Player_Teleport")});
            sender->SetObjectPropertyValue(sender->ContainerPtrToValuePtr<void>(args.data()), seat.pawn);
            world_context->SetObjectPropertyValue(world_context->ContainerPtrToValuePtr<void>(args.data()), seat.instance);
            library->ProcessEvent(global_ping, args.data());
            ping->DestroyValue_InContainer(args.data());
        }
    };

    struct Duration
    {
        U::UObject* instance;
        U::FIntProperty* integer = field<U::FIntProperty>(instance->GetClassPrivate(), STR("DreamVisit_Time"));
        U::FFloatProperty* real = field<U::FFloatProperty>(instance->GetClassPrivate(), STR("DreamVisit_Time"));
        U::FDoubleProperty* large = field<U::FDoubleProperty>(instance->GetClassPrivate(), STR("DreamVisit_Time"));

        explicit operator bool() const { return integer || real || large; }
        bool set(int seconds) const
        {
            if (integer)
            {
                integer->SetPropertyValueInContainer(instance, seconds);
                return integer->GetPropertyValueInContainer(instance) == seconds;
            }
            if (real)
            {
                real->SetPropertyValueInContainer(instance, static_cast<float>(seconds));
                return real->GetPropertyValueInContainer(instance) == seconds;
            }
            large->SetPropertyValueInContainer(instance, static_cast<double>(seconds));
            return large->GetPropertyValueInContainer(instance) == seconds;
        }
    };

    struct EffectsReceipt
    {
        U::FWeakObjectPtr world, save;
        std::string campaign, operation, kind, destination, tarot;
        dream::Effects result;
    };
    thread_local std::optional<EffectsReceipt> receipt;

    bool valid_operation(std::string_view operation)
    {
        return operation.size() == 32 && operation.find_first_not_of('0') != operation.npos &&
            std::ranges::all_of(operation, [](char digit) {
                return (digit >= '0' && digit <= '9') || (digit >= 'A' && digit <= 'F');
            });
    }
}

bool dream::is_dream_map(std::string_view map)
{
    return std::ranges::find(dream_maps, map) != dream_maps.end();
}

bool dream::prepare_duration(const native_host_resume::OrdinaryObservation& host, std::string_view kind)
{
    const auto seat = qualified(host);
    const auto use = item(kind);
    if (!seat || !use) return false;
    const Duration duration{seat->instance};
    return duration && duration.set(use->duration) && current(*seat);
}

std::optional<dream::Route> dream::inspect(const native_host_resume::OrdinaryObservation& host, std::string_view kind,
    std::string_view& diagnostic)
{
    diagnostic = "native_dream_scope_unavailable";
    const auto seat = qualified(host);
    if (!seat || !item(kind)) return {};
    const auto bed = native_stock_rest::inspect_saved_rest(host, diagnostic);
    if (!bed) return {};
    diagnostic = "native_dream_tarot_unavailable";
    const ReadFlag flags{script(seat->instance->GetClassPrivate(), STR("Check_SaveFlag"), 3, 16)};
    if (!flags || !current(*seat)) return {};
    const auto result = route(*seat, flags, host.map, *bed);
    if (!result || !native_zone::cooked_campaign_world(result->destination)) return {};
    diagnostic = "native_dream_effect_schema_unavailable";
    if (!EffectCalls{seat->instance->GetClassPrivate()}.ready(*seat) || !Duration{seat->instance} ||
        !current(*seat)) return {};
    diagnostic = {};
    return result;
}

dream::Effects dream::apply(const native_host_resume::OrdinaryObservation& host, std::string_view operation,
    std::string_view kind, std::string_view destination, std::string_view selected_tarot, bool present)
{
    const auto seat = qualified(host);
    const auto use = item(kind);
    if (!seat || !use || !valid_operation(operation)) return {"native_dream_scope_unavailable"};
    if (receipt && (receipt->world.Get() != seat->world || receipt->save.Get() != seat->save ||
                   receipt->campaign != seat->campaign)) receipt.reset();
    if (receipt)
    {
        if (receipt->operation != operation || receipt->kind != kind || receipt->destination != destination ||
            receipt->tarot != selected_tarot) return {"native_dream_effect_operation_changed"};
        auto result = receipt->result;
        if (!present) result.presentation_ms = 0;
        return result;
    }

    std::string_view diagnostic;
    const auto planned = inspect(host, kind, diagnostic);
    if (!planned) return {diagnostic};
    if (planned->destination != destination || planned->tarot != selected_tarot)
        return {"native_dream_effect_route_changed"};
    const EffectCalls calls{seat->instance->GetClassPrivate()};
    const ReadFlag flags{script(seat->instance->GetClassPrivate(), STR("Check_SaveFlag"), 3, 16)};
    if (!calls.ready(*seat) || !flags || !current(*seat))
        return {"native_dream_effect_schema_unavailable"};
    const auto before = calls.reputation(seat->instance);
    if (!current(*seat) || before > std::numeric_limits<int>::max() - use->reputation)
        return {"native_dream_effect_reputation_unavailable"};

    constexpr Effects uncertain{"mutation_unverified_native_dream_effects"};
    // Reserve the receipt before executing any stock mutation. A lost reply must not grant another award.
    receipt.emplace(EffectsReceipt{seat->world, seat->save, std::string{seat->campaign}, std::string{operation},
        std::string{kind}, std::string{destination}, std::string{selected_tarot}, uncertain});
    if (!selected_tarot.empty())
    {
        const auto choice = std::ranges::find(tarot, selected_tarot, &Tarot::token);
        if (choice == tarot.end()) return uncertain;
        calls.reset_tarot(seat->instance, choice->name);
        if (!current(*seat) || flags.read(seat->instance, choice->name) != -1 || !current(*seat))
            return uncertain;
    }
    calls.grant(seat->instance, use->reputation);
    if (!current(*seat)) return uncertain;
    const auto after = calls.reputation(seat->instance);
    if (!current(*seat) || after <= before) return uncertain;
    calls.notify(*seat);
    if (!current(*seat) || calls.reputation(seat->instance) != after || !current(*seat)) return uncertain;
    receipt->result = {"applied", before, after};
    if (present)
        receipt->result.presentation_ms = silverfish::resident_avatar_equipment::present_local_consumable(
            seat->world, seat->pawn, host.map, use->item_class);
    return receipt->result;
}
