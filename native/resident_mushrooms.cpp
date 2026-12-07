#include "resident_mushrooms.hpp"

#include "content_paths.hpp"
#include "session_observation.hpp"
#include "weather_reflection.hpp"
#include "world_path.hpp"
#include "zone_exit.hpp"

#include <Helpers/String.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/GameplayStatics.hpp>
#include <Unreal/SoftObjectPtr.hpp>
#include <Unreal/Transform.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/World.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <format>
#include <limits>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace
{
    namespace mushrooms = silverfish::resident_mushrooms;
    namespace census = silverfish::session_observation;
    namespace escrow = silverfish::loot_escrow;
    namespace reflect = silverfish::weather_reflection;
    namespace U = RC::Unreal;
    using Clock = std::chrono::steady_clock;
    using Guid = std::array<std::uint32_t, 4>;
    using Point = std::array<double, 3>;
    using reflect::field;
    using reflect::find;
    using reflect::live;

    constexpr auto patch_type = STR("/Game/Assets/PCG_Brushes/MushroomPatch_BP.MushroomPatch_BP_C");
    constexpr std::string_view patch_name = "MushroomPatch_BP_C";
    constexpr auto save_type = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto item_type = STR("/Game/Classes/Items/Item_Master_BP.Item_Master_BP_C");
    constexpr auto guid_type = STR("/Script/CoreUObject.Guid");
    constexpr int fruit_limit = 128, sparse_limit = 256, patch_limit = 1024, save_limit = 16384;
    constexpr double sample_radius = 2300., claim_radius = 275.;

    bool extent(const U::FScriptMap* map, int count, int slots)
    {
        return map && map->Num() >= 0 && map->Num() <= count &&
            map->Num() <= map->GetMaxIndex() && map->GetMaxIndex() <= slots;
    }

    U::FScriptMapLayout layout(U::FProperty* key, U::FProperty* value)
    {
        return U::FScriptMap::GetScriptLayout(key->GetSize(), key->GetMinAlignment(),
            value->GetSize(), value->GetMinAlignment());
    }

    bool authority(U::AActor* actor, U::UWorld* world)
    {
        auto* role = reflect::member<U::FByteProperty>(actor, STR("Role"));
        return role && role->GetPropertyValueInContainer(actor) == 3 &&
            reflect::flag(actor, STR("bActorIsBeingDestroyed")) == false &&
            (actor->GetWorld() == world || silverfish::native_zone::loaded_actor_level(actor, world));
    }

    U::UObject* read(U::FObjectProperty* property, const void* owner)
    {
        return property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner));
    }

    Point location(U::AActor* actor)
    {
        auto value = actor->K2_GetActorLocation();
        return {value.GetX(), value.GetY(), value.GetZ()};
    }

    double distance(const Point& a, const Point& b)
    {
        const double x = a[0]-b[0], y = a[1]-b[1], z = a[2]-b[2];
        return x*x + y*y + z*z;
    }

    Guid parse_guid(std::string_view value)
    {
        Guid words{};
        if (value.size() != 32 || !std::ranges::all_of(value, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
            })) return {};
        for (std::size_t i = 0; i < words.size(); ++i)
        {
            const auto* first = value.data() + i*8;
            if (std::from_chars(first, first+8, words[i], 16).ec != std::errc{}) return {};
        }
        return words;
    }

    std::string print_guid(const Guid& guid)
    {
        return std::format("{:08X}{:08X}{:08X}{:08X}", guid[0], guid[1], guid[2], guid[3]);
    }

    struct Stored
    {
        U::FProperty* property{};
        void operator()(void* value) const { property->DestroyAndFreeValue(value); }
    };
    using Value = std::unique_ptr<void, Stored>;
    Value copy(U::FProperty* property, const void* original)
    {
        Value value{property->AllocateAndInitializeValue(), {property}};
        if (value) property->CopyCompleteValue(value.get(), original);
        return value;
    }

    struct Patch
    {
        U::AActor* actor{};
        U::UWorld* world{};
        U::UObject *save{}, *instance{}, *level{};
        U::FStructProperty *data{}, *record{}, *child_guid{}, *guid{}, *transform{};
        U::FMapProperty *live_property{}, *save_property{};
        U::FArrayProperty* children{};
        U::FObjectProperty* actor_key{};
        U::FSoftObjectProperty *patch_key{}, *child_class{};
        U::FScriptMapLayout live_layout{}, save_layout{};
        U::UClass* item{};
        U::UFunction *save_patch{}, *remove{};
        U::FObjectProperty* remove_arg{};
        U::FSoftObjectPtr soft_key;

        bool bind(U::AActor* patch, U::UWorld* active, U::UObject* canonical)
        {
            world = active;
            actor = patch;
            save = canonical;
            instance = reflect::object_field(world, STR("OwningGameInstance"));
            level = live(patch) ? patch->GetLevel() : nullptr;
            item = find<U::UClass>(item_type);
            if (!reflect::exact(patch, patch_type) || !reflect::exact(save, save_type) || !item ||
                !actor->HasAnyFlags(U::RF_WasLoaded) || !current()) return false;
            auto* type = patch->GetClassPrivate();
            auto* record_type = find<U::UScriptStruct>(
                STR("/Game/Classes/Libraries/Structs/MushroomPatchSave_Struct.MushroomPatchSave_Struct"));
            auto* fruit_type = find<U::UScriptStruct>(STR("/Game/Classes/Libraries/Structs/SavedItem_Struct.SavedItem_Struct"));
            auto* identity = find<U::UScriptStruct>(guid_type);
            auto* transform_type = find<U::UScriptStruct>(STR("/Script/CoreUObject.Transform"));
            data = field<U::FStructProperty>(type, STR("PatchData"));
            children = field<U::FArrayProperty>(record_type, STR("Mushrooms_7_FAE4078E4D8D1EC7433B08A841D5B914"));
            auto* child = children ? U::CastField<U::FStructProperty>(children->GetInner()) : nullptr;
            child_guid = field<U::FStructProperty>(fruit_type, STR("ID_7_18CBAA0D44A4F0AA53DF3C9CF2E59420"));
            child_class = field<U::FSoftObjectProperty>(fruit_type, STR("Class_6_B3FAD7924D55642D659E8C891A0A53C6"));
            transform = field<U::FStructProperty>(fruit_type, STR("Transform_8_BD0C0F504E8E7DC44D04E59C402D9537"));
            if (!record_type || !fruit_type || !identity || !transform_type || !data || data->GetStruct().Get() != record_type ||
                !child || child->GetStruct().Get() != fruit_type || !child_class ||
                child_class->GetSize() != U::FSoftObjectPtr::StaticSize() || !child_guid ||
                child_guid->GetStruct().Get() != identity || child_guid->GetSize() != sizeof(Guid) ||
                !transform || transform->GetStruct().Get() != transform_type ||
                transform->GetSize() != sizeof(U::FTransform_As500Plus)) return false;
            live_property = field<U::FMapProperty>(type, STR("SpawnedShrooms"));
            actor_key = live_property ? U::CastField<U::FObjectProperty>(live_property->GetKeyProp()) : nullptr;
            guid = live_property ? U::CastField<U::FStructProperty>(live_property->GetValueProp()) : nullptr;
            save_property = reflect::member<U::FMapProperty>(save, STR("Mushrooms"));
            patch_key = save_property ? U::CastField<U::FSoftObjectProperty>(save_property->GetKeyProp()) : nullptr;
            record = save_property ? U::CastField<U::FStructProperty>(save_property->GetValueProp()) : nullptr;
            if (!actor_key || actor_key->GetPropertyClass().Get() != item || !guid ||
                guid->GetStruct().Get() != identity || guid->GetSize() != sizeof(Guid) ||
                !patch_key || patch_key->GetSize() != U::FSoftObjectPtr::StaticSize() || !record ||
                record->GetStruct().Get() != record_type || !patch_key->HasAnyPropertyFlags(U::CPF_HasGetValueTypeHash))
                return false;
            live_layout = layout(actor_key, guid);
            save_layout = layout(patch_key, record);
            if (actor_key->GetOffset_Internal() || patch_key->GetOffset_Internal() ||
                guid->GetOffset_Internal() != live_layout.ValueOffset || record->GetOffset_Internal() != save_layout.ValueOffset ||
                !extent(fruits(), fruit_limit, sparse_limit)) return false;
            save_patch = method(STR("SavePatch"), 0, 0);
            remove = method(STR("RemoveMushroom"), 1, sizeof(void*));
            remove_arg = field<U::FObjectProperty>(remove, STR("Object"));
            if (!save_patch || !remove_arg || remove_arg->GetOffset_Internal() || remove_arg->GetSize() != sizeof(void*) ||
                !remove_arg->HasAnyPropertyFlags(U::CPF_Parm) ||
                remove_arg->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm)) return false;
            soft_key = static_cast<const U::UObject*>(actor);
            return true;
        }

        U::UFunction* method(const U::TCHAR* name, int params, int bytes)
        {
            auto* fn = actor->GetClassPrivate()->GetFunctionByNameInChain(U::FName{name, U::FNAME_Find});
            return fn && fn->GetOuterPrivate() == actor->GetClassPrivate() && !fn->GetReturnProperty() &&
                fn->GetNumParms() == params && fn->GetParmsSize() == bytes &&
                !fn->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static) ? fn : nullptr;
        }

        bool current() const
        {
            return live(world) && live(level) && live(instance) && live(save) && authority(actor, world) &&
                actor->GetOuterPrivate() == level && reflect::object_field(actor, STR("Save")) == save &&
                reflect::object_field(actor, STR("GameInstance")) == instance &&
                reflect::object_field(instance, STR("SaveSlot_Ref")) == save;
        }

        U::FScriptMap* fruits() const { return live_property->ContainerPtrToValuePtr<U::FScriptMap>(actor); }
        void* runtime_data() const { return data->ContainerPtrToValuePtr<void>(actor); }
        U::FScriptArrayHelper saved_children() const { return {children, children->ContainerPtrToValuePtr<void>(runtime_data())}; }

        void* saved_data() const
        {
            auto* rows = save_property->ContainerPtrToValuePtr<U::FScriptMap>(save);
            return extent(rows, save_limit, save_limit + 512) ?
                rows->FindValue(&soft_key, save_layout,
                    [&](const void* key) { return patch_key->GetValueTypeHash(key); },
                    [&](const void* a, const void* b) { return patch_key->Identical(a, b); }) : nullptr;
        }

        bool mirrored() const
        {
            auto* saved = saved_data();
            return saved && data->Identical(runtime_data(), saved);
        }

        bool child(U::AActor* fruit) const
        {
            return live(fruit) && fruit->IsA(item) && !fruit->HasAnyFlags(U::RF_WasLoaded) &&
                (fruit->GetOuterPrivate() == level || fruit->GetOuterPrivate() ==
                    reflect::object_field(world, STR("PersistentLevel"))) && authority(fruit, world);
        }

        std::pair<int, int> counts(const Guid& id) const
        {
            auto* rows = fruits();
            auto stored = saved_children();
            if (!extent(rows, fruit_limit, sparse_limit) || stored.Num() < 0 || stored.Num() > fruit_limit)
                return {-1, -1};
            int alive{}, persisted{};
            for (int i = 0; i < rows->GetMaxIndex(); ++i)
                if (rows->IsValidIndex(i) && *guid->ContainerPtrToValuePtr<Guid>(rows->GetData(i, live_layout)) == id)
                    ++alive;
            for (int i = 0; i < stored.Num(); ++i)
                if (*child_guid->ContainerPtrToValuePtr<Guid>(stored.GetRawPtr(i)) == id) ++persisted;
            return {alive, persisted};
        }
    };

    Guid new_guid(U::UScriptStruct* type)
    {
        auto* library = find(STR("/Script/Engine.Default__KismetGuidLibrary"));
        auto* generate = find<U::UFunction>(STR("/Script/Engine.KismetGuidLibrary:NewGuid"));
        auto* output = generate ? U::CastField<U::FStructProperty>(generate->GetReturnProperty()) : nullptr;
        if (!reflect::valid(library) || !library->HasAnyFlags(U::RF_ClassDefaultObject) || !output ||
            generate->GetOuterPrivate() != library->GetClassPrivate() ||
            !generate->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) || generate->GetNumParms() != 1 ||
            generate->GetParmsSize() != sizeof(Guid) || output->GetSize() != sizeof(Guid) ||
            output->GetOffset_Internal() || output->GetStruct().Get() != type) return {};
        Guid id{};
        library->ProcessEvent(generate, id.data());
        return id;
    }

    bool assign_ids(Patch& patch)
    {
        auto* map = patch.fruits();
        auto saved = patch.saved_children();
        if (saved.Num() < 0 || saved.Num() > fruit_limit) return false;
        struct Entry { Guid *live{}, *saved{}; Guid id{}; };
        std::vector<Entry> edits;
        for (int i = 0; i < map->GetMaxIndex(); ++i)
        {
            if (!map->IsValidIndex(i)) continue;
            auto* row = map->GetData(i, patch.live_layout);
            auto* value = patch.guid->ContainerPtrToValuePtr<Guid>(row);
            if (*value != Guid{}) continue;
            auto* fruit = U::Cast<U::AActor>(read(patch.actor_key, row));
            if (!patch.child(fruit)) return false;
            const auto point = location(fruit);
            Guid* matched{};
            for (int slot = 0; slot < saved.Num(); ++slot)
            {
                auto* entry = saved.GetRawPtr(slot);
                auto* id = patch.child_guid->ContainerPtrToValuePtr<Guid>(entry);
                const auto* kind = patch.child_class->ContainerPtrToValuePtr<U::FSoftObjectPtr>(entry);
                const auto* pose = patch.transform->ContainerPtrToValuePtr<U::FTransform_As500Plus>(entry);
                if (*id != Guid{} || kind->Get() != fruit->GetClassPrivate() ||
                    !(distance(point, {pose->Translation.X, pose->Translation.Y, pose->Translation.Z}) <= .05*.05)) continue;
                if (matched || std::ranges::any_of(edits, [id](const Entry& edit) { return edit.saved == id; })) return false;
                matched = id;
            }
            if (!matched) return false;
            const auto id = new_guid(patch.guid->GetStruct().Get());
            if (id == Guid{} || patch.counts(id) != std::pair{0, 0} ||
                std::ranges::any_of(edits, [&](const Entry& edit) { return edit.id == id; })) return false;
            edits.push_back({value, matched, id});
        }
        if (edits.empty()) return true;
        if (!patch.mirrored()) return false;
        // Growth emits blank IDs. Pair both copies before SavePatch copies
        // the stock patch into the campaign's in-memory Mushrooms map.
        for (const auto& edit : edits) *edit.live = *edit.saved = edit.id;
        patch.actor->ProcessEvent(patch.save_patch, nullptr);
        if (patch.current() && patch.mirrored() && std::ranges::all_of(edits, [&](const Entry& edit) {
                return patch.counts(edit.id) == std::pair{1, 1};
            })) return true;
        if (patch.current())
        {
            for (const auto& edit : edits) *edit.live = *edit.saved = Guid{};
            patch.actor->ProcessEvent(patch.save_patch, nullptr);
        }
        return false;
    }

    struct Fruit
    {
        U::FWeakObjectPtr actor;
        Guid id{};
        Point point{};
        std::string line;
    };

    struct Site
    {
        U::FWeakObjectPtr actor;
        std::string path;
        Point point{};
        double radius{};
        std::vector<Fruit> fruits;
    };

    struct Visit
    {
        U::FWeakObjectPtr world, save;
        std::string map;
        std::vector<Site> sites;
        std::vector<U::FWeakObjectPtr> pending;
        std::size_t cursor{};
        Clock::time_point next_scan{}, discover_after{};
        int census_attempts{};
    } visit;

    bool path(std::string_view name, std::string_view map, std::string_view type)
    {
        const auto separator = name.find('|');
        const auto actor = separator == name.npos ? name : name.substr(separator + 1);
        return actor.size() <= 256 && silverfish::world_path::named_level_actor(name, map, type);
    }

    std::string actor_source(U::AActor* actor, U::UWorld* world, std::string_view map, std::string_view name)
    {
        if (actor->GetLevel() == reflect::object_field(world, STR("PersistentLevel"))) return std::string{name};
        return std::format("{}|{}", map, name);
    }

    double nearest(const census::Snapshot& host, const Point& point)
    {
        double best = std::numeric_limits<double>::infinity();
        for (const auto& seat : host.pawns)
            best = std::min(best, distance({seat.x, seat.y, seat.z}, point));
        return best;
    }

    void add_site(U::AActor* actor, const census::Snapshot& host)
    {
        if (!reflect::exact(actor, patch_type) || !actor->HasAnyFlags(U::RF_WasLoaded) ||
            !authority(actor, host.world)) return;
        auto name = actor_source(actor, host.world, host.map, RC::to_utf8_string(actor->GetPathName()));
        if (!path(name, host.map, patch_name)) return;
        auto* radius_field = field<U::FFloatProperty>(actor->GetClassPrivate(), STR("SphereRadius"));
        const double radius = radius_field ? radius_field->GetPropertyValueInContainer(actor) : 0.;
        if (!std::isfinite(radius) || radius < 0. || radius > 6000.) return;
        const auto existing = std::ranges::find(visit.sites, name, &Site::path);
        if (existing != visit.sites.end())
        {
            if (existing->actor.Get() != actor)
                *existing = Site{actor, std::move(name), location(actor), radius};
        }
        else if (visit.sites.size() < patch_limit)
            visit.sites.push_back({actor, std::move(name), location(actor), radius});
    }

    void census_sites(const census::Snapshot& host)
    {
        auto* type = find<U::UClass>(patch_type);
        if (!type) return;
        std::vector<U::AActor*> actors;
        U::UGameplayStatics::GetAllActorsOfClass(host.world, type, actors);
        if (actors.size() > patch_limit) return;
        for (auto* actor : actors) add_site(actor, host);
        std::ranges::sort(visit.sites, {}, [&](const Site& site) { return nearest(host, site.point); });
    }

    void sample(Site& site, const census::Snapshot& host, U::UObject* save)
    {
        const double maximum = sample_radius + site.radius;
        Patch patch;
        auto* actor = U::Cast<U::AActor>(site.actor.Get());
        if (nearest(host, site.point) > maximum*maximum || !patch.bind(actor, host.world, save) ||
            !patch.mirrored() || !assign_ids(patch))
        {
            site.fruits.clear();
            return;
        }
        std::vector<Fruit> current;
        auto* rows = patch.fruits();
        current.reserve(static_cast<std::size_t>(rows->Num()));
        for (int i = 0; i < rows->GetMaxIndex(); ++i)
        {
            if (!rows->IsValidIndex(i)) continue;
            auto* row = rows->GetData(i, patch.live_layout);
            auto* fruit = U::Cast<U::AActor>(read(patch.actor_key, row));
            const auto id = *patch.guid->ContainerPtrToValuePtr<Guid>(row);
            if (id == Guid{} || !patch.child(fruit)) continue;
            const auto at = location(fruit);
            if (!(nearest(host, at) <= sample_radius*sample_radius)) continue;
            const auto prior = std::ranges::find(site.fruits, id, &Fruit::id);
            if (prior != site.fruits.end() && prior->actor.Get() == fruit && prior->point == at)
            {
                current.push_back(std::move(*prior));
                continue;
            }
            const auto kind = RC::to_utf8_string(fruit->GetClassPrivate()->GetPathName());
            const auto name = RC::to_utf8_string(fruit->GetPathName());
            auto* ammo = reflect::member<U::FIntProperty>(fruit, STR("Ammo"));
            if (!ammo || !silverfish::content_paths::item_class(std::string_view{kind}) ||
                !path(actor_source(fruit, host.world, host.map, name), host.map,
                      std::string_view{kind}.substr(kind.find('.') + 1)) ||
                patch.counts(id) != std::pair{1, 1}) continue;
            const auto rotation = fruit->K2_GetActorRotation();
            auto scale = fruit->GetActorScale3D();
            current.push_back({fruit, id, at, std::format(
                "native-mushroom\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                host.map, site.path, print_guid(id), name, kind, ammo->GetPropertyValueInContainer(fruit),
                at[0], at[1], at[2], rotation.GetPitch(), rotation.GetYaw(), rotation.GetRoll(),
                scale.GetX(), scale.GetY(), scale.GetZ())});
        }
        site.fruits = std::move(current);
    }
}

