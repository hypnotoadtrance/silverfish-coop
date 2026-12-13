// Appended only to the private guest_item.cpp translation unit. Exercise the
// stock hit handler. Never assign health, hostility or an AI target.
bool crossroads_host_contact(RC::Unreal::AActor* pawn, RC::Unreal::AActor* npc)
{
    if (!live(pawn) || !live(npc) || npc->GetWorld() != pawn->GetWorld()) return false;
    ResidentDamageCall call;
    if (!call.bind(npc, pawn, nullptr)) return false;
    AimParameters arguments;
    arguments.initialize(call.damage);
    arguments.initialize(call.hit);
    Context actor{};
    actor.world = pawn->GetWorld();
    actor.pawn = pawn;
    const auto pos = npc->K2_GetActorLocation();
    const auto from = pawn->K2_GetActorLocation();
    const auto x = pos.X() - from.X(), y = pos.Y() - from.Y();
    const auto length = std::hypot(x, y);
    if (!std::isfinite(length) || length < 1. || length > 950.) return false;
    auto* data = arguments.data.data();
    if (!resident_contact_component(actor, npc, {pos.X(),pos.Y(),pos.Z()}, {x/length,y/length,0.},
        call.hit, data, false, true)) return false;
    auto* channels = call.damage->ContainerPtrToValuePtr<void>(data);
    for (Unreal::TFieldIterator<Unreal::FProperty> member(call.damage->GetStruct().Get()); member; ++member)
    {
        auto* channel = Unreal::CastField<Unreal::FDoubleProperty>(*member);
        if (!channel || channel->GetArrayDim() != 1) return false;
        channel->SetPropertyValueInContainer(channels, 0.);
    }
    call.kinetic->SetPropertyValueInContainer(channels, 20.);
    call.instigator->SetObjectPropertyValue(call.instigator->ContainerPtrToValuePtr<void>(data), pawn);
    npc->ProcessEvent(call.function, data);
    return true;
}
