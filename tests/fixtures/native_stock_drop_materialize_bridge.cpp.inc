// Append to local_bridge.cpp in the isolated inventory drop body proof.
namespace silverfish::stock_drop_fixture
{
    loot_escrow::StockDropBody materialize(RC::Unreal::UWorld* world, RC::Unreal::UObject* pawn,
        RC::Unreal::UObject* stock, std::string_view drop, const std::array<double, 9>& pose)
    {
        if (!RC::Unreal::IsInGameThreadRaw() || !native_scope_id(drop))
            return {{}, "stock_drop_materialization_fixture_id"};
        const auto entry = find_resident_escrow(std::string{"SFCoop_"} + std::string{drop});
        if (entry == resident_escrows.end() || !entry->adopted || !entry->drop ||
            entry->world.Get() != world || entry->stock.Get() != stock || entry->crate != drop ||
            entry->scope != native_save_scope::selected_id() || !entry->pickup_flag.empty() ||
            entry->rows.size() != 1)
            return {{}, "stock_drop_materialization_fixture_escrow"};
        return loot_escrow::materialize_stock_drop(world, pawn, stock, entry->save.Get(), entry->rows.front().guid, pose);
    }
}