void mushrooms::append_host(std::string& frame, const census::Snapshot& host)
{
    if (!U::IsInGameThreadRaw() || !live(host.world) || !live(host.driver) || host.server_connection ||
        host.pawns.empty() || host.pawns.front().guest_slot || host.map.empty()) return;
    auto* save = host.pawns.front().save;
    auto* instance = reflect::object_field(host.world, STR("OwningGameInstance"));
    if (!reflect::exact(save, save_type) || reflect::object_field(instance, STR("SaveSlot_Ref")) != save)
        return;
    if (visit.world.Get() != host.world || visit.save.Get() != save || visit.map != host.map)
    {
        visit = {};
        visit.world = host.world;
        visit.save = save;
        visit.map = host.map;
    }
    const auto now = Clock::now();
    // Let the loaded world produce its authored patches before the initial census.
    if (visit.sites.empty() && visit.census_attempts < 3 && now >= visit.discover_after)
    {
        census_sites(host);
        ++visit.census_attempts;
        visit.discover_after = now + std::chrono::seconds{2};
    }
    if (now >= visit.next_scan)
    {
        const auto deadline = now + std::chrono::milliseconds{2};
        if (!visit.cursor)
            std::erase_if(visit.sites, [](const Site& site) { return !site.actor.Get(); });
        for (int i = 0; i < 8 && !visit.pending.empty() && Clock::now() < deadline; ++i)
        {
            const auto candidate = visit.pending.back();
            visit.pending.pop_back();
            if (auto* patch = U::Cast<U::AActor>(candidate.Get())) add_site(patch, host);
        }
        for (int i = 0; i < 8 && visit.cursor < visit.sites.size(); ++i)
        {
            sample(visit.sites[visit.cursor++], host, save);
            if (Clock::now() >= deadline) break;
        }
        if (visit.cursor == visit.sites.size())
        {
            visit.cursor = 0;
            visit.next_scan = now + std::chrono::milliseconds{300};
        }
    }
    frame.append("native-mushroom-capability\t1\n");
    std::array<std::pair<double, const Fruit*>, fruit_limit> nearest_rows{};
    std::size_t count{};
    for (const auto& site : visit.sites)
    {
        if (site.fruits.empty()) continue;
        auto* patch = U::Cast<U::AActor>(site.actor.Get());
        if (!live(patch) || (site.path.contains('|') && !silverfish::native_zone::loaded_actor_level(patch, host.world)))
            continue;
        for (const auto& fruit : site.fruits)
        {
            if (!live(fruit.actor.Get())) continue;
            const double gap = nearest(host, fruit.point);
            if (gap > sample_radius*sample_radius) continue;
            if (count < nearest_rows.size()) nearest_rows[count++] = {gap, &fruit};
            else
            {
                auto farthest = std::ranges::max_element(nearest_rows, {}, [](const auto& row) { return row.first; });
                if (gap < farthest->first) *farthest = {gap, &fruit};
            }
        }
    }
    for (const auto& [gap, fruit] : std::span{nearest_rows}.first(count)) frame.append(fruit->line);
}

