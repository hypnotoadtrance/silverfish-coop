    constexpr auto angler_point_light = STR("/Script/Engine.PointLightComponent");
    constexpr auto angler_post_process = STR("/Script/Engine.PostProcessComponent");
    constexpr auto angler_color_type = STR("/Script/CoreUObject.LinearColor");
    constexpr auto angler_rotator_type = STR("/Script/CoreUObject.Rotator");
    constexpr auto angler_lure_material = STR("/Game/Assets/Materials/Mat_Misc/PP_Angler_Lure.PP_Angler_Lure");
    constexpr auto angler_material_instance = STR("/Script/Engine.MaterialInstanceDynamic");
    using LightColor = std::array<float, 4>;

    struct AnglerLamp
    {
        U::FWeakObjectPtr actor, post, material;
        double alpha{};
        bool material_attempted{};
    };

    struct AnglerColorRow
    {
        ComponentLocation point{};
        std::array<double, 6> channels{};
    };

    struct AnglerView
    {
        U::FWeakObjectPtr world, pawn, controller;
        std::vector<AnglerLamp> lamps;
        std::vector<AnglerColorRow> colors, wanted;
        std::optional<ComponentLocation> previous_aim;
        std::optional<double> game_time;
        Clock::time_point next{};
        std::string rows;
    };

    thread_local AnglerView host_anglers, guest_anglers;

    void clear_angler_screen(AnglerView& view)
    {
        for (auto& entry : view.lamps)
        {
            entry.alpha = 0;
            if (auto* post = entry.post.Get(); reflected::exact(post, angler_post_process) &&
                reflected::owner(post) == entry.actor.Get() && reflected::flag(post, STR("bEnabled")) == true)
                reflected::write_flag(post, STR("bEnabled"), false);
        }
        view.pawn.Reset();
        view.controller.Reset();
        view.previous_aim.reset();
        view.game_time.reset();
    }

    AnglerView& angler_scope(U::UWorld* world, bool host)
    {
        auto& view = host ? host_anglers : guest_anglers;
        if (view.world.Get() != world)
        {
            if (!host) clear_angler_screen(view);
            view = {world};
        }
        return view;
    }

    void remember_resident_angler(U::AActor* actor, U::UWorld* world, bool host)
    {
        if (!stock_crossroads(world) || !reflected::exact(actor, angler_class)) return;
        auto& view = angler_scope(world, host);
        if (std::ranges::any_of(view.lamps, [actor](const AnglerLamp& entry) { return entry.actor.Get() == actor; })) return;
        if (view.lamps.size() >= 32)
            std::erase_if(view.lamps, [](const AnglerLamp& entry) { return !entry.actor.Get(); });
        if (view.lamps.size() < 32)
        {
            view.lamps.push_back({actor});
            if (!host) view.wanted = view.colors;
        }
    }

    U::UObject* angler_light(U::AActor* actor, const U::TCHAR* name)
    {
        auto* light = object(actor, name);
        return reflected::exact(light, angler_point_light) && reflected::owner(light) == actor ? light : nullptr;
    }

    bool angler_result(const reflected::Call& call, std::size_t offset, std::size_t size, const U::TCHAR* type)
    {
        auto* result = call.param<U::FStructProperty>(STR("ReturnValue"), offset, size, true);
        return result && result->GetStruct().Get() == reflected::find<U::UScriptStruct>(type);
    }

    std::optional<LightColor> read_angler_color(U::UObject* light)
    {
        reflected::Call read{light, STR("/Script/Engine.LightComponentBase:GetLightColor"), 1, sizeof(LightColor)};
        if (!angler_result(read, 0, sizeof(LightColor), angler_color_type)) return {};
        read.invoke(light);
        LightColor result{};
        std::memcpy(result.data(), read.data.data(), sizeof(result));
        if (!std::ranges::all_of(result.begin(), result.begin() + 3, [](float v) { return v >= 0 && v <= 1; })) return {};
        return result;
    }

    bool write_angler_color(U::UObject* light, const LightColor& target)
    {
        const auto current = read_angler_color(light);
        if (!current) return false;
        if (std::equal(current->begin(), current->begin() + 3, target.begin(),
                [](float a, float b) { return std::abs(a - b) < .005f; })) return true;
        constexpr auto path = STR("/Script/Engine.LightComponent:SetLightColor");
        const auto* function = reflected::find<U::UFunction>(path);
        const std::size_t size = function ? function->GetParmsSize() : 0;
        if (size != 17 && size != 20) return false;
        reflected::Call set{light, path, 2, size};
        if (!set.structure(STR("NewLightColor"), 0, sizeof(LightColor), angler_color_type) ||
            !set.set_bool(STR("bSRGB"), 16, true)) return false;
        set.copy_at(0, target);
        set.invoke(light);
        return true;
    }

    const std::string& sample_angler_colors(U::UWorld* world)
    {
        auto& view = angler_scope(world, true);
        const auto now = Clock::now();
        if (now < view.next) return view.rows;
        view.next = now + std::chrono::milliseconds{200};
        view.rows.clear();
        std::erase_if(view.lamps, [world](const AnglerLamp& entry) { return !reflected::live_actor(entry.actor.Get(), world); });
        for (const auto& entry : view.lamps)
        {
            auto* actor = static_cast<U::AActor*>(entry.actor.Get());
            const auto a = read_angler_color(angler_light(actor, STR("PointLight")));
            const auto b = read_angler_color(angler_light(actor, STR("PointLight1")));
            if (!a || !b) continue;
            const auto point = actor->K2_GetActorLocation();
            if (!(std::abs(point.X()) <= 1e6 && std::abs(point.Y()) <= 1e6 && std::abs(point.Z()) <= 1e6)) continue;
            char row[144]{};
            const auto size = std::snprintf(row, sizeof(row), "native-angler-colors\t%.3f\t%.3f\t%.3f\t%.5f\t%.5f\t%.5f\t%.5f\t%.5f\t%.5f\n",
                point.X(), point.Y(), point.Z(), (*a)[0], (*a)[1], (*a)[2], (*b)[0], (*b)[1], (*b)[2]);
            if (size > 0 && static_cast<std::size_t>(size) < sizeof(row)) view.rows.append(row, static_cast<std::size_t>(size));
        }
        return view.rows;
    }

    void project_angler_colors(AnglerView& view)
    {
        std::erase_if(view.wanted, [&](const AnglerColorRow& row) {
            U::AActor* matched{};
            for (const auto& entry : view.lamps)
            {
                auto* actor = static_cast<U::AActor*>(entry.actor.Get());
                if (!actor || !resident_trap_replica(actor)) continue;
                const auto point = actor->K2_GetActorLocation();
                if (std::hypot(point.X() - row.point[0], point.Y() - row.point[1], point.Z() - row.point[2]) >= 180.) continue;
                if (matched) { matched = nullptr; break; }
                matched = actor;
            }
            if (!matched) return false;
            bool applied = true;
            for (std::size_t index = 0; index < 2; ++index)
            {
                LightColor target{1.f, 1.f, 1.f, 1.f};
                for (std::size_t channel = 0; channel < 3; ++channel)
                    target[channel] = static_cast<float>(row.channels[index * 3 + channel]);
                applied &= write_angler_color(angler_light(matched, index == 0 ? STR("PointLight") : STR("PointLight1")), target);
            }
            return applied;
        });
    }

    bool unobstructed_angler(U::AActor* lamp, U::UObject* pawn, const ComponentLocation& eye, const ComponentLocation& target)
    {
        auto* library = reflected::find(STR("/Script/Engine.Default__KismetSystemLibrary"));
        auto* fn = reflected::find<U::UFunction>(STR("/Script/Engine.KismetSystemLibrary:LineTraceSingle"));
        if (!library || !fn || fn->GetOuterPrivate() != library->GetClassPrivate() ||
            !fn->HasAllFunctionFlags(U::FUNC_Native | U::FUNC_Static) || fn->GetNumParms() != 13 || fn->GetParmsSize() > 512)
            return false;
        auto* context = reflected::field<U::FObjectProperty>(fn, STR("WorldContextObject"));
        auto* start = reflected::field<U::FStructProperty>(fn, STR("Start"));
        auto* end = reflected::field<U::FStructProperty>(fn, STR("End"));
        auto* complex = reflected::field<U::FBoolProperty>(fn, STR("bTraceComplex"));
        auto* ignore_self = reflected::field<U::FBoolProperty>(fn, STR("bIgnoreSelf"));
        auto* ignore = reflected::field<U::FArrayProperty>(fn, STR("ActorsToIgnore"));
        auto* ignored = ignore ? U::CastField<U::FObjectProperty>(ignore->GetInner()) : nullptr;
        auto* hit = reflected::field<U::FStructProperty>(fn, STR("OutHit"));
        auto* found = U::CastField<U::FBoolProperty>(fn->GetReturnProperty());
        auto* vector = reflected::find<U::UScriptStruct>(drum_vector_type);
        if (!context || !start || !end || start->GetStruct().Get() != vector || end->GetStruct().Get() != vector ||
            start->GetSize() != sizeof(eye) || end->GetSize() != sizeof(target) || !complex || !ignore_self || !ignored ||
            ignored->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/Engine.Actor")) ||
            !hit || hit->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/Engine.HitResult")) || !found)
            return false;
        struct Args
        {
            alignas(16) std::array<std::byte, 512> data{};
            U::FArrayProperty* ignore;
            U::FStructProperty* hit;
            ~Args() { hit->DestroyValue_InContainer(data.data()); ignore->DestroyValue_InContainer(data.data()); }
        } args{{}, ignore, hit};
        auto* data = args.data.data();
        ignore->InitializeValue_InContainer(data);
        hit->InitializeValue_InContainer(data);
        context->SetObjectPropertyValue(context->ContainerPtrToValuePtr<void>(data), lamp);
        std::memcpy(start->ContainerPtrToValuePtr<void>(data), eye.data(), sizeof(eye));
        std::memcpy(end->ContainerPtrToValuePtr<void>(data), target.data(), sizeof(target));
        complex->SetPropertyValueInContainer(data, true);
        ignore_self->SetPropertyValueInContainer(data, true);
        U::FScriptArrayHelper ignore_rows(ignore, ignore->ContainerPtrToValuePtr<void>(data));
        ignored->SetObjectPropertyValue(ignore_rows.GetRawPtr(ignore_rows.AddValue()), lamp);
        ignored->SetObjectPropertyValue(ignore_rows.GetRawPtr(ignore_rows.AddValue()), pawn);
        library->ProcessEvent(fn, data);
        return !found->GetPropertyValueInContainer(data);
    }

    U::UObject* angler_blend(U::UObject* post, U::UObject* parent, U::UObject* material = nullptr)
    {
        auto* settings = reflected::member<U::FStructProperty>(post, STR("Settings"));
        if (!settings || settings->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/Engine.PostProcessSettings"))) return nullptr;
        auto* blends = reflected::field<U::FStructProperty>(settings->GetStruct().Get(), STR("WeightedBlendables"));
        if (!blends || blends->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendables"))) return nullptr;
        auto* array = reflected::field<U::FArrayProperty>(blends->GetStruct().Get(), STR("Array"));
        auto* entry = array ? U::CastField<U::FStructProperty>(array->GetInner()) : nullptr;
        if (!entry || entry->GetStruct().Get() != reflected::find<U::UScriptStruct>(STR("/Script/Engine.WeightedBlendable"))) return nullptr;
        auto* weight = reflected::field<U::FFloatProperty>(entry->GetStruct().Get(), STR("Weight"));
        auto* value = reflected::field<U::FObjectProperty>(entry->GetStruct().Get(), STR("Object"));
        if (!weight || !value || value->GetPropertyClass().Get() != reflected::find<U::UClass>(STR("/Script/CoreUObject.Object")))
            return nullptr;
        auto* setting = settings->ContainerPtrToValuePtr<void>(post);
        auto* blend = blends->ContainerPtrToValuePtr<void>(setting);
        U::FScriptArrayHelper rows(array, array->ContainerPtrToValuePtr<void>(blend));
        if (rows.Num() == 1)
        {
            auto* row = rows.GetRawPtr(0);
            auto* existing = value->GetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(row));
            return weight->GetPropertyValueInContainer(row) == 1.f && reflected::exact(existing, angler_material_instance) &&
                object(existing, STR("Parent")) == parent ? existing : nullptr;
        }
        if (!material || rows.Num() != 0) return nullptr;
        auto* row = rows.GetRawPtr(rows.AddValue());
        weight->SetPropertyValueInContainer(row, 1.f);
        value->SetObjectPropertyValue(value->ContainerPtrToValuePtr<void>(row), material);
        return material;
    }

    U::UObject* angler_material(AnglerLamp& lamp, U::AActor* actor, U::UObject* post)
    {
        if (lamp.material_attempted) return lamp.material.Get();
        lamp.material_attempted = true;
        auto* parent = reflected::find(angler_lure_material);
        if (!reflected::exact(parent, STR("/Script/Engine.Material"))) return nullptr;
        if (auto* existing = angler_blend(post, parent))
        {
            lamp.material = existing;
            return existing;
        }
        auto* library = reflected::find(STR("/Script/Engine.Default__KismetMaterialLibrary"));
        reflected::Call make{library, STR("/Script/Engine.KismetMaterialLibrary:CreateDynamicMaterialInstance"), 5, 0x28, true};
        if (!make.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object")) ||
            !make.object(STR("Parent"), 8, STR("/Script/Engine.MaterialInterface")) ||
            !make.param<U::FNameProperty>(STR("OptionalName"), 0x10, sizeof(U::FName)) ||
            !make.param<U::FEnumProperty>(STR("CreationFlags"), 0x18, 1) ||
            !make.object(STR("ReturnValue"), 0x20, angler_material_instance, true)) return nullptr;
        make.copy_at(0, actor);
        make.copy_at(8, parent);
        make.copy_at(0x18, std::uint8_t{1});
        make.invoke(library);
        auto* created = make.output(0x20);
        if (!reflected::exact(created, angler_material_instance) || object(created, STR("Parent")) != parent ||
            angler_blend(post, parent, created) != created) return nullptr;
        lamp.material = created;
        return created;
    }

    bool render_angler_lure(AnglerLamp& lamp, U::AActor* actor, const ComponentLocation& point)
    {
        auto* post = lamp.post.Get();
        auto* material = angler_material(lamp, actor, post);
        reflected::Call set{material, STR("/Script/Engine.MaterialInstanceDynamic:SetVectorParameterValue"), 2, 24};
        const U::FName parameter{STR("Origin"), U::FNAME_Find};
        if (parameter.IsNone() || !set.param<U::FNameProperty>(STR("ParameterName"), 0, sizeof(U::FName)) ||
            !set.structure(STR("Value"), 8, sizeof(LightColor), angler_color_type)) return false;
        set.copy_at(0, parameter);
        set.copy_at(8, LightColor{static_cast<float>(point[0]), static_cast<float>(point[1]), static_cast<float>(point[2]),
            static_cast<float>(lamp.alpha)});
        set.invoke(material);
        return reflected::write_flag(post, STR("bEnabled"), true);
    }
    std::optional<double> angler_game_time(U::UWorld* world)
    {
        auto* library = reflected::find(STR("/Script/Engine.Default__GameplayStatics"));
        reflected::Call read{library, STR("/Script/Engine.GameplayStatics:GetTimeSeconds"), 2, 16, true};
        auto* time = read.param<U::FDoubleProperty>(STR("ReturnValue"), 8, sizeof(double), true);
        if (!time || !read.object(STR("WorldContextObject"), 0, STR("/Script/CoreUObject.Object"))) return {};
        read.copy_at(0, static_cast<U::UObject*>(world));
        read.invoke(library);
        const auto seconds = time->GetPropertyValueInContainer(read.data.data());
        return std::isfinite(seconds) ? std::optional{seconds} : std::nullopt;
    }

    std::optional<ComponentLocation> angler_axis(U::UObject* actor, const U::TCHAR* call_path, const U::TCHAR* type)
    {
        ComponentLocation value{};
        reflected::Call read{actor, call_path, 1, sizeof(value)};
        if (!angler_result(read, 0, sizeof(value), type)) return {};
        read.invoke(actor);
        std::memcpy(value.data(), read.data.data(), sizeof(value));
        return std::ranges::all_of(value, [](double v) { return std::isfinite(v); }) ? std::optional{value} : std::nullopt;
    }

    std::optional<ComponentLocation> angler_pull(U::UObject* controller, const ComponentLocation& eye,
        const ComponentLocation& target, const ComponentLocation& rotation, const ComponentLocation& previous,
        float seconds, float power)
    {
        constexpr std::size_t direction = sizeof(ComponentLocation);
        auto* math = reflected::find(STR("/Script/Engine.Default__KismetMathLibrary"));
        reflected::Call look{math, STR("/Script/Engine.KismetMathLibrary:FindLookAtRotation"), 3, 0x48, true};
        reflected::Call interp{math, STR("/Script/Engine.KismetMathLibrary:RInterpTo"), 5, 0x50, true};
        reflected::Call compose{math, STR("/Script/Engine.KismetMathLibrary:ComposeRotators"), 3, 0x48, true};
        reflected::Call set{controller, STR("/Script/Engine.Controller:SetControlRotation"), 1, direction};
        if (!look.structure(STR("Start"), 0, direction, drum_vector_type) ||
            !look.structure(STR("Target"), 0x18, direction, drum_vector_type) ||
            !angler_result(look, 0x30, direction, angler_rotator_type) ||
            !interp.structure(STR("Current"), 0, direction, angler_rotator_type) ||
            !interp.structure(STR("Target"), 0x18, direction, angler_rotator_type) ||
            !interp.param<U::FFloatProperty>(STR("DeltaTime"), 0x30, sizeof(float)) ||
            !interp.param<U::FFloatProperty>(STR("InterpSpeed"), 0x34, sizeof(float)) ||
            !angler_result(interp, 0x38, direction, angler_rotator_type) ||
            !compose.structure(STR("A"), 0, direction, angler_rotator_type) ||
            !compose.structure(STR("B"), 0x18, direction, angler_rotator_type) ||
            !angler_result(compose, 0x30, direction, angler_rotator_type) ||
            !set.structure(STR("NewRotation"), 0, direction, angler_rotator_type)) return {};
        look.copy_at(0, eye);
        look.copy_at(0x18, target);
        look.invoke(math);
        ComponentLocation aim{}, step{}, result{};
        std::memcpy(aim.data(), look.data.data() + 0x30, direction);
        interp.copy_at(0, rotation);
        interp.copy_at(0x18, aim);
        interp.copy_at(0x30, seconds);
        interp.copy_at(0x34, 2.f * power);
        interp.invoke(math);
        std::memcpy(step.data(), interp.data.data() + 0x38, direction);
        const auto dy = std::remainder(aim[1] - rotation[1], 360.);
        const auto dp = std::remainder(aim[0] - rotation[0], 360.);
        const auto length = std::hypot(dp, dy);
        const auto travel = std::hypot(std::remainder(previous[0] - rotation[0], 360.),
            std::remainder(previous[1] - rotation[1], 360.));
        const auto extra = length > 0 ? std::min(travel, length * .5) / length : 0.;
        compose.copy_at(0, step);
        compose.copy_at(0x18, ComponentLocation{dp * extra, dy * extra, 0});
        compose.invoke(math);
        std::memcpy(result.data(), compose.data.data() + 0x30, direction);
        if (!std::ranges::all_of(result, [](double v) { return std::isfinite(v); })) return {};
        set.copy_at(0, result);
        set.invoke(controller);
        return result;
    }

    void maintain_angler_view(U::UWorld* world, U::UObject* pawn)
    {
        auto& view = angler_scope(world, false);
        if (!stock_crossroads(world) || view.lamps.empty()) return;
        auto* controller = object(pawn, STR("Controller"));
        auto* camera = object(pawn, STR("Camera"));
        if (!reflected::live_actor(pawn, world) || object(controller, STR("Pawn")) != pawn ||
            reflected::read_bool(controller, STR("/Script/Engine.Controller:IsLocalController")) != true ||
            !reflected::exact(camera, STR("/Script/Engine.CameraComponent")) || reflected::owner(camera) != pawn)
        {
            clear_angler_screen(view);
            return;
        }
        if (view.pawn.Get() != pawn || view.controller.Get() != controller)
        {
            clear_angler_screen(view);
            view.pawn = pawn;
            view.controller = controller;
        }
        const auto now = Clock::now();
        if (now < view.next) return;
        view.next = now + std::chrono::milliseconds{50};
        std::erase_if(view.lamps, [world](const AnglerLamp& entry) { return !reflected::live_actor(entry.actor.Get(), world); });
        if (!view.wanted.empty()) project_angler_colors(view);
        const auto clock = angler_game_time(world);
        if (!clock) return;
        const auto dt = std::clamp(*clock - view.game_time.value_or(*clock), 0., .12);
        view.game_time = *clock;
        if (!dt) return;
        const auto eye = component_point(camera);
        const auto forward = angler_axis(camera, STR("/Script/Engine.SceneComponent:GetForwardVector"), drum_vector_type);
        if (!eye || !forward) return;
        AnglerLamp* selected{};
        double strength{};
        ComponentLocation target{};
        for (auto& entry : view.lamps)
        {
            auto* lamp = static_cast<U::AActor*>(entry.actor.Get());
            if (!resident_trap_replica(lamp)) continue;
            auto* range = reflected::member<U::FDoubleProperty>(lamp, STR("VisionLock_Range"));
            auto* sphere = object(lamp, STR("Sphere1"));
            const auto center = reflected::owner(sphere) == lamp ? component_point(sphere) : std::nullopt;
            if (!range || !center) continue;
            const auto radius = range->GetPropertyValueInContainer(lamp);
            if (!(radius >= 1 && radius <= 4000)) continue;
            const ComponentLocation d{(*center)[0] - (*eye)[0], (*center)[1] - (*eye)[1], (*center)[2] - (*eye)[2]};
            const auto distance = std::hypot(d[0], d[1], d[2]);
            if (!(distance > .01 && distance <= 1e6)) continue;
            const auto cone = distance / std::hypot(distance, radius);
            const auto dot = (d[0] * (*forward)[0] + d[1] * (*forward)[1] + d[2] * (*forward)[2]) / distance;
            const bool looking = dot > cone && unobstructed_angler(lamp, pawn, *eye, *center);
            entry.alpha = std::clamp(entry.alpha + dt * (looking ? .2 : -.5), 0., 1.);
            const auto power = std::max(std::clamp((dot - cone) / (1 - cone), 0., 1.), entry.alpha * entry.alpha);
            if (entry.alpha > 0 && power > strength)
            {
                selected = &entry;
                strength = power;
                target = *center;
            }
        }
        for (auto& entry : view.lamps)
        {
            auto* lamp = static_cast<U::AActor*>(entry.actor.Get());
            auto* post = object(lamp, STR("PostProcessLure"));
            if (!reflected::exact(post, angler_post_process) || reflected::owner(post) != lamp) continue;
            if (entry.post.Get() != post)
            {
                entry.post = post;
                entry.material.Reset();
                entry.material_attempted = false;
            }
            if (&entry == selected)
            {
                const auto origin = lamp->K2_GetActorLocation();
                if (render_angler_lure(entry, lamp, {origin.X(), origin.Y(), origin.Z()})) continue;
            }
            if (reflected::flag(post, STR("bEnabled")) == true) reflected::write_flag(post, STR("bEnabled"), false);
        }
        if (selected)
        {
            const auto rotation = angler_axis(controller, STR("/Script/Engine.Controller:GetControlRotation"), angler_rotator_type);
            if (rotation)
                view.previous_aim = angler_pull(controller, *eye, target, *rotation, view.previous_aim.value_or(*rotation),
                    static_cast<float>(dt), static_cast<float>(strength));
        }
        else view.previous_aim.reset();
    }
