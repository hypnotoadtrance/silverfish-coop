#include "host_guest_save.hpp"
#include "guest_consumable.hpp"
#include "guest_regen.hpp"
#include "stock_guest_profile.hpp"
#include "host_resume.hpp"
#include "stock_board_contract.hpp"
#include "stock_reputation.hpp"

#include <algorithm>
#include <cmath>
#include <format>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include <Helpers/String.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace guest = silverfish::native_host_guest_save;
    namespace save = silverfish::native_save_scope;
    namespace session = silverfish::session_observation;
    namespace title = silverfish::native_title_entry;

    // The server creates the remote pawn on the host save, before it knows
    // which character joined. Re-evaluate movement once its own passives are
    // visible to the stock calculation, or prediction uses a different jump.
    void refresh_bound_jump(U::UObject* pawn, U::UObject* detached, U::UObject* stock)
    {
        if (!silverfish::native_guest_regen::qualifies_detached_guest(pawn, detached, stock)) return;
        auto* calculate = pawn->GetFunctionByNameInChain(U::FName{STR("Calc_JumpVelocity"), U::FNAME_Find});
        if (!calculate || calculate->GetOuterPrivate() != pawn->GetClassPrivate() ||
            calculate->GetNumParms() || calculate->GetParmsSize() || calculate->GetReturnProperty() ||
            calculate->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net)) return;
        pawn->ProcessEvent(calculate, nullptr);
    }

    struct Frame
    {
        std::string slot, map, pawn;
        save::DetachedGuestCapture value;
        bool captured{};
    };

    struct Entry
    {
        std::string character, map, pawn_name, controller_name, connection_name, loaded_slot;
        U::FWeakObjectPtr world, pawn, controller, connection, detached;
        std::optional<Frame> frame;
        bool bound{}, retained{}, rebound{}, downed{};
        bool disguise_pending{};
    };

    struct Campaign
    {
        std::string id;
        U::FWeakObjectPtr instance, stock;
        std::vector<Entry> guests;
        std::map<std::string, std::string, std::less<>> generation_owners;
    };

    std::optional<Campaign> campaign;

    template<typename T>
    T* field(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = owner ? U::CastField<T>(owner->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object(U::UObject* owner, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(owner, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
    }

    bool live(U::UObject* object)
    {
        constexpr auto flags = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->IsUnreachable() && !object->HasAnyFlags(flags);
    }

    bool live_pawn(U::UObject* pawn)
    {
        auto* destroying = live(pawn) ? field<U::FBoolProperty>(pawn, STR("bActorIsBeingDestroyed")) : nullptr;
        return destroying && !destroying->GetPropertyValueInContainer(pawn);
    }

    bool token(std::string_view value)
    {
        return value.size() == 32 && value.find_first_not_of('0') != value.npos &&
            std::ranges::all_of(value, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
    }

    std::string character_id(std::string_view value)
    {
        if (value.size() != 36 || value[8] != '-' || value[13] != '-' || value[18] != '-' || value[23] != '-') return {};
        std::string compact;
        compact.reserve(32);
        for (const auto ch : value)
            if (ch != '-') compact.push_back(ch);
        return token(compact) ? std::string{value} : std::string{};
    }

    bool valid_generation(std::string_view value)
    {
        return value.starts_with("SFCoop_") && token(value.substr(7));
    }

    save::TitleResult refused(std::string_view message)
    {
        return {false, false, message};
    }

    U::UObject* exact_host(const session::HostRoster& roster, U::UObject* stock, std::string_view scope)
    {
        if (!U::IsInGameThreadRaw() || !token(scope) || !silverfish::native_host_resume::ordinary_active() ||
            !live(roster.world) || !live(roster.controller) || !live_pawn(roster.pawn) || !live(roster.driver) ||
            !live(stock) || !save::host_resume_installed(roster.world, scope, stock) ||
            object(roster.world, STR("NetDriver")) != roster.driver || object(roster.driver, STR("ServerConnection")) ||
            object(roster.controller, STR("Pawn")) != roster.pawn || object(roster.pawn, STR("Save")) != stock)
            return nullptr;
        auto* instance = object(roster.world, STR("OwningGameInstance"));
        return live(instance) && object(instance, STR("SaveSlot_Ref")) == stock ? instance : nullptr;
    }

    bool exact_campaign(U::UObject* instance, U::UObject* stock, std::string_view scope)
    {
        return campaign && campaign->id == scope && campaign->instance.Get() == instance && campaign->stock.Get() == stock;
    }

    Entry* by_character(std::string_view character)
    {
        const auto member = std::ranges::find(campaign->guests, character, &Entry::character);
        return member == campaign->guests.end() ? nullptr : &*member;
    }

    bool ready_member(const session::HostRoster& roster, const session::RosterMember& member)
    {
        return member.state == session::RosterMemberState::ready && live_pawn(member.pawn) &&
            member.pawn != roster.pawn && live(member.controller) && member.controller != roster.controller &&
            live(member.connection) && member.pawn->GetWorld() == roster.world &&
            object(member.pawn, STR("Controller")) == member.controller &&
            object(member.controller, STR("Pawn")) == member.pawn && object(member.controller, STR("Player")) == member.connection &&
            object(member.connection, STR("Driver")) == roster.driver &&
            object(member.connection, STR("PlayerController")) == member.controller &&
            object(member.connection, STR("OwningActor")) == member.controller;
    }

    bool matches(const Entry& entry, const session::RosterMember& member)
    {
        return entry.pawn.Get() == member.pawn && entry.controller.Get() == member.controller &&
            entry.connection.Get() == member.connection && entry.pawn_name == member.pawn_name &&
            entry.controller_name == member.controller_name && entry.connection_name == member.connection_name;
    }

    bool unique_save(const session::HostRoster& roster, U::UObject* expected, const U::AActor* owner)
    {
        return live(expected) && expected != object(roster.pawn, STR("Save")) &&
            std::ranges::none_of(roster.guests, [&](const auto& member) {
                return member.pawn && member.pawn != owner && object(member.pawn, STR("Save")) == expected;
            });
    }

    bool binding_live(const Entry& entry, const session::HostRoster& roster)
    {
        auto* detached = entry.detached.Get();
        if (!entry.bound || entry.world.Get() != roster.world || entry.map != roster.map ||
            !unique_save(roster, detached, U::Cast<U::AActor>(entry.pawn.Get()))) return false;
        return std::ranges::any_of(roster.guests, [&](const auto& member) {
            return matches(entry, member) && ready_member(roster, member) && object(member.pawn, STR("Save")) == detached;
        });
    }

    bool release_departed(Entry& entry, const session::HostRoster& roster, U::UObject* stock)
    {
        auto* pawn = entry.pawn.Get();
        auto* detached = entry.detached.Get();
        if (live_pawn(pawn) && object(pawn, STR("Save")) == detached)
        {
            // A possibly still playing replicated pawn must never be put on the host save.
            if (std::ranges::any_of(roster.guests, [&](const auto& member) {
                return member.pawn == pawn || (!member.pawn && member.connection == entry.connection.Get());
            })) return false;
            auto* pawn_controller = object(pawn, STR("Controller"));
            auto* slot = field<U::FObjectProperty>(pawn, STR("Save"));
            if (entry.world.Get() != roster.world || static_cast<U::AActor*>(pawn)->GetWorld() != roster.world ||
                (pawn_controller && pawn_controller != entry.controller.Get()) || !slot ||
                !live(stock) || slot->GetPropertyClass().Get() != stock->GetClassPrivate()) return false;
            auto* target = slot->ContainerPtrToValuePtr<void>(pawn);
            slot->SetObjectPropertyValue(target, stock);
            if (slot->GetObjectPropertyValue(target) != stock) return false;
        }
        entry.bound = false;
        entry.retained = true;
        return true;
    }

    std::optional<save::DetachedGuestCapture> personal_summary(U::UObject* detached)
    {
        auto* backpack = field<U::FArrayProperty>(detached, STR("PlayerBackpack"));
        auto* equipment = field<U::FArrayProperty>(detached, STR("PlayerEquipment"));
        auto* health = field<U::FDoubleProperty>(detached, STR("PlayerHealth"));
        if (!backpack || !equipment || !health) return {};
        U::FScriptArrayHelper bag(backpack, backpack->ContainerPtrToValuePtr<void>(detached));
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(detached));
        const auto points = health->GetPropertyValueInContainer(detached);
        if (!std::isfinite(points) || bag.Num() < 0 || bag.Num() > 4096 || slots.Num() < 0 || slots.Num() > 4096)
            return {};
        return save::DetachedGuestCapture{bag.Num(), slots.Num(), points};
    }

    session::HostRosterResult observe(const session::HostRoster& roster)
    {
        return session::observe_host_roster(roster.world, roster.map, roster.controller, roster.pawn);
    }

    void append_frame(std::string& lines, std::string_view tag, const Entry& entry)
    {
        if (const auto& frame = entry.frame)
            lines.append(std::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\n", tag, frame->captured ? "captured" : "restored",
                frame->slot, frame->map, frame->pawn, frame->value.backpack, frame->value.equipment));
    }

    Entry* exact_binding(std::string_view character, std::string_view pawn)
    {
        if (!character.empty())
        {
            auto* entry = by_character(character);
            return entry && (pawn.empty() || entry->pawn_name == pawn) ? entry : nullptr;
        }
        if (pawn.empty()) return nullptr;
        const auto entry = std::ranges::find_if(campaign->guests, [&](const auto& candidate) {
            return candidate.bound && candidate.pawn_name == pawn;
        });
        return entry == campaign->guests.end() ? nullptr : &*entry;
    }
}

save::TitleResult guest::reconcile(const session::HostRoster& roster, U::UObject* stock, std::string_view scope)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance) return refused("The native detached guest campaign is unavailable");
    if (!campaign) return {true, false, {}};
    if (!exact_campaign(instance, stock, scope)) return refused("The detached guest campaign changed");
    bool changed{};
    for (auto& entry : campaign->guests)
        if (entry.bound && !binding_live(entry, roster) && release_departed(entry, roster, stock)) changed = true;
    return {true, changed, {}};
}