void mushrooms::observe_patch(U::AActor* patch)
{
    if (!U::IsInGameThreadRaw() || !visit.world.Get() || !live(patch) || visit.pending.size() >= patch_limit) return;
    if (std::ranges::any_of(visit.sites, [patch](const auto& site) { return site.actor.Get() == patch; })) return;
    if (std::ranges::none_of(visit.pending, [patch](const auto& entry) { return entry.Get() == patch; }))
        visit.pending.emplace_back(patch);
}

escrow::ClaimResult mushrooms::claim(U::UWorld* world, U::UObject* pawn, U::UObject* save, U::UObject* canonical,
    std::string_view source, std::string_view class_path)
{
    constexpr std::string_view prefix{"mushroom:"};
    if (!U::IsInGameThreadRaw() || !source.starts_with(prefix))
        return {false, "native_mushroom_claim_scope_unavailable"};
    source.remove_prefix(prefix.size());
    const auto separator = source.find('#');
    if (separator == std::string_view::npos) return {false, "native_mushroom_source_unavailable"};
    const auto patch_path = source.substr(0, separator);
    const auto id = parse_guid(source.substr(separator + 1));
    auto* picker = U::Cast<U::AActor>(pawn);
    if (id == Guid{} || !path(patch_path, visit.map, patch_name) || visit.world.Get() != world || visit.save.Get() != canonical ||
        !authority(picker, world) || reflect::flag(pawn, STR("Dead")) != false)
        return {false, "native_mushroom_claim_scope_unavailable"};
    auto site = std::ranges::find(visit.sites, patch_path, &Site::path);
    if (site == visit.sites.end()) return {false, "native_mushroom_source_unavailable"};
    const auto fruit = std::ranges::find(site->fruits, id, &Fruit::id);
    auto* actor = fruit == site->fruits.end() ? nullptr : U::Cast<U::AActor>(fruit->actor.Get());
    Patch patch;
    if (!patch.bind(U::Cast<U::AActor>(site->actor.Get()), world, canonical) || !patch.child(actor) ||
        patch.counts(id) != std::pair{1, 1} || !patch.mirrored() ||
        RC::to_utf8_string(actor->GetClassPrivate()->GetPathName()) != class_path)
        return {false, "native_mushroom_source_unavailable"};
    bool exact_source = false;
    auto* map = patch.fruits();
    for (int i = 0; i < map->GetMaxIndex(); ++i)
    {
        if (!map->IsValidIndex(i)) continue;
        auto* row = map->GetData(i, patch.live_layout);
        if (read(patch.actor_key, row) == actor && *patch.guid->ContainerPtrToValuePtr<Guid>(row) == id)
            exact_source = true;
    }
    if (!exact_source || !patch.remove_arg->GetPropertyClass().Get() ||
        !actor->IsA(patch.remove_arg->GetPropertyClass().Get()))
        return {false, "native_mushroom_source_unavailable"};
    if (!(distance(location(picker), location(actor)) <= claim_radius*claim_radius))
        return {false, "native_mushroom_claimant_out_of_reach_or_unavailable"};
    auto original = copy(patch.data, patch.runtime_data());
    auto original_map = copy(patch.live_property, patch.fruits());
    if (!original || !original_map) return {false, "native_mushroom_patch_snapshot_unavailable"};

    const auto settled = [&] { return patch.current() && patch.counts(id) == std::pair{0, 0} && patch.mirrored(); };
    auto result = escrow::claim_placed_stock_item(world, pawn, save, canonical, actor, {
        [&] {
            if (!patch.current() || !patch.child(actor)) return false;
            U::UObject* argument = actor;
            // Use the stock OnDestroyed removal while its source can still
            // be restored. Destroy the actor only after the grant commits.
            patch.actor->ProcessEvent(patch.remove, &argument);
            return settled();
        },
        settled,
        [&] {
            if (!patch.current() || !patch.child(actor)) return false;
            auto* destination = patch.saved_data();
            if (!destination) return false;
            patch.live_property->CopyCompleteValue(patch.fruits(), original_map.get());
            patch.data->CopyCompleteValue(patch.runtime_data(), original.get());
            patch.record->CopyCompleteValue(destination, original.get());
            return patch.mirrored() && patch.counts(id) == std::pair{1, 1} &&
                patch.live_property->Identical(patch.fruits(), original_map.get());
        }});
    if (result.accepted)
    {
        reflect::Call hide{actor, STR("/Script/Engine.Actor:SetActorHiddenInGame"), 1, 1};
        if (hide.set_bool(STR("bNewHidden"), 0, true)) hide.invoke(actor);
        reflect::Call disable{actor, STR("/Script/Engine.Actor:SetActorEnableCollision"), 1, 1};
        if (disable.set_bool(STR("bNewActorEnableCollision"), 0, false)) disable.invoke(actor);
        actor->K2_DestroyActor();
        site->fruits.erase(fruit);
    }
    return result;
}

void mushrooms::clear()
{
    if (U::IsInGameThreadRaw()) visit = {};
}
