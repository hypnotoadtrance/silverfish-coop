// Private pair only. Seed two host cards, then use the stock drop action
// and the same Nearby input queue used by the guest inventory screen.
TitleResult ammo_handoff(const door::Seat& seat, U::AActor* collector, U::UObject* guest_save,
                         bool host, std::string_view action)
{
    namespace drops = silverfish::native_guest_drop_projection;
    static std::array<U::FWeakObjectPtr, 2> bodies;
    static std::string message;
    constexpr auto inventory = STR("/Game/Classes/GUI/New/InventoryScreen.InventoryScreen_C");
    auto* type = stock_class(STR("/Game/Classes/Items/Ammo_Pistol_BP.Ammo_Pistol_BP_C"));
    auto* pack = reflection::member<U::FArrayProperty>(seat.save, STR("PlayerBackpack"));
    auto* row = pack ? U::CastField<U::FStructProperty>(pack->GetInner()) : nullptr;
    auto* schema = row ? row->GetStruct().Get() : nullptr;
    auto* klass = reflection::field<U::FClassProperty>(schema, STR("Item_Class_3_2813641E42AA35FC0693029E4EE49F81"));
    auto* guid = reflection::field<U::FStructProperty>(schema, STR("GUID_27_E1095FFF4FE869D46C601BAD3A1A0F9A"));
    auto* ammo = reflection::field<U::FIntProperty>(schema, STR("Ammo_6_4B455DAC4579E0B5AA2B1794FFE3E788"));
    if (!type || !schema || !klass || !ammo || !guid || guid->GetSize() != 16 ||
        reflection::member<U::FArrayProperty>(guest_save, STR("PlayerBackpack")) != pack)
        return reject("ammo_backpack_schema");
    const auto matches = [&](const void* value) {
        return klass->GetObjectPropertyValue(klass->ContainerPtrToValuePtr<void>(value)) == type;
    };
    if (action == "ammo-read")
    {
        const auto reserve = [&](U::UObject* save) {
            U::FScriptArrayHelper rows(pack, pack->ContainerPtrToValuePtr<void>(save));
            int total = 0, count = 0;
            for (int i = 0; i < rows.Num(); ++i)
                if (matches(rows.GetRawPtr(i))) { ++count; total += ammo->GetPropertyValueInContainer(rows.GetRawPtr(i)); }
            return std::format("{}|{}", total, count);
        };
        int active = 0;
        for (auto& body : bodies)
            if (auto* actor = U::Cast<U::AActor>(body.Get()); reflection::live_actor(actor, seat.world) &&
                (actor->GetActorEnableCollision() || reflection::flag(actor, STR("bHidden")) != true)) ++active;
        message = std::format("{}|{}|{}", reserve(guest_save), reserve(seat.save), active);
        return {true, false, message};
    }
    if (action == "ammo-approach")
    {
        if (!host)
        {
            std::vector<U::UObject*> found;
            U::UObjectGlobals::ForEachUObject([&](U::UObject* value, int, int) {
                if (reflection::live(value) && value->GetClassPrivate() == type &&
                    reflection::live_actor(value, seat.world) && drops::nearby_ammo_count(value, collector) == 9)
                    found.push_back(value);
                return RC::LoopAction::Continue;
            });
            if (found.size() != 2) return {true, false, "pending"};
            bodies[0] = found[0];
            bodies[1] = found[1];
        }
        if (!bodies[0].Get() || !bodies[1].Get() || bodies[0].Get() == bodies[1].Get()) return reject("ammo_birth_missing");
        const auto a = static_cast<U::AActor*>(bodies[0].Get())->K2_GetActorLocation();
        const auto b = static_cast<U::AActor*>(bodies[1].Get())->K2_GetActorLocation();
        for (int i = 0; i < 8; ++i)
            if (collector->K2_TeleportTo({(a.X()+b.X())*.5 + 65.*std::cos(i*.7853981634),
                                          (a.Y()+b.Y())*.5 + 65.*std::sin(i*.7853981634), (a.Z()+b.Z())*.5 + 95.},
                                         collector->K2_GetActorRotation())) return {true, true, "positioned"};
        return reject("ammo_approach_failed");
    }
    if (!host)
    {
        if (action != "ammo-first" && action != "ammo-second") return reject("ammo_unknown_input");
        auto* actor = bodies[action == "ammo-second"].Get();
        if (!actor || drops::nearby_ammo_count(actor, collector) != 9 || !drops::queue_nearby_pickup(actor, collector))
            return reject("ammo_pickup_unavailable");
        message = RC::to_utf8_string(actor->GetName());
        return {true, true, message};
    }
    const auto objects = [](U::UObject* owner, const U::TCHAR* name) {
        std::vector<U::UObject*> values;
        auto* array = reflection::member<U::FArrayProperty>(owner, name);
        auto* inner = array ? U::CastField<U::FObjectProperty>(array->GetInner()) : nullptr;
        if (inner)
        {
            U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(owner));
            for (int i = 0; i < rows.Num(); ++i) values.push_back(inner->GetObjectPropertyValue(rows.GetRawPtr(i)));
        }
        return values;
    };
    const auto stack = objects(seat.controller, STR("MenuStack"));
    constexpr std::array<std::uint32_t, 4> first{0xace0130b, 0x4490e4cd, 0xa25177ad, 1};
    auto key = first;
    if (action == "ammo-open" && stack.empty())
    {
        auto* fn = stock_action(seat.controller, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:OpenMenu"), 2, 16);
        auto* screen = stock_class(inventory);
        auto* defaults = type->GetClassDefaultObject().Get();
        const auto release = [row](void* value) { row->DestroyAndFreeValue(value); };
        const std::unique_ptr<void, decltype(release)> value(row->AllocateAndInitializeValue(), release);
        if (!fn || !screen || !value || !reflection::valid(defaults) || !defaults->HasAnyFlags(U::RF_ClassDefaultObject) ||
            !silverfish::loot_escrow::convert_stock_item(static_cast<U::AActor*>(seat.pawn), defaults, value.get()) ||
            !matches(value.get()) || ammo->GetPropertyValueInContainer(value.get()) != 9) return reject("ammo_seed_failed");
        U::FScriptArrayHelper rows(pack, pack->ContainerPtrToValuePtr<void>(seat.save));
        for (; key.back() <= 2; ++key.back())
        {
            std::memcpy(guid->ContainerPtrToValuePtr<void>(value.get()), key.data(), sizeof(key));
            row->CopyCompleteValue(rows.GetRawPtr(rows.AddValue()), value.get());
        }
        std::array<U::UObject*, 2> args{screen, nullptr};
        seat.controller->ProcessEvent(fn, args.data());
        return {true, true, "opened"};
    }
    if (action == "ammo-close" && stack.empty()) return {true, false, "closed"};
    if (stack.size() != 1 || !reflection::exact(stack.front(), inventory)) return reject("ammo_inventory_missing");
    if (action == "ammo-close")
    {
        auto* fn = stock_action(seat.controller, STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C:CloseMenu"), 1, 1);
        if (!fn) return reject("ammo_close_schema");
        bool ok{};
        seat.controller->ProcessEvent(fn, &ok);
        return {true, true, ok ? "closed" : "busy"};
    }
    if (action != "ammo-first" && action != "ammo-second") return reject("ammo_unknown_drop");
    const int index = action == "ammo-second";
    key.back() += index;
    auto* manager = object_field(stack.front(), STR("ItemManager"));
    auto* panel = object_field(stack.front(), STR("BackpackPanel"));
    if (!reflection::live(manager) || !reflection::live(panel)) return reject("ammo_manager_missing");
    for (auto* card : objects(panel, STR("Cards")))
    {
        auto* item = reflection::member<U::FStructProperty>(card, STR("Item"));
        if (!item || item->GetStruct().Get() != schema || object_field(card, STR("ItemManager")) != manager ||
            object_field(card, STR("InventoryWidget")) != panel) continue;
        const auto* data = item->ContainerPtrToValuePtr<void>(card);
        if (!matches(data) || std::memcmp(guid->ContainerPtrToValuePtr<void>(data), key.data(), sizeof(key))) continue;
        auto* open = stock_action(manager, STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:OpenContextMenu"), 1, 8);
        auto* drop = stock_action(manager, STR("/Game/Classes/GUI/New/Components/ItemManager.ItemManager_C:ActionDrop"), 0, 0);
        if (!open || !drop) return reject("ammo_drop_schema");
        const auto before = objects(stack.front(), STR("FloorActors"));
        manager->ProcessEvent(open, &card);
        auto* context = object_field(manager, STR("ItemContextMenu"));
        if (object_field(context, STR("Item Card")) != card || object_field(context, STR("ItemManager")) != manager)
            return reject("ammo_context_missing");
        manager->ProcessEvent(drop, nullptr);
        for (auto* actor : objects(stack.front(), STR("FloorActors")))
            if (reflection::live(actor) && actor->GetClassPrivate() == type &&
                std::ranges::find(before, actor) == before.end())
            {
                bodies[index] = actor;
                message = RC::to_utf8_string(actor->GetName());
                return {true, true, message};
            }
        return reject("ammo_stock_drop_missing");
    }
    return reject("ammo_card_missing");
}