guest::BindResult guest::bind(const session::HostRoster& roster, U::UObject* stock, const BindRequest& request)
{
    const auto reject = [](std::string_view reason) -> BindResult { return {nullptr, reason}; };
    auto* instance = exact_host(roster, stock, request.scope);
    const auto character = character_id(request.character);
    if (!instance || character.empty() || (!request.generation.empty() && !valid_generation(request.generation)) ||
        (request.creator && !request.generation.empty()) ||
        (request.health && (!std::isfinite(*request.health) || *request.health < 0)))
        return reject("The native guest binding values are unavailable");
    const auto current = observe(roster);
    if (!current.roster) return reject("The native guest binding roster is unavailable");
    const auto member = std::ranges::find_if(current.roster->guests, [&](const auto& value) {
        return value.pawn_name == request.pawn && value.controller_name == request.controller &&
            value.connection_name == request.connection && ready_member(*current.roster, value);
    });
    if (member == current.roster->guests.end()) return reject("The exact native guest connection is unavailable");
    if (!campaign) campaign.emplace(Campaign{std::string{request.scope}, instance, stock});
    if (!reconcile(*current.roster, stock, request.scope).accepted)
        return reject("The native detached guest campaign changed");
    auto* prior = by_character(character);
    if (prior && prior->bound)
    {
        if (!binding_live(*prior, *current.roster) || !matches(*prior, *member) ||
            (!request.generation.empty() && prior->loaded_slot != request.generation &&
             (!prior->frame || prior->frame->slot != request.generation)))
            return reject("The native guest character already owns another live binding");
        const auto summary = personal_summary(prior->detached.Get());
        if (!summary) return reject("The native guest save summary is unavailable");
        return {prior->detached.Get(), {}, prior->rebound, !prior->loaded_slot.empty(), summary->backpack, summary->equipment};
    }
    if (std::ranges::any_of(campaign->guests, [&](const auto& other) {
        return &other != prior && other.bound && (other.pawn.Get() == member->pawn || other.connection.Get() == member->connection);
    })) return reject("The native guest connection already owns another character");
    if (!request.generation.empty())
    {
        const auto used = campaign->generation_owners.find(request.generation);
        if (used != campaign->generation_owners.end() && used->second != character)
            return reject("The native guest save generation belongs to another character");
    }
    auto* pawn = member->pawn;
    auto* slot = field<U::FObjectProperty>(pawn, STR("Save"));
    auto* maximum = field<U::FDoubleProperty>(pawn, STR("MaxHealth"));
    if (!slot || slot->GetPropertyClass().Get() != stock->GetClassPrivate() ||
        object(pawn, STR("Save")) != stock || !maximum)
        return reject("The native guest pawn does not hold the stock save before detaching");
    const auto max_health = maximum->GetPropertyValueInContainer(pawn);
    if (!std::isfinite(max_health) || max_health <= 0 || (request.health && *request.health > max_health))
        return reject("Saved guest health is outside the pawn's native range");

    U::UObject* detached{};
    if (prior)
    {
        if (!prior->retained || prior->world.Get() != roster.world || prior->map != roster.map ||
            (!request.generation.empty() && prior->loaded_slot != request.generation &&
             (!prior->frame || prior->frame->slot != request.generation)))
            return reject("The retained guest save belongs to another visit or generation");
        detached = prior->detached.Get();
    }
    else
    {
        const auto prepared = save::prepare_detached_guest_generation(roster.world, roster.controller, roster.pawn,
            stock, request.scope, request.generation);
        if (!prepared.save) return reject(prepared.reason);
        detached = prepared.save;
    }
    const bool fresh = !prior && request.generation.empty();
    if (fresh)
    {
        const auto summary = personal_summary(detached);
        const auto defaults = personal_summary(stock->GetClassPrivate()->GetClassDefaultObject().Get());
        if (!summary || !defaults || defaults->backpack != summary->backpack || defaults->equipment != summary->equipment)
            return reject("The fresh native guest save differs from stock inventory defaults");
    }
    if (!prior && !save::reference_detached_guest_save(instance, detached, true))
        return reject("The detached native guest save reference is unavailable");
    const auto discard = [&] {
        if (!prior) save::reference_detached_guest_save(instance, detached, false);
    };
    if (fresh && request.creator &&
        !silverfish::native_stock_guest_profile::install_fresh(
            detached, instance, request.creator->name, request.creator->appearance, request.creator->profile))
    {
        discard();
        return reject("The stock guest creator profile could not be applied");
    }
    const auto checked = observe(roster);
    if (!checked.roster || exact_host(*checked.roster, stock, request.scope) != instance ||
        !exact_campaign(instance, stock, request.scope) || !unique_save(*checked.roster, detached, nullptr) ||
        std::ranges::none_of(checked.roster->guests, [&](const auto& value) {
            return value.pawn == pawn && value.connection == member->connection && value.controller == member->controller &&
                value.pawn_name == request.pawn && value.controller_name == request.controller &&
                value.connection_name == request.connection && ready_member(*checked.roster, value);
        }) || object(pawn, STR("Save")) != stock)
    {
        discard();
        return reject("The exact native guest connection changed while preparing the save");
    }

    const auto summary = personal_summary(detached);
    auto* health = field<U::FDoubleProperty>(detached, STR("PlayerHealth"));
    if (!summary || !health || detached->GetClassPrivate() != stock->GetClassPrivate())
    {
        discard();
        return reject("The detached native guest save schema is unavailable");
    }
    auto points = prior ? summary->health : request.health.value_or(fresh ? max_health : summary->health);
    points = std::min(points, max_health);
    const bool downed = points <= 0 || (prior && prior->downed && points <= 1);
    if (downed) points = std::min(1.0, max_health);
    auto* target = slot->ContainerPtrToValuePtr<void>(pawn);
    health->SetPropertyValueInContainer(detached, points);
    slot->SetObjectPropertyValue(target, detached);
    if (slot->GetObjectPropertyValue(target) != detached || health->GetPropertyValueInContainer(detached) != points ||
        !unique_save(*checked.roster, detached, pawn) || exact_host(*checked.roster, stock, request.scope) != instance)
    {
        if (slot->GetObjectPropertyValue(target) == detached) slot->SetObjectPropertyValue(target, stock);
        health->SetPropertyValueInContainer(detached, summary->health);
        discard();
        return reject("The detached native guest save binding did not verify");
    }

    const bool rebound = prior != nullptr;
    if (!prior)
    {
        Entry fresh_entry;
        fresh_entry.character = character;
        fresh_entry.loaded_slot = request.generation;
        fresh_entry.detached = detached;
        if (!request.generation.empty())
            fresh_entry.frame = Frame{std::string{request.generation}, checked.roster->map, member->pawn_name, *summary, false};
        campaign->guests.push_back(std::move(fresh_entry));
        prior = &campaign->guests.back();
    }
    prior->map = checked.roster->map;
    prior->pawn_name = member->pawn_name;
    prior->controller_name = member->controller_name;
    prior->connection_name = member->connection_name;
    prior->world = roster.world;
    prior->pawn = pawn;
    prior->controller = member->controller;
    prior->connection = member->connection;
    prior->rebound = rebound;
    prior->bound = true;
    prior->downed = downed;
    if (!request.generation.empty()) campaign->generation_owners.try_emplace(std::string{request.generation}, character);
    silverfish::native_guest_consumable::expire_detached_timed_effects(detached, stock);
    if (!downed) refresh_bound_jump(pawn, detached, stock);
    prior->disguise_pending = !silverfish::stock_reputation::refresh_disguise(roster.world, pawn, detached, stock);
    return {detached, {}, rebound, !prior->loaded_slot.empty(), summary->backpack, summary->equipment, true};
}

