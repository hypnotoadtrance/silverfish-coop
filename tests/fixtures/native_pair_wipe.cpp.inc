
// Private fixture in inventory_wipe.cpp. Populate preview slots only, then
// press the same Continue delegate as the normal chooser.
std::string pair_wipe_chooser(RC::Unreal::UWorld* world, bool press)
{
    if (!chooser || chooser->world.Get() != world) return "absent";
    auto& bound = *chooser;
    auto ui = chooser_widgets(bound);
    if (!ui) return "unavailable";
    if (bound.confirmed) return "confirmed";
    if (bound.submission) return "waiting";
    if (!press) return "open";
    Unreal::FScriptArrayHelper rows(ui->inventory, ui->inventory->ContainerPtrToValuePtr<void>(ui->screen));
    Unreal::FScriptArrayHelper kept(ui->kept, ui->kept->ContainerPtrToValuePtr<void>(ui->screen));
    if (kept.Num() != bound.limit) return "invalid";
    int selected = 0;
    for (int i = bound.locked; i < bound.limit && rows.Num(); ++i)
    {
        bound.inventory.row->CopyCompleteValue(kept.GetRawPtr(i), rows.GetRawPtr(rows.Num()-1));
        rows.RemoveValues(rows.Num()-1, 1);
        ++selected;
    }
    auto choices = read_chooser_choices(bound, *ui);
    auto* submit = chooser_script(ui->screen, protected_screen_functions[0], 0);
    if (!submit || submit->GetParmsSize() || !choices || choices->size() != selected) return "unverified";
    ui->screen->ProcessEvent(submit, nullptr);
    return "sent-" + std::to_string(selected);
}
