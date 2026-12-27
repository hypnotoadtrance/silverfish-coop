    constexpr std::size_t hud_party_limit = 5;
    constexpr double hud_left = 24, hud_top = 60, hud_width = 308, hud_row = 44, hud_gap = 5;
    constexpr std::array party_scales{.8, 1., 1.2};
    using HudSettings = silverfish::native_session_exit_input::PartyHudPreferences;
    constexpr std::string_view hud_triangle =
        "89504e470d0a1a0a0000000d4948445200000020000000200806000000737a7af40000005b4944415478daedd7b10d"
        "00200c03c15f8cfd4b460a33201c88510ad77f55a41073f07234a001550191341f0037e2e50164c72d0064c66d0064c"
        "5772fa13c6e07401db704a08cdb0250c5ad0128e2f6004ee35f00fa2f68c031600177a2258ee34bfcc90000000049454e44ae426082";

    struct PartyHudWidgets
    {
        U::FWeakObjectPtr background, name, health_track, health_fill, pointer, pointer_name;
        U::FWeakObjectPtr portrait, portrait_target, portrait_pawn, head, plumage, eye_material;
        std::string label;
        std::optional<Vec> marker;
        U::FWeakObjectPtr marker_pawn;
        std::chrono::steady_clock::time_point portrait_retry{};
        int percent{-2};
        bool downed{}, card_visible{}, marker_name_visible{}, portrait_ready{};
    };

    struct PartyHudSurface
    {
        U::FWeakObjectPtr controller, view;
        std::array<PartyHudWidgets, hud_party_limit> slots;
        std::optional<Vec> viewport;
        std::optional<HudSettings> preferences;
        bool visible{};
    };

    PartyHudSurface party_hud;
    std::chrono::steady_clock::time_point next_party_hud_mount{};