U::UObject* guest::find_live(const session::HostRoster& roster, U::UObject* stock, std::string_view scope,
    std::string_view character, std::string_view pawn)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope)) return nullptr;
    auto* entry = exact_binding(character, pawn);
    return entry && binding_live(*entry, roster) ? entry->detached.Get() : nullptr;
}

U::UObject* guest::find_retained(const session::HostRoster& roster, U::UObject* stock, std::string_view scope,
    std::string_view character)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope) || character_id(character).empty()) return nullptr;
    auto* entry = by_character(character);
    if (!entry || !entry->retained || entry->world.Get() != roster.world || entry->map != roster.map ||
        (entry->bound && !binding_live(*entry, roster))) return nullptr;
    auto* detached = entry->detached.Get();
    return unique_save(roster, detached, U::Cast<U::AActor>(entry->pawn.Get())) ? detached : nullptr;
}

bool guest::travel_checkpoint_matches(const session::HostRoster& roster, U::UObject* stock,
    std::string_view scope, std::span<const TravelSave> guests, bool allow_rebound,
    std::span<const std::string_view> absent)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || guests.size() != roster.guests.size() + absent.size()) return false;
    if (!campaign) return guests.empty();
    if (!exact_campaign(instance, stock, scope) || guests.size() != campaign->guests.size()) return false;
    // Wipe recovery separately checks each replacement against its settled
    // SaveGame. The frame can still identify the pawn that wrote that generation.
    return std::ranges::all_of(campaign->guests, [&](const Entry& owner) {
        const auto record = std::ranges::find(guests, owner.character, &TravelSave::character);
        const auto& frame = owner.frame;
        const bool expected_absent = std::ranges::find(absent, owner.character) != absent.end();
        const bool owned = expected_absent ? !owner.bound && owner.retained && owner.world.Get() == roster.world
                                           : binding_live(owner, roster);
        return record != guests.end() && owned && owner.detached.Get() && frame && frame->captured &&
            frame->map == roster.map && (frame->pawn == owner.pawn_name || (allow_rebound && owner.rebound)) &&
            frame->slot == record->generation;
    });
}

