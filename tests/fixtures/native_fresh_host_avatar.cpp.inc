// Private game-thread probe included by the local bridge's native title fixture.
namespace fresh_host_avatar
{
    namespace U = RC::Unreal;
    namespace reflection = silverfish::weather_reflection;
    namespace observation = silverfish::session_observation;
    using silverfish::native_save_scope::TitleResult;
    using Color = silverfish::resident_avatar_appearance::Color;
    using reflection::object_field;

    constexpr std::string_view dock = "/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P";
#ifdef SILVERFISH_TEST_CROSSROADS
    constexpr std::string_view fixture_map = "/Game/Classes/Maps/Maps_OverWorld/CrossRoads_P";
#else
    constexpr auto fixture_map = dock;
#endif
    constexpr auto stock_pawn = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto armor_path = STR("/Game/Classes/Armor_Items/Armor_Contractor.Armor_Contractor_C");
    constexpr auto pistol_path = STR("/Game/Classes/Weapons/Wep_RustyPistol.Wep_RustyPistol_C");
    constexpr auto color_type = STR("/Script/CoreUObject.LinearColor");
    constexpr Color eye_tint{0.125f, 0.375f, 0.625f, 1.f};

    TitleResult reject(std::string_view reason) { return {false, false, reason}; }

    U::UClass* stock_class(const U::TCHAR* path)
    {
        if (auto* type = reflection::find<U::UClass>(path)) return type;
        return U::Cast<U::UClass>(U::FSoftObjectPath{U::FString{path}}.TryLoad());
    }