#include "party_hud_portrait.inc"

    bool show_hud_part(U::UObject* part, bool shown)
    {
        return show(part, shown ? Visibility::hit_test_invisible : Visibility::collapsed);
    }

    bool show_party_card(const PartyHudWidgets& row, bool card, bool name, bool health)
    {
        return show_hud_part(row.background.Get(), card) && show_hud_part(row.name.Get(), card && name) &&
            show_hud_part(row.portrait.Get(), card && row.portrait_ready) &&
            show_hud_part(row.health_track.Get(), card && health) &&
            show_hud_part(row.health_fill.Get(), card && health && row.percent > 0);
    }

    std::optional<Vec> hud_marker_position(U::UObject* controller, const std::array<double, 3>& point)
    {
        struct Args
        {
            U::UObject* controller;
            std::array<double, 3> point;
            Vec screen{};
            bool relative{}, result{};
        };
        auto* library = find(STR("/Script/UMG.Default__WidgetLayoutLibrary"));
        auto* function = find<U::UFunction>(STR("/Script/UMG.WidgetLayoutLibrary:ProjectWorldLocationToWidgetPosition"));
        auto* result = output<U::FBoolProperty>(function, offsetof(Args, result), 1);
        auto* player = input<U::FObjectProperty>(function, STR("PlayerController"), 0, sizeof(void*));
        auto* world_point = input<U::FStructProperty>(function, STR("WorldLocation"), offsetof(Args, point), sizeof(point));
        auto* screen = field<U::FStructProperty>(function, STR("ScreenPosition"));
        if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject) ||
            !function_shape(function, 5, offsetof(Args, result) + 1, sizeof(Args)) ||
            function->GetOuterPrivate() != library->GetClassPrivate() || !function->HasAnyFunctionFlags(U::FUNC_Static) ||
            !player || player->GetPropertyClass().Get() != find<U::UClass>(controller_class) ||
            !struct_type(world_point, STR("/Script/CoreUObject.Vector")) || !struct_type(screen, vector_struct) ||
            screen->GetSize() != sizeof(Vec) || screen->GetOffset_Internal() != offsetof(Args, screen) ||
            !screen->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) ||
            !input<U::FBoolProperty>(function, STR("bPlayerViewportRelative"), offsetof(Args, relative), 1) || !result)
            return {};
        Args args{controller, point};
        library->ProcessEvent(function, &args);
        return result->GetPropertyValueInContainer(&args) && std::isfinite(args.screen.x) && std::isfinite(args.screen.y)
            ? std::optional{args.screen} : std::nullopt;
    }

    std::string party_display_name(std::string_view name, bool downed)
    {
        // Budget the status and ellipsis inside the portrait row, without splitting a UTF-8 code point.
        std::string label = downed ? "DOWN  " : "";
        const auto capacity = 21 - label.size();
        std::size_t glyphs{};
        std::size_t cut{};
        for (std::size_t index = 0; index < name.size(); ++index)
        {
            if ((static_cast<unsigned char>(name[index]) & 0xc0) == 0x80) continue;
            if (glyphs == capacity - 3) cut = index;
            if (++glyphs > capacity)
            {
                label.append(name.substr(0, cut)).append("...");
                return label;
            }
        }
        label.append(name);
        return label;
    }

    bool mount_party_hud(U::UObject* controller)
    {
        std::string_view failure;
        auto* view = create_widget(controller, load_wrapper(failure), failure);
        auto* tree = object(view, STR("WidgetTree"));
        auto* canvas = root(view);
        auto* style = object(view, STR("TextBlock_Notes"));
        if (!exact(canvas, canvas_class) || !exact(style, text_class) || !show(style, Visibility::collapsed))
            return false;
        auto* triangle = import_profile_avatar(controller->GetWorld(), hud_triangle);
        if (!triangle) return false;
        for (auto& row : party_hud.slots)
        {
            const auto border = [&](Color color) -> U::UObject* {
                auto* widget = construct_child(tree, border_class);
                return widget && cover(widget, color) && attach(canvas, widget) ? widget : nullptr;
            };
            const auto label = [&](float size) -> U::UObject* {
                auto* widget = construct_child(tree, text_class);
                return widget && copy_style(widget, style, STR("Font"), STR("/Script/UMG.TextBlock:SetFont"),
                           STR("InFontInfo"), font_struct, size) &&
                    copy_style(widget, style, STR("ColorAndOpacity"), STR("/Script/UMG.TextBlock:SetColorAndOpacity"),
                           STR("InColorAndOpacity"), slate_color) &&
                    attach(canvas, widget) ? widget : nullptr;
            };
            row.background = border({.010f, .007f, .004f, .84f});
            row.health_track = border({.22f, .14f, .055f, .90f});
            row.health_fill = border({.85f, .56f, .18f, 1.f});
            row.name = label(17.f);
            row.pointer_name = label(15.f);
            auto* marker_label = row.pointer_name.Get();
            if (auto* justification = field<U::FByteProperty>(marker_label, STR("Justification")))
                justification->SetPropertyValueInContainer(marker_label, 1);
            (void)plain_struct_set(marker_label, STR("/Script/UMG.TextBlock:SetShadowColorAndOpacity"),
                STR("InShadowColorAndOpacity"), linear_color, Color{.013f, .008f, .003f, 1.f});
            (void)plain_struct_set(marker_label, STR("/Script/UMG.TextBlock:SetShadowOffset"),
                STR("InShadowOffset"), vector_struct, Vec{1.5, 1.5});
            auto* pointer = construct_child(tree, image_class);
            if (!set_image_texture(pointer, triangle) || !attach(canvas, pointer)) return false;
            row.pointer = pointer;
            auto* portrait = construct_child(tree, image_class);
            if (!portrait || !attach(canvas, portrait)) return false;
            row.portrait = portrait;
            if (!show_party_card(row, false, false, false) || !show_hud_part(row.pointer.Get(), false) ||
                !show_hud_part(row.pointer_name.Get(), false)) return false;
        }
        if (!show(view, Visibility::collapsed) ||
            !position_in_viewport(view, {0, 0}) ||
            !scalar_set<U::FIntProperty>(view, STR("/Script/UMG.UserWidget:AddToViewport"), STR("ZOrder"), std::int32_t{14}))
            return false;
        if (widget_bit(view, STR("/Script/UMG.Widget:IsInViewport")) != true)
        {
            surface::remove_stock_notice(view);
            return false;
        }
        party_hud.controller = controller;
        party_hud.view = view;
        return true;
    }

    bool menu_is_open(U::UObject* controller)
    {
        auto* menu = field<U::FArrayProperty>(controller, STR("MenuStack"));
        if (!menu || !U::CastField<U::FObjectProperty>(menu->GetInner())) return true;
        return U::FScriptArrayHelper{menu, menu->ContainerPtrToValuePtr<void>(controller)}.Num() != 0;
    }

    struct HudBox
    {
        Vec origin, size;

        constexpr bool overlaps(HudBox other) const
        {
            return origin.x < other.origin.x + other.size.x && origin.x + size.x > other.origin.x &&
                origin.y < other.origin.y + other.size.y && origin.y + size.y > other.origin.y;
        }
    };

    constexpr HudBox party_card_bounds(std::size_t index, double scale, bool name, bool health)
    {
        return {{hud_left, hud_top + index * (hud_row + hud_gap) * scale},
            {(name || health ? hud_width : 48.) * scale, hud_row * scale}};
    }

    bool position_party_card(const PartyHudWidgets& row, std::size_t index, double scale, bool name, bool health)
    {
        const auto card = party_card_bounds(index, scale, name, health);
        const auto position = [&](U::UObject* part, double x, double offset, double width, double height, int depth) {
            return place(object(part, STR("Slot")), {card.origin.x + x * scale, card.origin.y + offset * scale},
                {width * scale, height * scale}, depth);
        };
        const double inset = row.portrait_ready ? 49 : 12;
        const double width = hud_width - inset - 12;
        const double fill = std::max(0, row.percent) * (width / 100.);
        const double bar_y = name ? 32. : 19.5;
        return place(object(row.background.Get(), STR("Slot")), card.origin, card.size, 0) &&
            position(row.portrait.Get(), 8, 6, 32, 32, 1) &&
            position(row.name.Get(), inset, health ? 5. : 9., width, 26, 1) &&
            position(row.health_track.Get(), inset, bar_y, width, 5, 1) &&
            position(row.health_fill.Get(), inset, bar_y, fill, 5, 2);
    }

    struct PartyPointer
    {
        HudBox icon, label;
        bool named{};
    };

    constexpr std::optional<PartyPointer> pointer_layout(Vec point, Vec viewport, double scale, bool names,
        std::span<const HudBox> cards)
    {
        constexpr double margin = 8.;
        const HudBox icon{{point.x - 10 * scale, point.y - 20 * scale}, {20 * scale, 20 * scale}};
        if (icon.origin.x < margin || icon.origin.y < margin ||
            icon.origin.x + icon.size.x > viewport.x - margin || point.y > viewport.y - margin) return {};
        const double width = std::min(248. * scale, viewport.x - 2 * margin);
        const double x = std::clamp(point.x - width / 2, margin, viewport.x - width - margin);
        const HudBox label{{x, point.y - 41 * scale}, {width, 25 * scale}};
        bool named = names && label.origin.y >= margin;
        for (const auto& card : cards)
        {
            if (icon.overlaps(card)) return {};
            if (label.overlaps(card)) named = false;
        }
        return PartyPointer{icon, label, named};
    }

    // A triangle still fits near the top before there is room for its name.
    static_assert([] {
        constexpr Vec viewport{1280., 720.};
        constexpr std::array cards{party_card_bounds(0, 1., true, true)};
        const auto top = pointer_layout({50., 38.}, viewport, 1., true, cards);
        const auto clear = pointer_layout({640., 360.}, viewport, 1., true, cards);
        return top && !top->named && clear && clear->named &&
            !pointer_layout({5., 90.}, viewport, 1., true, cards) &&
            !pointer_layout({100., 90.}, viewport, 1., true, cards);
    }());

    // Camera turns can take a marker off-screen and back between two roster snapshots.
    // Reproject eligible pawns each frame, including those that were just outside the view.
    bool update_party_pointers(U::UObject* controller, Vec viewport, const HudSettings& settings, bool resized)
    {
        const auto scale = party_scales[static_cast<std::size_t>(settings.size)];
        std::array<HudBox, hud_party_limit> cards{};
        std::size_t count{};
        for (std::size_t i = 0; i < party_hud.slots.size(); ++i)
        {
            const auto& card = party_hud.slots[i];
            if (!card.card_visible) continue;
            cards[count++] = party_card_bounds(i, scale, settings.names, settings.health && card.percent >= 0);
        }
        for (auto& row : party_hud.slots)
        {
            auto* pawn = U::Cast<U::AActor>(row.marker_pawn.Get());
            std::optional<Vec> point;
            if (settings.markers && pawn && pawn->GetWorld() == controller->GetWorld())
            {
                const auto at = pawn->K2_GetActorLocation();
                point = hud_marker_position(controller, {at.X(), at.Y(), at.Z() + (row.downed ? 64. : 118.)});
            }
            if (!point && !row.marker) continue;
            const auto layout = point ? pointer_layout(*point, viewport, scale, settings.names,
                std::span{cards}.first(count)) : std::nullopt;
            const bool named = layout && layout->named;
            if (layout)
            {
                if (!resized && row.marker && named == row.marker_name_visible &&
                    std::abs(row.marker->x - point->x) < .25 && std::abs(row.marker->y - point->y) < .25) continue;
                const auto move = [&](U::UObject* widget, HudBox box) {
                    auto* slot = object(widget, STR("Slot"));
                    if (resized || !row.marker) return place(slot, box.origin, box.size, 3);
                    return plain_struct_set(slot, STR("/Script/UMG.CanvasPanelSlot:SetPosition"),
                        STR("InPosition"), vector_struct, box.origin);
                };
                if (!move(row.pointer.Get(), layout->icon) || !move(row.pointer_name.Get(), layout->label)) return false;
            }
            if (layout.has_value() != row.marker.has_value() &&
                !show_hud_part(row.pointer.Get(), layout.has_value())) return false;
            if (named != row.marker_name_visible && !show_hud_part(row.pointer_name.Get(), named)) return false;
            row.marker = layout ? point : std::nullopt;
            row.marker_name_visible = named;
        }
        return true;
    }

    bool update_party_row(PartyHudWidgets& row, const surface::PartyRow& player, std::size_t index,
        U::UObject* controller, double scale, bool layout_changed, const HudSettings& settings)
    {
        static const bool has_renderer = std::wstring_view{GetCommandLineW()}.find(L"-nullrhi") == std::wstring_view::npos;
        const auto now = std::chrono::steady_clock::now();
        const bool shown = row.portrait_ready;
        const bool wants_portrait = has_renderer && settings.roster && settings.portraits && player.pawn &&
            portrait_reflect::flag(player.head, STR("bVisible")) == true &&
            portrait_reflect::flag(player.head, STR("bHiddenInGame")) == false;
        if (!wants_portrait)
            row.portrait_ready = false;
        else if (row.portrait_pawn.Get() != player.pawn || row.head.Get() != player.head ||
                 row.plumage.Get() != player.plumage || row.eye_material.Get() != player.eye_material || !row.portrait_ready)
        {
            row.portrait_ready = false;
            if (now >= party_camera.next && now >= row.portrait_retry)
            {
                auto* world = controller->GetWorld();
                auto* target = row.portrait_target.Get();
                if (!target)
                {
                    target = make_party_portrait(world);
                    if (target && set_party_portrait(row.portrait.Get(), target)) row.portrait_target = target;
                    else target = nullptr;
                }
                if (target && refresh_party_portrait(world, player, target))
                {
                    row.portrait_pawn = player.pawn;
                    row.head = player.head;
                    row.plumage = player.plumage;
                    row.eye_material = player.eye_material;
                    row.portrait_ready = true;
                }
                else row.portrait_retry = now + std::chrono::seconds{1};
                party_camera.next = now + std::chrono::milliseconds{250};
            }
        }
        layout_changed |= row.percent == -2 || shown != row.portrait_ready;
        if (layout_changed)
        {
            auto* style = object(party_hud.view.Get(), STR("TextBlock_Notes"));
            if (!copy_style(row.name.Get(), style, STR("Font"), STR("/Script/UMG.TextBlock:SetFont"),
                    STR("InFontInfo"), font_struct, static_cast<float>(17 * scale)) ||
                !copy_style(row.pointer_name.Get(), style, STR("Font"), STR("/Script/UMG.TextBlock:SetFont"),
                    STR("InFontInfo"), font_struct, static_cast<float>(15 * scale))) return false;
        }
        if (row.label != player.name || row.downed != player.downed)
        {
            const auto label = party_display_name(player.name, player.downed);
            for (auto* widget : {row.name.Get(), row.pointer_name.Get()})
                if (!text(widget, native_function(widget, STR("/Script/UMG.TextBlock:SetText")), STR("InText"), label, true))
                    return false;
            row.label = player.name;
        }
        if (row.downed != player.downed)
        {
            row.downed = player.downed;
            const auto tint = row.downed ? Color{.52f, .08f, .03f, .95f} : Color{.22f, .14f, .055f, .90f};
            if (!plain_struct_set(row.health_track.Get(), STR("/Script/UMG.Border:SetBrushColor"), STR("InBrushColor"),
                    linear_color, tint)) return false;
        }
        const bool health_changed = row.percent != player.percent;
        row.percent = player.percent;
        const bool health = settings.health && row.percent >= 0;
        const bool card = settings.roster && (row.portrait_ready || settings.names || health);
        row.marker_pawn = player.marker ? player.pawn : nullptr;
        if (layout_changed || health_changed || row.card_visible != card)
        {
            if (card && !position_party_card(row, index, scale, settings.names, health)) return false;
            if (!show_party_card(row, card, settings.names, health)) return false;
            row.card_visible = card;
        }
        return true;
    }