bool guest::retire_travel_source(const session::HostRoster& destination, U::UObject* stock,
    std::string_view scope, std::string_view source)
{
    auto* instance = exact_host(destination, stock, scope);
    if (!instance || source == destination.map || !destination.guests.empty()) return false;
    if (!campaign) return true;
    if (!exact_campaign(instance, stock, scope) ||
        std::ranges::any_of(campaign->guests, [&](const Entry& owner) {
            return owner.world.Get() == destination.world || owner.map != source || !owner.frame ||
                !owner.frame->captured || owner.frame->map != source;
        })) return false;
    // Source actors can still be reachable during level teardown. Release
    // only our GameInstance references and leave their save pointers alone.
    while (!campaign->guests.empty())
    {
        if (!save::reference_detached_guest_save(instance, campaign->guests.back().detached.Get(), false)) return false;
        campaign->guests.pop_back();
    }
    return true;
}

save::TitleResult guest::retain(const session::HostRoster& roster, U::UObject* stock, std::string_view scope,
    std::string_view character, std::string_view pawn)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope) || character_id(character).empty() || pawn.empty())
        return refused("The exact guest inventory could not be retained");
    const auto current = observe(roster);
    if (!current.roster || !reconcile(*current.roster, stock, scope).accepted)
        return refused("The guest retention roster is unavailable");
    auto* entry = exact_binding(character, pawn);
    if (!entry || entry->world.Get() != roster.world || entry->map != roster.map ||
        (!binding_live(*entry, *current.roster) && (entry->bound || !entry->retained)) || !entry->detached.Get())
        return refused("The exact guest inventory could not be retained");
    const bool changed = !entry->retained;
    entry->retained = true;
    return {true, changed, "retained exact co-op guest inventory"};
}

