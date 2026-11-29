    constexpr auto shadow_post_type = STR("/Script/Engine.PostProcessComponent");
    constexpr auto shadow_material_path = STR("/Game/Assets/Materials/Mat_Misc/PP_Darkness_VoidAnom.PP_Darkness_VoidAnom");
    constexpr auto shadow_mid_type = STR("/Script/Engine.MaterialInstanceDynamic");
    constexpr std::size_t shadow_view_limit = 64;

    struct ShadowSphereView
    {
        U::FWeakObjectPtr actor, sphere, mesh, post, material, original_material;
        ComponentLocation base_scale{};
        double radius{}, blend_radius{}, scale{1.};
        float intensity{-1.f};
        bool was_enabled{}, was_unbound{}, replaced_material{};
        Clock::time_point material_retry{};
    };

    struct ShadowView
    {
        U::FWeakObjectPtr world;
        std::vector<ShadowSphereView> actors;
        Clock::time_point next{};
        std::optional<double> sampled;
    };
    thread_local ShadowView guest_shadows;

    // Reuse the stock slot if BeginPlay already initialized it before guest admission.
    bool shadow_blend_row(ShadowSphereView& view, U::UObject* mid, bool add)
    {
        auto* post = view.post.Get();
        if (!reflected::exact(post, shadow_post_type) || !reflected::exact(mid, shadow_mid_type)) return false;
        auto* settings = reflected::member<U::FStructProperty>(post, STR("Settings"));
        if (!settings || settings->GetStruct().Get() !=
                reflected::find<U::UScriptStruct>(STR("/Script/Engine.PostProcessSettings"))) return false;
        auto* blends = reflected::field<U::FStructProperty>(settings->GetStruct().Get(), STR("WeightedBlendables"));
        if (!blends || blends->GetStruct().Get() !=
                reflected::find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendables"))) return false;
        auto* array = reflected::field<U::FArrayProperty>(blends->GetStruct().Get(), STR("Array"));
        auto* entry = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
        if (!entry || entry->GetStruct().Get() !=
                reflected::find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendable"))) return false;
        auto* weight = reflected::field<U::FFloatProperty>(entry->GetStruct().Get(), STR("Weight"));
        auto* value = reflected::field<U::FObjectProperty>(entry->GetStruct().Get(), STR("Object"));
        if (!weight || !value || value->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/CoreUObject.Object")))
            return false;
        auto* setting = settings->ContainerPtrToValuePtr<void>(post);
        auto* blend = blends->ContainerPtrToValuePtr<void>(setting);
        U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(blend));
        if (rows.Num() > 16) return false;
        auto* stock = add ? object(view.actor.Get(), STR("PP_Mat")) : nullptr;
        for (int index = 0; index < rows.Num(); ++index)
        {
            auto* row = rows.GetRawPtr(index);
            auto* destination = value->ContainerPtrToValuePtr<void>(row);
            auto* material = value->GetObjectPropertyValue(destination);
            if (!add && material == mid)
            {
                auto* original = view.original_material.Get();
                if (view.replaced_material && reflected::live(original))
                    value->SetObjectPropertyValue(destination, original);
                else rows.RemoveValues(index, 1);
                return true;
            }
            if (add && material == stock && reflected::exact(stock, shadow_mid_type) &&
                object(stock, STR("Parent")) == object(mid, STR("Parent")))
            {
                value->SetObjectPropertyValue(destination, mid);
                view.original_material = stock;
                view.replaced_material = true;
                return true;
            }
        }
        if (!add || rows.Num() == 16) return false;
        auto* row = rows.GetRawPtr(rows.AddValue());
        weight->SetPropertyValueInContainer(row, 1.f);
        value->SetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(row), mid);
        return true;
    }

    bool set_shadow_scale(U::UObject* mesh, const ComponentLocation& value)
    {
        reflected::Call set{mesh, STR("/Script/Engine.SceneComponent:SetRelativeScale3D"), 1, sizeof(value)};
        if (!set.structure(STR("NewScale3D"), 0, sizeof(value), drum_vector_type)) return false;
        set.copy_at(0, value);
        set.invoke(mesh);
        return true;
    }

    void retire_shadow(ShadowSphereView& entry)
    {
        if (!reflected::live_actor(entry.actor.Get(), U::Cast<U::UWorld>(guest_shadows.world.Get()))) return;
        if (auto* post = entry.post.Get(); reflected::owner(post) == entry.actor.Get())
        {
            shadow_blend_row(entry, entry.material.Get(), false);
            reflected::write_flag(post, STR("bUnbound"), entry.was_unbound);
            reflected::write_flag(post, STR("bEnabled"), entry.was_enabled);
        }
        if (auto* mesh = entry.mesh.Get(); entry.scale != 1. && reflected::owner(mesh) == entry.actor.Get())
            set_shadow_scale(mesh, entry.base_scale);
    }

    void clear_shadow_view()
    {
        for (auto& entry : guest_shadows.actors) retire_shadow(entry);
        guest_shadows = {};
    }

    void remember_resident_shadow(U::AActor* actor, U::UWorld* world)
    {
        if (guest_shadows.world.Get() != world)
        {
            clear_shadow_view();
            guest_shadows.world = world;
        }
        auto& entries = guest_shadows.actors;
        if (entries.size() >= shadow_view_limit ||
            std::ranges::any_of(entries, [actor](const auto& entry) { return entry.actor.Get() == actor; })) return;
        auto* sphere = resident_trap_sphere(actor, STR("Sphere"));
        auto* mesh = object(actor, STR("FX_Sphere_01"));
        auto* post = object(actor, STR("PostProcess_CreepingShadows"));
        if (!sphere || !reflected::exact(mesh, STR("/Script/Engine.StaticMeshComponent")) ||
            !reflected::exact(post, shadow_post_type) || reflected::owner(mesh) != actor || reflected::owner(post) != actor)
            return;
        auto* radius = reflected::member<U::FFloatProperty>(sphere, STR("SphereRadius"));
        auto* blend = reflected::member<U::FDoubleProperty>(actor, STR("BlendRadius"));
        const auto base = glass_structure<ComponentLocation>(mesh, STR("RelativeScale3D"), drum_vector_type);
        const auto enabled = reflected::flag(post, STR("bEnabled"));
        const auto unbound = reflected::flag(post, STR("bUnbound"));
        if (!radius || !blend || !base || !enabled || !unbound ||
            !std::ranges::all_of(*base, [](auto value) { return std::isfinite(value) && std::abs(value) <= 1000.; }))
            return;
        const auto outer = static_cast<double>(radius->GetPropertyValueInContainer(sphere));
        const auto edge = blend->GetPropertyValueInContainer(actor);
        if (!(outer <= 1e6 && edge > 0. && edge < outer) || !reflected::write_flag(post, STR("bEnabled"), false)) return;
        entries.push_back({actor, sphere, mesh, post, {}, {}, *base, outer, edge, 1., -1.f, *enabled, *unbound});
    }

    U::UObject* create_shadow_material(ShadowSphereView& entry, Clock::time_point now)
    {
        if (auto* prior = entry.material.Get()) return prior;
        if (now < entry.material_retry) return nullptr;
        entry.material_retry = now + std::chrono::seconds{1};
        auto* parent = reflected::find(shadow_material_path);
        if (!reflected::exact(parent, STR("/Script/Engine.Material"))) return nullptr;
        auto* library = reflected::find(STR("/Script/Engine.Default__KismetMaterialLibrary"));
        reflected::Call make{library, STR("/Script/Engine.KismetMaterialLibrary:CreateDynamicMaterialInstance"), 5, 0x28, true};
        if (!make.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !make.object(STR("Parent"), 8, STR("/Script/Engine.MaterialInterface")) ||
            !make.param<U::FNameProperty>(STR("OptionalName"), 0x10, sizeof(U::FName)) ||
            !make.param<U::FEnumProperty>(STR("CreationFlags"), 0x18, 1) ||
            !make.object(STR("ReturnValue"), 0x20, shadow_mid_type, true)) return nullptr;
        make.copy_at(0, entry.actor.Get());
        make.copy_at(8, parent);
        make.invoke(library);
        auto* created = make.output(0x20);
        if (!reflected::exact(created, shadow_mid_type) || object(created, STR("Parent")) != parent ||
            !shadow_blend_row(entry, created, true)) return nullptr;
        entry.material = created;
        return created;
    }

    bool render_shadow(ShadowSphereView& entry, double amount, Clock::time_point now)
    {
        auto* post = entry.post.Get();
        auto* mid = create_shadow_material(entry, now);
        if (!mid) return false;
        const auto intensity = static_cast<float>(amount * .97);
        if (intensity != entry.intensity)
        {
            const U::FName name{STR("Intensity"), U::FNAME_Find};
            reflected::Call set{mid, STR("/Script/Engine.MaterialInstanceDynamic:SetScalarParameterValue"), 2, 12};
            if (name.IsNone() || !set.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
                !set.param<U::FFloatProperty>(STR("Value"), 8, sizeof(float))) return false;
            set.copy_at(0, name);
            set.copy_at(8, intensity);
            set.invoke(mid);
            entry.intensity = intensity;
        }
        return (reflected::flag(post, STR("bUnbound")) == true || reflected::write_flag(post, STR("bUnbound"), true)) &&
            (reflected::flag(post, STR("bEnabled")) == true || reflected::write_flag(post, STR("bEnabled"), true));
    }

    void maintain_shadow_view(U::UWorld* world, U::UObject* pawn)
    {
        if (guest_shadows.world.Get() != world || !silverfish::native_guest_join::ordinary_active() ||
            !guest_network_world(world))
        {
            clear_shadow_view();
            return;
        }
        auto& entries = guest_shadows.actors;
        if (entries.empty()) return;
        auto* controller = object(pawn, STR("Controller"));
        auto* camera = object(pawn, STR("Camera"));
        const bool local = reflected::live_actor(pawn, world) && object(controller, STR("Pawn")) == pawn &&
            reflected::read_bool(controller, STR("/Script/Engine.Controller:IsLocalController")) == true &&
            reflected::exact(camera, STR("/Script/Engine.CameraComponent")) && reflected::owner(camera) == pawn;
        const auto now = Clock::now();
        if (now < guest_shadows.next) return;
        guest_shadows.next = now + std::chrono::milliseconds{50};
        std::erase_if(entries, [world](auto& entry) {
            auto* actor = entry.actor.Get();
            if (reflected::live_actor(actor, world) &&
                silverfish::native_zone::visible_actor_level(static_cast<U::AActor*>(actor), world)) return false;
            retire_shadow(entry);
            return true;
        });
        const auto eye = local ? component_point(camera) : std::nullopt;
        const auto clock = angler_game_time(world);
        const auto dt = clock ? std::clamp((*clock - guest_shadows.sampled.value_or(*clock)) * 10., 0., 1.) : 0.;
        guest_shadows.sampled = clock;
        ShadowSphereView* strongest{};
        double amount{};
        if (eye)
            for (auto& entry : entries)
            {
                const auto center = component_point(entry.sphere.Get());
                if (!center || reflected::flag(entry.actor.Get(), STR("bActorEnableCollision")) != false) continue;
                const auto distance = std::hypot((*center)[0] - (*eye)[0], (*center)[1] - (*eye)[1], (*center)[2] - (*eye)[2]);
                const auto fraction = std::clamp((entry.radius - distance) / entry.blend_radius, 0., 1.);
                const auto scale = entry.scale + ((1. + 4. * fraction) - entry.scale) * dt;
                if (std::abs(scale - entry.scale) > .001 &&
                    set_shadow_scale(entry.mesh.Get(), {entry.base_scale[0] * scale, entry.base_scale[1] * scale,
                        entry.base_scale[2] * scale}))
                    entry.scale = scale;
                if (fraction > amount)
                {
                    strongest = &entry;
                    amount = fraction;
                }
            }
        for (auto& entry : entries)
            if (&entry != strongest || !render_shadow(entry, amount, now))
                if (auto* post = entry.post.Get(); reflected::flag(post, STR("bEnabled")) == true)
                    reflected::write_flag(post, STR("bEnabled"), false);
    }
