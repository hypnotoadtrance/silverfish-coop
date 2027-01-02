// Compiled only into the private Scav Bar pair. All trades use the ordinary guest
// window, shop event pump, host quote and settlement, and stock backpack.
#include "stock_wallet.hpp"

std::string pair_merchant(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn, RC::Unreal::UObject* save,
    bool host, std::string_view visit, std::string_view action)
{
    auto* instance = object_field(world, STR("OwningGameInstance"));
    silverfish::stock_wallet::Wallet money;
    if (!instance || !save || !money.bind(instance)) return "error|missing_wallet";
    auto* counter = find<Unreal::AActor>(STR("/Game/Classes/Maps/Maps_SafeZones/Shop_ScavBar_P.Shop_ScavBar_P:PersistentLevel.Shop_BP_C_2"));
    if (!actor_in_world(counter, world)) return "error|missing_counter";
    if (host && action == "approach")
    {
        auto* guest_actor = Unreal::Cast<Unreal::AActor>(pawn);
        auto* box = object_field(counter, STR("Box"));
        const auto location = STR("/Script/Engine.SceneComponent:K2_GetComponentLocation");
        auto* method = find<Unreal::UFunction>(location);
        if (!guest_actor || !box || !method || method->GetParmsSize() != 24 || method->GetNumParms() != 1)
            return "error|missing_location";
        std::array<double, 3> center{};
        box->ProcessEvent(method, &center);
        if (const auto balance = money.amount(instance); balance < 5000) money.change(instance, 5000 - balance, false);
        for (double distance : {80., 120., 155.})
            for (double dz : {0., 55., -35.})
                for (int i = 0; i < 8; ++i)
                {
                    const auto a = i * .7853981634;
                    if (guest_actor->K2_TeleportTo({center[0] + distance*std::cos(a), center[1] + distance*std::sin(a),
                            center[2]+dz}, guest_actor->K2_GetActorRotation()))
                        return std::format("approach|{}", money.amount(instance));
                }
        return "error|approach_failed";
    }
    if (!host && action == "open")
    {
        if (shop || !shop_event.empty()) return "error|previous_window";
        shop_event = silverfish::native_shop_view::begin(world, pawn, counter, visit);
        return shop_event.empty() ? "error|shop_unavailable" : "open";
    }
    if (!host && action == "close" && shop && shop->state == "ready")
    {
        release(true, true);
        return "close";
    }
    if (!host && (action == "select" || action == "buy")) return pair_split(action);
    if (action != "read") return "error|unknown_action";
    InventoryFields inventory;
    if (!inventory.bind()) return "error|inventory_schema";
    auto* array = inventory.backpack(save);
    if (!array) return "error|backpack";
    Unreal::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(save));
    int rounds = 0;
    for (int i = 0; i < rows.Num(); ++i)
    {
        const auto* row = rows.GetRawPtr(i);
        auto* type = read(inventory.klass, row);
        if (live(type) && RC::to_utf8_string(type->GetPathName()).starts_with("/Game/Classes/Items/Ammo_"))
            rounds += inventory.ammo->GetPropertyValueInContainer(row);
    }
    int stock = 0;
    if (!host && shop)
        for (const auto& offer : shop->offers[1])
            if (offer.path.starts_with("/Game/Classes/Items/Ammo_")) stock += offer.ammo;
    return std::format("{}|{}|{}|{}|{}|{}|{}", host ? "host" : shop ? shop->state : "closed",
        money.amount(instance), rounds, stock, shop ? shop->opened : 0, shop ? shop->painted : 0,
        shop ? shop->wallet : -1);
}