save::TitleResult guest::capture(const session::HostRoster& roster, U::UObject* stock, std::string_view scope,
    std::string_view character, std::string_view pawn, std::string_view generation)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope) || !valid_generation(generation) ||
        (pawn.empty() && character_id(character).empty()) || (!character.empty() && character_id(character).empty()))
        return refused("The guest checkpoint identity is unavailable");
    const auto current = observe(roster);
    if (!current.roster || !reconcile(*current.roster, stock, scope).accepted)
        return refused("The guest checkpoint roster is unavailable");
    auto* entry = exact_binding(character, pawn);
    if (!entry || entry->world.Get() != roster.world || entry->map != roster.map ||
        (pawn.empty() ? !entry->retained : !binding_live(*entry, *current.roster)) ||
        (entry->bound && !binding_live(*entry, *current.roster)) ||
        !unique_save(*current.roster, entry->detached.Get(), U::Cast<U::AActor>(entry->pawn.Get())))
        return refused("The guest checkpoint does not own a detached stock save");
    auto* detached = entry->detached.Get();
    if (entry->frame && entry->frame->captured && entry->frame->slot == generation &&
        entry->frame->pawn == entry->pawn_name && entry->frame->map == entry->map)
        return {true, false, "detached stock guest save captured"};
    if (campaign->generation_owners.contains(generation))
        return refused("The co-op guest save generation already exists");

    silverfish::native_guest_consumable::expire_detached_timed_effects(detached, stock);
    const auto result = save::capture_detached_guest_generation(roster.world, roster.controller, roster.pawn, stock,
        detached, scope, generation);
    if (result.wrote) campaign->generation_owners.try_emplace(std::string{generation}, entry->character);
    if (!result.capture) return {false, result.wrote, result.reason};
    const auto verified = observe(roster);
    if (!verified.roster || exact_host(*verified.roster, stock, scope) != instance || entry->detached.Get() != detached ||
        (entry->bound && !binding_live(*entry, *verified.roster)) ||
        !unique_save(*verified.roster, detached, U::Cast<U::AActor>(entry->pawn.Get())))
        return {false, true, "The detached guest checkpoint lost its exact owner"};
    entry->frame = Frame{std::string{generation}, entry->map, entry->pawn_name, *result.capture, true};
    return {true, true, "detached stock guest save captured"};
}

