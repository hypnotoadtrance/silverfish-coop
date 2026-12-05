    constexpr auto spawn_decal_path = STR("/Script/Engine.GameplayStatics:SpawnDecalAttached");
    constexpr auto decal_component_type = STR("/Script/Engine.DecalComponent");
    constexpr auto material_interface = STR("/Script/Engine.MaterialInterface");
    constexpr auto vector_struct = STR("/Script/CoreUObject.Vector");
    constexpr auto rotator_struct = STR("/Script/CoreUObject.Rotator");
    constexpr std::string_view decal_level_separator = ":PersistentLevel.";
    U::FWeakObjectPtr decal_spawn_function;
    U::CallbackId decal_spawn_hook = U::InvalidCallbackId;
    thread_local bool playing_resident_decal{};

    bool stock_decal_material(std::string_view path)
    {
        constexpr std::string_view root = "/Game/Assets/Materials/Decals/";
        return path.starts_with(root) && path.substr(root.size()).starts_with("D_BHole_") &&
            path.find('/', root.size()) == path.npos && silverfish::content_paths::asset(path, 128);
    }

    bool authored_decal_surface(std::string_view path)
    {
        const auto level = path.find(decal_level_separator);
        if (path.size() > 320 || level == path.npos) return false;
        const auto owner = path.substr(0, level);
        const auto dot = owner.find('.');
        // A streamed room can be loaded under a new package with its original world export.
        if (dot == owner.npos || dot + 1 == owner.size() ||
            !silverfish::world_path::package(owner.substr(0, dot)) ||
            !std::ranges::all_of(owner.substr(dot + 1), silverfish::content_paths::asset_token<char>)) return false;
        const auto component = path.substr(level + decal_level_separator.size());
        return component.contains('.') && component.front() != '.' && component.back() != '.' &&
            !component.contains("..") && std::ranges::all_of(component, [](char c) {
                return c == '.' || silverfish::content_paths::asset_token(c);
        });
    }

    U::UObject* find_decal_surface(U::UWorld* world, std::string_view path)
    {
        const auto actor_name = path.find(decal_level_separator) + decal_level_separator.size();
        auto boundary = path.find('.', actor_name);
        U::UObject* surface = silverfish::native_zone::find_level_actor(world, path.substr(0, boundary));
        // Resolve components under the actor in this world's visible level rather than the global package index.
        while (live(surface) && boundary != path.npos)
        {
            const auto start = boundary + 1;
            boundary = path.find('.', start);
            const auto token = RC::to_wstring(path.substr(start, boundary - start));
            const U::FName name{token.c_str(), U::FNAME_Find};
            if (name.IsNone()) return nullptr;
            auto* child = U::FUObjectHashTables::Get().StaticFindObjectFast(nullptr, surface, name);
            if (!live(child) || child->GetOuterPrivate() != surface) return nullptr;
            surface = child;
        }
        return surface;
    }

    bool qualified_decal_surface(U::UObject* surface, U::UWorld* world)
    {
        namespace reflect = silverfish::weather_reflection;
        if (!live(surface)) return false;
        auto* mobility = field<U::FByteProperty>(surface, STR("Mobility"));
        if (!mobility || mobility->GetPropertyValueInContainer(surface) != 0) return false;
        auto* mesh = reflect::find<U::UClass>(STR("/Script/Engine.StaticMeshComponent"));
        auto* landscape = reflect::find<U::UClass>(STR("/Script/Landscape.LandscapeHeightfieldCollisionComponent"));
        if ((!mesh || !surface->IsA(mesh)) && (!landscape || !surface->IsA(landscape))) return false;
        auto* owner = U::Cast<U::AActor>(reflect::owner(surface));
        return live(owner) && reflect::flag(owner, STR("bActorIsBeingDestroyed")) == false &&
            owner->HasAnyFlags(U::RF_WasLoaded) && owner->GetOuterPrivate() == owner->GetLevel() &&
            silverfish::native_zone::visible_actor_level(owner, world);
    }

    bool decal_pose(const ShotVector& point, const ShotVector& rotation, const ShotVector& size)
    {
        const auto axes = [](const ShotVector& value, double maximum) {
            return std::ranges::all_of(value, [maximum](double axis) {
                return std::isfinite(axis) && std::abs(axis) <= maximum;
            });
        };
        return axes(point, 1.e7) && axes(rotation, 180.) && axes(size, 128.) &&
            std::abs(size[0]) >= .02 && size[1] >= .02 && size[2] >= .02;
    }

    void capture_resident_decal(U::UFunction* function, const void* arguments)
    {
        auto* pawn = U::Cast<U::AActor>(weapon_cue_source.pawn.Get());
        if (!arguments || !live(pawn)) return;
        auto* placement = input<U::FByteProperty>(function, STR("LocationType"), 0x60);
        auto* lifetime = input<U::FFloatProperty>(function, STR("LifeSpan"), 0x64);
        if (!placement || !lifetime || placement->GetPropertyValueInContainer(arguments) != 1 ||
            lifetime->GetPropertyValueInContainer(arguments) != 0.f) return;
        auto* material_arg = input<U::FObjectProperty>(function, STR("DecalMaterial"), 0);
        auto* surface_arg = input<U::FObjectProperty>(function, STR("AttachToComponent"), 0x20);
        if (!material_arg || !surface_arg) return;
        auto* material = material_arg->GetObjectPropertyValue(material_arg->ContainerPtrToValuePtr<void>(arguments));
        if (!live(material)) return;
        const auto material_path = RC::to_utf8_string(material->GetPathName());
        if (!stock_decal_material(material_path)) return;
        auto* surface = surface_arg->GetObjectPropertyValue(surface_arg->ContainerPtrToValuePtr<void>(arguments));
        if (!qualified_decal_surface(surface, pawn->GetWorld())) return;
        const auto surface_path = RC::to_utf8_string(surface->GetPathName());
        if (!authored_decal_surface(surface_path)) return;
        const auto read = [&](const U::TCHAR* name, int offset, const U::TCHAR* type) {
            return read_stock_vector(input<U::FStructProperty>(function, name, offset), arguments, type);
        };
        const auto point = read(STR("Location"), 0x30, vector_struct);
        const auto rotation = read(STR("Rotation"), 0x48, rotator_struct);
        const auto size = read(STR("DecalSize"), 8, vector_struct);
        if (!point || !rotation || !size || !decal_pose(*point, *rotation, *size)) return;
        silverfish::native_guest_primary_input::publish_resident_weapon_cue(weapon_cue_source.map,
            std::format("bullet-decal|{}|{}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.2f}|{:.3f}|{:.3f}|{:.3f}",
                material_path, surface_path, (*point)[0], (*point)[1], (*point)[2],
                (*rotation)[0], (*rotation)[1], (*rotation)[2], (*size)[0], (*size)[1], (*size)[2]));
    }

    void install_resident_decal_hook()
    {
        auto* method = silverfish::weather_reflection::find<U::UFunction>(spawn_decal_path);
        if (!method || !method->HasAnyFunctionFlags(U::FUNC_Native) || !method->HasAnyFunctionFlags(U::FUNC_Static) ||
            method->GetNumParms() != 9 || method->GetParmsSize() != 0x70 || decal_spawn_hook != U::InvalidCallbackId) return;
        decal_spawn_hook = method->RegisterPreHook(
            [method](U::UnrealScriptFunctionCallableContext& call, void*) {
                if (!U::IsInGameThreadRaw() || weapon_cue_source.map.empty() || playing_resident_decal ||
                    (call.TheStack.Node() != method && call.TheStack.CurrentNativeFunction() != method)) return;
                capture_resident_decal(method, call.TheStack.Locals());
            }, nullptr);
        if (decal_spawn_hook != U::InvalidCallbackId) decal_spawn_function = method;
    }

    void uninstall_resident_decal_hook()
    {
        if (auto* method = static_cast<U::UFunction*>(decal_spawn_function.Get());
            method && decal_spawn_hook != U::InvalidCallbackId) method->UnregisterHook(decal_spawn_hook);
        decal_spawn_hook = U::InvalidCallbackId;
        decal_spawn_function.Reset();
    }