    U::UObject* asset(U::UObject* owner, const U::TCHAR* name)
    {
        // The armor asset is read from a verified class default object.
        auto* property = reflection::valid(owner)
            ? reflection::field<U::FObjectProperty>(owner->GetClassPrivate(), name) : nullptr;
        auto* value = property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(owner)) : nullptr;
        return reflection::live(value) ? value : nullptr;
    }

    U::UFunction* stock_action(U::UObject* owner, const U::TCHAR* path, int count, std::size_t size)
    {
        auto* method = reflection::find<U::UFunction>(path);
        return reflection::live(method) && method->GetOuterPrivate() == owner->GetClassPrivate() &&
            method->GetNumParms() == count && method->GetParmsSize() == size && !method->GetReturnProperty() &&
            !method->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net | U::FUNC_Static) ? method : nullptr;
    }

    TitleResult receipt(std::string_view result, int id, U::UObject* head, U::UObject* plumage, U::UObject* body,
                        U::UObject* held, bool mutated)
    {
        const auto path = [](U::UObject* value) { return value ? RC::to_utf8_string(value->GetPathName()) : std::string{"-"}; };
        // The bridge immediately copies this message into the status receipt on the game thread.
        static std::string message;
        message = std::string{result} + '|' + std::to_string(id) + '|' + path(head) + '|' + path(plumage) + '|' +
            path(body) + '|' + path(held);
        return {true, mutated, message};
    }

    TitleResult prepare(U::UWorld* world, std::string_view scope)
    {
        const auto host = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
        if (!host || host->scope != scope || host->creator_working_slot.empty() || !host->generation.empty() ||
            host->phase != observation::Phase::hosting || !host->connection || host->connection->pawns.empty())
            return reject("fresh_avatar_host_creator_scope_unavailable");
        const auto& local = host->connection->pawns.front();
        auto* pawn = local.actor;
        auto* save = local.save;
        auto* instance = object_field(world, STR("OwningGameInstance"));
        auto* state = object_field(pawn, STR("PlayerState"));
        auto* player_id = reflection::member<U::FIntProperty>(state, STR("PlayerId"));
        if (!reflection::exact(pawn, stock_pawn) || !reflection::live_actor(pawn, world) ||
            reflection::flag(pawn, STR("Dead")) != false || !player_id ||
            !reflection::exact(save, STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C")) ||
            object_field(pawn, STR("Save")) != save || object_field(instance, STR("SaveSlot_Ref")) != save)
            return reject("fresh_avatar_host_pawn_unavailable");

        auto* character = reflection::member<U::FStructProperty>(save, STR("Character"));
        auto* look_type = character ? character->GetStruct().Get() : nullptr;
        auto* head = reflection::field<U::FObjectProperty>(look_type, STR("Mesh_Head_60_630BB776410363C64BE2C89A3F72B1C5"));
        auto* plumage = reflection::field<U::FObjectProperty>(look_type, STR("Mesh_Plumage_80_4B6C3DD94D27DEC901D6829472D5F546"));
        auto* eyes = reflection::field<U::FStructProperty>(look_type, STR("Color_Eyes_55_02AD749F4DFCA95AC2AF72B4F045099B"));
        if (!look_type || look_type != reflection::find<U::UScriptStruct>(
            STR("/Game/Classes/Libraries/Structs/PlayerCharacter_Struct.PlayerCharacter_Struct")) || !head || !plumage ||
            !eyes || eyes->GetStruct().Get() != reflection::find<U::UScriptStruct>(color_type) || eyes->GetSize() != sizeof(Color))
            return reject("fresh_avatar_host_phenotype_schema_unavailable");
        auto* look = character->ContainerPtrToValuePtr<void>(save);
        auto* face = head->GetObjectPropertyValue(head->ContainerPtrToValuePtr<void>(look));
        auto* plume = plumage->GetObjectPropertyValue(plumage->ContainerPtrToValuePtr<void>(look));
        if (!reflection::live(face) || (plume && !reflection::live(plume)))
            return reject("fresh_avatar_host_phenotype_unavailable");

        auto* armor_type = stock_class(armor_path);
        auto* pistol_type = stock_class(pistol_path);
        auto* armor_defaults = armor_type ? armor_type->GetClassDefaultObject().Get() : nullptr;
        auto* pistol_defaults = pistol_type ? pistol_type->GetClassDefaultObject().Get() : nullptr;
        auto* armor_mesh = asset(armor_defaults, STR("SkeliMesh"));
        if (!armor_mesh || !reflection::valid(pistol_defaults) || !pistol_defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            !armor_defaults->HasAnyFlags(U::RF_ClassDefaultObject) || armor_defaults->GetClassPrivate() != armor_type ||
            pistol_defaults->GetClassPrivate() != pistol_type) return reject("fresh_avatar_host_gear_assets_unavailable");

        auto* equipment = reflection::member<U::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* armor = reflection::member<U::FStructProperty>(save, STR("PlayerArmor"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        auto* row_type = row ? row->GetStruct().Get() : nullptr;
        auto* item = reflection::field<U::FClassProperty>(row_type, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
        auto* guid = reflection::field<U::FStructProperty>(row_type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* ammo = reflection::field<U::FIntProperty>(row_type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        auto* selection = reflection::member<U::FIntProperty>(save, STR("PlayerEquipIndex"));
        if (!row_type || row_type != reflection::find<U::UScriptStruct>(
            STR("/Game/Classes/Libraries/Structs/InventoryItem_Struct.InventoryItem_Struct")) || !armor ||
            armor->GetStruct().Get() != row_type || !item || !guid || !ammo || !selection ||
            guid->GetStruct().Get() != reflection::find<U::UScriptStruct>(STR("/Script/CoreUObject.Guid")) || guid->GetSize() != 16)
            return reject("fresh_avatar_host_gear_schema_unavailable");
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 2 || slots.Num() > 16) return reject("fresh_avatar_host_sidearm_slot_unavailable");

        const auto row_class = [item](const void* value) {
            return item->GetObjectPropertyValue(item->ContainerPtrToValuePtr<void>(value));
        };
        const auto release = [row](void* value) { row->DestroyAndFreeValue(value); };
        using ItemValue = std::unique_ptr<void, decltype(release)>;
        const auto seeded = [&](U::UObject* defaults, int rounds, std::uint32_t identity) {
            ItemValue value(row->AllocateAndInitializeValue(), release);
            if (value && silverfish::loot_escrow::convert_stock_item(pawn, defaults, value.get()) &&
                row_class(value.get()) == defaults->GetClassPrivate())
            {
                const std::array<std::uint32_t, 4> words{0x58cbd23e, 0x49dfa1b7, 0xad0a9432, identity};
                std::memcpy(guid->ContainerPtrToValuePtr<void>(value.get()), words.data(), sizeof(words));
                ammo->SetPropertyValueInContainer(value.get(), rounds);
            }
            else value.reset();
            return value;
        };

        auto* update = stock_action(instance, STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:UpdateArmor"), 0, 0);
        auto* equip = stock_action(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem"), 2, 5);
        if (!equip) equip = stock_action(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem"), 2, 8);
        auto* index = reflection::field<U::FIntProperty>(equip, STR("Index"));
        auto* previous = reflection::field<U::FBoolProperty>(equip, STR("Prev"));
        if (!update || !index || !previous || index->GetOffset_Internal() != 0 || previous->GetOffset_Internal() != 4 ||
            !index->HasAnyPropertyFlags(U::CPF_Parm) || !previous->HasAnyPropertyFlags(U::CPF_Parm))
            return reject("fresh_avatar_host_stock_equip_unavailable");

        const auto armor_sample = seeded(armor_defaults, 0, 0x6af21801);
        const auto pistol_sample = seeded(pistol_defaults, 4, 0x6af21802);
        if (!armor_sample) return reject("fresh_avatar_host_armor_seed_unavailable");
        if (!pistol_sample) return reject("fresh_avatar_host_pistol_seed_unavailable");
        if (object_field(pawn, STR("Save")) != save) return reject("fresh_avatar_host_gear_owner_changed");
        auto* worn = armor->ContainerPtrToValuePtr<void>(save);
        if (row_class(worn) != armor_type)
        {
            row->CopyCompleteValue(worn, armor_sample.get());
            instance->ProcessEvent(update, nullptr);
        }
        std::memcpy(eyes->ContainerPtrToValuePtr<void>(look), eye_tint.data(), sizeof(eye_tint));
        auto* sidearm = slots.GetRawPtr(1);
        if (row_class(sidearm) != pistol_type) row->CopyCompleteValue(sidearm, pistol_sample.get());
        if (!reflection::exact(object_field(pawn, STR("EquipedItem")), pistol_path))
        {
            alignas(8) std::array<std::byte, 8> arguments{};
            index->SetPropertyValueInContainer(arguments.data(), 1);
            previous->SetPropertyValueInContainer(arguments.data(), false);
            pawn->ProcessEvent(equip, arguments.data());
        }
        auto* held = object_field(pawn, STR("EquipedItem"));
        if (object_field(pawn, STR("Save")) != save) return {false, true, "fresh_avatar_host_gear_owner_changed"};
        if (row_class(worn) != armor_type) return {false, true, "fresh_avatar_host_armor_slot_pending"};
        if (selection->GetPropertyValueInContainer(save) != 1)
            return {false, true, "fresh_avatar_host_sidearm_slot_pending"};
        if (!reflection::exact(held, pistol_path) || !reflection::live_actor(held, world))
            return {false, true, "fresh_avatar_host_pistol_actor_pending"};
        if (object_field(held, STR("User")) != pawn && object_field(held, STR("Owner")) != pawn)
            return {false, true, "fresh_avatar_host_pistol_owner_pending"};
        auto* held_mesh = asset(object_field(held, STR("Wep_Skeli")), STR("SkinnedAsset"));
        if (!held_mesh) return {false, true, "fresh_avatar_host_pistol_mesh_pending"};

        return receipt("fresh-avatar-prepared", player_id->GetPropertyValueInContainer(state),
            face, plume, armor_mesh, held_mesh, true);
    }

    bool visible(U::UObject* component)
    {
        return reflection::flag(component, STR("bVisible")) == true &&
            reflection::flag(component, STR("bHiddenInGame")) == false &&
            reflection::flag(component, STR("bOnlyOwnerSee")) != true &&
            reflection::flag(component, STR("bOwnerNoSee")) != true;
    }

    bool attached(U::UObject* child, U::UObject* parent, const U::TCHAR* socket_name)
    {
        const U::FName socket{socket_name, U::FNAME_Find};
        auto* field = reflection::member<U::FNameProperty>(child, STR("AttachSocketName"));
        return !socket.IsNone() && field && object_field(child, STR("AttachParent")) == parent &&
            field->GetPropertyValueInContainer(child) == socket;
    }

    bool matches_eye_tint(U::UObject* material)
    {
        const U::FName name{STR("IrisColor"), U::FNAME_Find};
        reflection::Call query{material, STR("/Script/Engine.MaterialInstanceDynamic:K2_GetVectorParameterValue"), 2, 24};
        auto* value = query.param<U::FStructProperty>(STR("ReturnValue"), 8, sizeof(Color), true);
        if (name.IsNone() || !query.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !value || value->GetStruct().Get() != reflection::find<U::UScriptStruct>(color_type)) return false;
        query.copy_at(0, name);
        query.invoke(material);
        Color observed{};
        std::memcpy(observed.data(), query.data.data() + 8, sizeof(observed));
        return observed == eye_tint;
    }

    TitleResult view(U::UWorld* world, std::string_view scope, std::string_view player)
    {
        std::int32_t id{};
        const auto parsed = std::from_chars(player.data(), player.data() + player.size(), id);
        if (parsed.ec != std::errc{} || parsed.ptr != player.data() + player.size() || id < 0)
            return reject("fresh_avatar_guest_player_id_unavailable");
        const auto stock = observation::observe(world, observation::Seat::guest, fixture_map, false);
        const auto visit = stock ? silverfish::native_guest_join::ordinary_visit(*stock) : std::nullopt;
        if (!visit || visit->scope != scope || stock->pawns.empty()) return reject("fresh_avatar_guest_visit_unavailable");

        namespace avatar = silverfish::resident_avatar_view;
        const auto rig = avatar::components(world, id);
        if (!rig) return reject("fresh_avatar_guest_projection_pending");
        if (rig->pawn == stock->pawns.front().actor || !reflection::live_actor(rig->pawn, world))
            return reject("fresh_avatar_guest_wrong_observer_pawn");
        if (!rig->owns_body || visible(object_field(rig->pawn, STR("Mesh"))))
            return reject("fresh_avatar_guest_stock_body_replacement_pending");
        if (reflection::flag(rig->pawn, STR("bHidden")) != false || !visible(rig->body) || !visible(rig->head))
            return reject("fresh_avatar_guest_body_or_head_visibility_pending");
        if (rig->head->GetOuterPrivate() != rig->pawn || object_field(rig->head, STR("AttachParent")) != rig->head_pivot ||
            !attached(rig->head_pivot, rig->body, STR("Head"))) return reject("fresh_avatar_guest_head_attachment_pending");

        auto* body = asset(rig->body, STR("SkinnedAsset"));
        auto* face = asset(rig->head, STR("StaticMesh"));
        auto* plume_component = avatar::portrait_plumage(world, id);
        auto* plume = visible(plume_component) ? asset(plume_component, STR("StaticMesh")) : nullptr;
        if (!body || !face) return reject("fresh_avatar_guest_body_or_head_asset_pending");
        if (!rig->eye_material) return reject("fresh_avatar_guest_eye_material_pending");
        if (!matches_eye_tint(rig->eye_material)) return reject("fresh_avatar_guest_eye_tint_pending");

        auto* scene_type = reflection::find<U::UClass>(STR("/Script/Engine.SceneComponent"));
        auto* rig_type = reflection::find<U::UClass>(STR("/Script/Engine.SkeletalMeshComponent"));
        if (!scene_type || !rig_type) return reject("fresh_avatar_guest_component_schema_unavailable");
        const auto components = rig->pawn->K2_GetComponentsByClass(scene_type);
        if (components.Num() < 1 || components.Num() > 128) return reject("fresh_avatar_guest_component_count_unavailable");
        U::UObject* weapon{};
        for (auto* candidate : components)
            if (reflection::live(candidate) && candidate->GetOuterPrivate() == rig->pawn && candidate->IsA(rig_type) &&
                attached(candidate, rig->body, STR("Weapon_Socket01")) && asset(candidate, STR("SkinnedAsset")))
            {
                if (weapon) return reject("fresh_avatar_guest_duplicate_weapon_rig");
                weapon = candidate;
            }
        if (!weapon) return reject("fresh_avatar_guest_held_rig_pending");
        bool rendered = visible(weapon);
        for (auto* candidate : components)
        {
            if (rendered) break;
            if (!visible(candidate) || candidate->GetOuterPrivate() != rig->pawn ||
                (!asset(candidate, STR("StaticMesh")) && !asset(candidate, STR("SkinnedAsset")))) continue;
            auto* ancestor = object_field(candidate, STR("AttachParent"));
            for (int depth = 0; depth < 8 && reflection::live(ancestor) && ancestor->GetOuterPrivate() == rig->pawn;
                 ++depth, ancestor = object_field(ancestor, STR("AttachParent")))
                if (ancestor == weapon) { rendered = true; break; }
        }
        if (!rendered) return reject("fresh_avatar_guest_held_mesh_pending");
        review_video::face_peer(stock->pawns.front(), rig->pawn);
        return receipt("fresh-avatar-rendered", id, face, plume, body, asset(weapon, STR("SkinnedAsset")), false);
    }
#ifdef SILVERFISH_TEST_CROSSROADS
    constexpr auto encounter_path = STR("/Game/Classes/Weapons/Wep_BattleRifle_01.Wep_BattleRifle_01_C");
    constexpr int encounter_rounds = 16;
#else
    constexpr auto encounter_path = pistol_path;
    constexpr int encounter_rounds = 8;
#endif
    TitleResult encounter_slot(U::AActor* pawn, U::UObject* save, bool setup, bool host, int* rounds = nullptr, bool melee_slot = false,
        bool divergent_id = false)
    {
        auto* equipment = reflection::member<U::FArrayProperty>(save, STR("PlayerEquipment"));
        auto* row = equipment ? U::CastField<U::FStructProperty>(equipment->GetInner()) : nullptr;
        auto* type = row ? row->GetStruct().Get() : nullptr;
        auto* guid = reflection::field<U::FStructProperty>(type, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
        auto* ammo = reflection::field<U::FIntProperty>(type, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
        if (!type || !guid || !ammo || guid->GetSize() != 16) return reject("encounter_inventory_schema");
        U::FScriptArrayHelper slots(equipment, equipment->ContainerPtrToValuePtr<void>(save));
        if (slots.Num() < 2 || slots.Num() > 16) return reject("encounter_slot_unavailable");
        auto* slot = slots.GetRawPtr(melee_slot ? 0 : 1);
        std::array<std::uint32_t, 4> key{0x186ccc71, 0x14a04063, 0x818ac0e7, 0xf2bc6003};
        if (melee_slot) key = {0xebd502c9, 0x01224172, 0xb283c30a, 0xf740991e};
        // Real guest-created items need not share the detached host inventory key.
        if (divergent_id && host) key[0] ^= 0x10000000;
        if (setup)
        {
            auto* item = stock_class(melee_slot ?
                STR("/Game/Classes/Weapons/MeleeWeapons/MeleeWep_OldPipe.MeleeWep_OldPipe_C") : encounter_path);
            auto* defaults = item ? item->GetClassDefaultObject().Get() : nullptr;
            const auto release = [row](void* value) { row->DestroyAndFreeValue(value); };
            std::unique_ptr<void, decltype(release)> value(row->AllocateAndInitializeValue(), release);
            if (!value || !defaults || !silverfish::loot_escrow::convert_stock_item(pawn, defaults, value.get()))
                return reject("encounter_stock_item_unavailable");
            std::memcpy(guid->ContainerPtrToValuePtr<void>(value.get()), key.data(), sizeof(key));
            ammo->SetPropertyValueInContainer(value.get(), melee_slot ? 0 : encounter_rounds);
            row->CopyCompleteValue(slot, value.get());
            if (!host)
            {
                auto* equip = stock_action(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem"), 2, 5);
                if (!equip) equip = stock_action(pawn, STR("/Game/Classes/Player/Player_FP.Player_FP_C:Equip_NextItem"), 2, 8);
                auto* index = reflection::field<U::FIntProperty>(equip, STR("Index"));
                if (!index || index->GetOffset_Internal() != 0) return reject("encounter_equip_schema");
                alignas(8) std::array<std::byte, 8> arguments{};
                index->SetPropertyValueInContainer(arguments.data(), melee_slot ? 0 : 1);
                pawn->ProcessEvent(equip, arguments.data());
            }
            return {true, true, "encounter-prepared"};
        }
        if (std::memcmp(guid->ContainerPtrToValuePtr<void>(slot), key.data(), sizeof(key)))
            return reject("encounter_slot_changed");
        if (rounds) *rounds = ammo->GetPropertyValueInContainer(slot);
        return {true, false, "slot-ready"};
    }

#ifdef SILVERFISH_TEST_CROSSROADS
    #include "native_crossroads.cpp.inc"
#endif
    // Private solo guest only. Seed the same disposable item in both copies of
    // the guest inventory. Never write the target's health, state or location.
    TitleResult encounter(U::UWorld* world, std::string_view scope, std::string_view action)
    {
        namespace items = silverfish::native_guest_item;
        const bool setup = action == "fresh-avatar-fight-host" || action == "fresh-avatar-fight-guest";
        const bool host = action == "fresh-avatar-fight-host" || action == "fresh-avatar-fight-read-host";
        const bool press = action == "fresh-avatar-fight-input";
        if (!setup && !host && !press && action != "fresh-avatar-fight-read-guest")
            return reject("encounter_action_unavailable");
        U::AActor* pawn{};
        U::UObject* save{};
        const auto stock = observation::observe(world, host ? observation::Seat::host : observation::Seat::guest, dock, false);
        if (!stock || stock->pawns.empty()) return reject("encounter_scope_unavailable");
        if (host)
        {
            const auto session = silverfish::native_host_resume::observe_ordinary(world, std::nullopt);
            if (!session || session->scope != scope || !session->roster || !session->connection ||
                session->connection->pawns.empty()) return reject("encounter_host_unavailable");
            auto* original = session->connection->pawns.front().save;
            const auto peers = silverfish::native_host_guest_save::live_guests(*session->roster, original, scope);
            if (peers.size() != 1 || peers.front().save == original) return reject("encounter_peer_unavailable");
            pawn = peers.front().pawn;
            save = peers.front().save;
        }
        else
        {
            const auto visit = silverfish::native_guest_join::ordinary_visit(*stock);
            if (!visit || visit->scope != scope) return reject("encounter_guest_unavailable");
            pawn = stock->pawns.front().actor;
            save = visit->save;
        }
        if (!reflection::live_actor(pawn, world) || !reflection::live(save)) return reject("encounter_owner_unavailable");
        auto* worker = reflection::find<U::AActor>(STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.NPC_Survivor_Worker_C_2"));
        if (!reflection::live_actor(worker, world)) return reject("encounter_worker_unavailable");
        auto* health = reflection::member<U::FDoubleProperty>(worker, STR("Health"));
        const auto alive = reflection::flag(worker, STR("Alive"));
        if (!health || !alive) return reject("encounter_schema_unavailable");
        const double hp = health->GetPropertyValueInContainer(worker);
        if (!std::isfinite(hp)) return reject("encounter_health_unavailable");
        int rounds{};
        const auto prepared = encounter_slot(pawn, save, setup, host, &rounds);
        if (setup || prepared.message != "slot-ready") return prepared;
        static std::string result;
        if (press)
        {
            if (!*alive || hp <= 0) return reject("encounter_worker_down");
            auto* held = object_field(pawn, STR("EquipedItem"));
            if (!reflection::exact(held, pistol_path)) return reject("encounter_equip_pending");
            const auto identity = items::local_equipped_identity(pawn, held);
            if (identity.empty()) return reject("encounter_equipment_identity");
            const auto input = weapon_input::press_ordinary_fixture(pawn, save, identity, worker);
            if (!input.accepted) return reject(input.message);
            result = std::format("input|{}|{}|{}|{}", input.sequence, input.before, input.after, input.projectile_births);
        }
        else
        {
            result = std::format("worker|{}|{}|{}", *alive ? 1 : 0, hp, rounds);
            review_video::face_peer(stock->pawns.front(), worker, !*alive);
        }
        return {true, press, result};
    }

    // The stock targets are fixed to this disposable map. Never accept an
    // arbitrary actor, command, encounter outcome or Unreal function name.
#ifdef SILVERFISH_TEST_CAMPAIGN
    #include "native_campaign_route.cpp.inc"
#endif

    TitleResult dock_check(U::UWorld* world, std::string_view scope, std::string_view action)
    {
        namespace items = silverfish::native_guest_item;
        const bool host = action == "fresh-avatar-dock-host";
        const bool change = action == "fresh-avatar-dock-change";
        const bool restore = action == "fresh-avatar-dock-restore";
        if (!host && !change && !restore && action != "fresh-avatar-dock-guest")
            return reject("dock_action_unavailable");
        const auto stock = observation::observe(world, host ? observation::Seat::host : observation::Seat::guest, dock, false);
        if (!stock || stock->pawns.empty()) return reject("dock_pawn_unavailable");
        const auto visit = host ? std::nullopt : silverfish::native_guest_join::ordinary_visit(*stock);
        if (!host && (!visit || visit->scope != scope)) return reject("dock_visit_unavailable");
        const auto& local = stock->pawns.front();
        // A health-free census deliberately omits the save. A read-only probe
        // must never clear the resident cache by entering with a different save.
        const door::Seat seat{world, stock->driver, stock->server_connection, stock->controller,
            local.actor, host ? object_field(local.actor, STR("Save")) : visit->save};
        if (!door::qualified_seat(seat)) return reject("dock_seat_unavailable");
        auto* radio = reflection::find<U::AActor>(STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.Prop_Radio01_C_3"));
        auto* circuit = reflection::find<U::AActor>(STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.CircutBox_BP_C_1"));
        auto* worker = reflection::find<U::AActor>(STR("/Game/Classes/Maps/Maps_Dungeons/Tut_Dock_P.Tut_Dock_P:PersistentLevel.NPC_Survivor_Worker_C_2"));
        const auto sample = [&](U::AActor* device, bool desired, std::uint64_t serial) -> std::string {
            if (!reflection::live_actor(device, world)) return "absent";
            const auto name = RC::to_utf8_string(device->GetFullName());
            if (change || restore)
            {
                auto* box = object_field(device, STR("Box"));
                if (!reflection::live(box) || box->GetOuterPrivate() != device) return "missing-box";
                door_input::ResidentPress press{};
                press.sequence = serial + (restore ? 2 : 0);
                press.pawn = seat.pawn;
                press.component = box;
                press.desired_power = desired;
                std::string board, shop;
                publish_resident_stock_presses(seat, *stock, *visit, board, shop, &press);
            }
            const auto current = power::read(seat, name);
            return !current ? "unreadable" : current->powered ? "on" : "off";
        };
        const auto first = sample(radio, change, 501);
        const auto second = sample(circuit, restore, 502);
        std::string identity{"absent"}, health{"unknown"};
        bool resolved{};
        if (reflection::live_actor(worker, world))
        {
            identity = items::shared_contact_identity(worker);
            resolved = host && !identity.empty() && items::shared_npc_target(identity, world) == worker;
            if (const auto alive = reflection::flag(worker, STR("Alive")))
                health = *alive ? "alive" : "dead";
        }
        if (!change && !restore && reflection::live_actor(radio, world))
            review_video::face_peer(local, radio);
        static std::string result;
        result = "dock|" + first + "|" + second + "|" + identity + "|" + health + (resolved ? "|1" : "|0");
        return {true, change || restore, result};
    }

}

silverfish::native_save_scope::TitleResult stock_fresh_host_avatar_fixture(
    RC::Unreal::UWorld* world, std::string_view scope, std::string_view action)
{
    using namespace fresh_host_avatar;
    if (!RC::Unreal::IsInGameThreadRaw() || !world || silverfish::native_save_scope::selected_id() != scope)
        return reject("fresh_avatar_fixture_scope_unavailable");
#ifdef SILVERFISH_TEST_CAMPAIGN
    constexpr std::string_view route = "fresh-avatar-cr-";
    if (action.starts_with(route)) return campaign_route::run(world, scope, action.substr(route.size()));
#endif
    if (observation::world_package(world) != fixture_map) return reject("fresh_avatar_fixture_scope_unavailable");
#ifdef SILVERFISH_TEST_CROSSROADS
    constexpr std::string_view prefix = "fresh-avatar-cr-";
    if (action.starts_with(prefix)) return crossroads_check(world, scope, action.substr(prefix.size()));
#endif
    if (action.starts_with("fresh-avatar-fight-")) return encounter(world, scope, action);
    if (action.starts_with("fresh-avatar-dock-")) return dock_check(world, scope, action);
    if (action == "fresh-avatar-prepare") return prepare(world, scope);
    constexpr std::string_view view_action = "fresh-avatar-view@";
    if (action.starts_with(view_action) && action.size() > view_action.size()) return view(world, scope, action.substr(view_action.size()));
    return reject("fresh_avatar_fixture_action_unavailable");
}