save::TitleResult guest::release_retained(const session::HostRoster& roster, U::UObject* stock, std::string_view scope,
    std::string_view character, std::string_view generation)
{
    constexpr std::string_view done = "committed retained guest saves released";
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope) || character_id(character).empty() ||
        (!generation.empty() && !valid_generation(generation)))
        return refused("The retained guest checkpoint scope is unavailable");
    const auto current = observe(roster);
    if (!current.roster || !reconcile(*current.roster, stock, scope).accepted)
        return refused("The retained guest checkpoint roster is unavailable");
    auto* entry = by_character(character);
    if (!entry || !entry->retained) return {true, false, done};
    if (!entry->frame || !entry->frame->captured || (!generation.empty() && entry->frame->slot != generation))
        return refused("The retained guest save does not match the committed generation");
    if (entry->bound)
    {
        if (!binding_live(*entry, *current.roster)) return refused("The retained guest connection is changing");
        entry->retained = false;
    }
    else
    {
        if (!unique_save(*current.roster, entry->detached.Get(), nullptr) ||
            !save::reference_detached_guest_save(instance, entry->detached.Get(), false))
            return refused("The retired guest save reference could not be released");
        std::erase_if(campaign->guests, [&](const auto& item) { return item.character == character; });
    }
    return {true, true, done};
}

std::vector<guest::LiveGuest> guest::live_guests(const session::HostRoster& roster, U::UObject* stock, std::string_view scope)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope)) return {};
    std::vector<LiveGuest> result;
    result.reserve(roster.guests.size());
    for (const auto& entry : campaign->guests)
        if (binding_live(entry, roster))
            result.push_back({U::Cast<U::AActor>(entry.pawn.Get()), entry.controller.Get(), entry.connection.Get(),
                entry.detached.Get(), entry.character, entry.pawn_name});
    return result;
}

void guest::refresh_personal_effects(const session::HostRoster& roster, U::UObject* stock, std::string_view scope,
                              bool approval_changed)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || !exact_campaign(instance, stock, scope)) return;
    for (auto& entry : campaign->guests)
    {
        if (!entry.bound) continue;
        if (approval_changed) entry.disguise_pending = true;
        if (!binding_live(entry, roster)) continue;
        silverfish::native_guest_consumable::expire_detached_timed_effects(entry.detached.Get(), stock);
        if (!entry.disguise_pending) continue;
        entry.disguise_pending = !silverfish::stock_reputation::refresh_disguise(
            roster.world, entry.pawn.Get(), entry.detached.Get(), stock);
    }
}

std::string guest::status_rows(const session::HostRoster& roster, U::UObject* stock, std::string_view scope)
{
    auto* instance = exact_host(roster, stock, scope);
    if (!instance || (campaign && !exact_campaign(instance, stock, scope))) return {};
    std::string lines{"native-guest-save-retention\t1\n"};
    std::vector<const Entry*> live_guests;
    if (campaign)
        for (const auto& entry : campaign->guests)
        {
            if (binding_live(entry, roster))
            {
                live_guests.push_back(&entry);
                lines.append(std::format("native-guest-save-member\tbound\t{}\n", entry.pawn_name));
                if (const auto xp = silverfish::stock_board_contract::read_quest_xp(entry.detached.Get()); xp && xp->earned > 0)
                    lines.append(std::format("native-guest-earned-quest-xp\t{}\t{}\n", entry.character, xp->earned));
                if (entry.frame && entry.frame->pawn == entry.pawn_name) append_frame(lines, "native-guest-save-member-frame", entry);
                if (entry.rebound)
                    lines.append(std::format("native-guest-save-rebound\t{}\t{}\n", entry.character, entry.pawn_name));
            }
            if (entry.retained && entry.frame && entry.frame->captured)
            {
                const auto& frame = *entry.frame;
                lines.append(std::format("native-guest-save-retained-frame\t{}\t{}\t{}\t{}\t{}\n",
                    entry.character, frame.slot, frame.map, frame.pawn, frame.value.health));
            }
        }
    if (live_guests.size() == 1)
    {
        const auto& entry = *live_guests.front();
        lines.append(std::format("native-guest-save\tbound\t{}\n", entry.pawn_name));
        if (entry.frame && entry.frame->pawn == entry.pawn_name) append_frame(lines, "native-guest-save-frame", entry);
    }
    else
        lines.append(live_guests.empty() ? "native-guest-save\tstock\n" : "native-guest-save\tmultiple\n");
    return lines;
}

save::TitleResult guest::close_scope(const title::Input& input, std::string_view scope)
{
    if (!U::IsInGameThreadRaw() || !token(scope)) return refused("The detached guest campaign scope did not match");
    if (!campaign) return {true, false, {}};
    if (campaign->id != scope || save::selected_id() != scope || input.phase != title::Phase::ready ||
        input.listening || input.server || input.clients != 0)
        return refused("The detached guest campaign is still in use");
    const auto stock_title = title::observe(input);
    if (!stock_title || !stock_title->ready()) return refused("The stock title is unavailable for detached guest cleanup");
    auto* instance = campaign->instance.Get();
    if (instance && object(input.world, STR("OwningGameInstance")) != instance)
        return refused("The detached guest campaign changed GameInstance");
    for (const auto& entry : campaign->guests)
        if (auto* pawn = entry.pawn.Get(); live_pawn(pawn) && static_cast<U::AActor*>(pawn)->GetWorld() == input.world)
            return refused("The detached guest pawn is still live in the active world");

    bool changed{};
    while (!campaign->guests.empty())
    {
        const auto& entry = campaign->guests.back();
        if (!save::reference_detached_guest_save(instance, entry.detached.Get(), false))
            return {false, changed, "The detached guest save reference could not be retired"};
        campaign->guests.pop_back();
        changed = true;
    }
    campaign.reset();
    return {true, changed, {}};
}
