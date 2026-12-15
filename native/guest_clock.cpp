#include "guest_clock.hpp"
#include "guest_consumable.hpp"
#include "guest_join.hpp"
#include "world_path.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <LuaMadeSimple/LuaMadeSimple.hpp>
#include <LuaType/LuaUObject.hpp>
#include <Unreal/AActor.hpp>
#include <Unreal/CoreUObject/UObject/Class.hpp>
#include <Unreal/CoreUObject/UObject/UnrealType.hpp>
#include <Unreal/FFrame.hpp>
#include <Unreal/FSoftObjectPath.hpp>
#include <Unreal/FText.hpp>
#include <Unreal/FWeakObjectPtr.hpp>
#include <Unreal/Hooks.hpp>
#include <Unreal/Property/FTextProperty.hpp>
#include <Unreal/UObjectHashTables.hpp>
#include <Unreal/UnrealInitializer.hpp>
#include <Unreal/UObjectGlobals.hpp>
#include <Unreal/World.hpp>

namespace
{
    namespace U = RC::Unreal;
    namespace Hook = U::Hook;
    using Lua = RC::LuaMadeSimple::Lua;
    using Address = std::uintptr_t;
    using Clock = std::chrono::steady_clock;
    using Iteration = Hook::TCallbackIterationData<void>;

    constexpr auto pawn_path = STR("/Game/Classes/Player/Player_FP.Player_FP_C");
    constexpr auto controller_path = STR("/Game/Classes/Player/PlayerControler_FP.PlayerControler_FP_C");
    constexpr auto instance_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C");
    constexpr auto save_path = STR("/Game/Classes/Global/SaveGame_BP.SaveGame_BP_C");
    constexpr auto widget_path =
        STR("/Game/Classes/GUI/SubWidgets/Time_Location_Header_Widget.Time_Location_Header_Widget_C");
    constexpr auto widget_asset =
        STR("/Game/Classes/GUI/SubWidgets/Time_Location_Header_Widget.Time_Location_Header_Widget");
    constexpr auto graph_path =
        STR("/Game/Classes/GUI/SubWidgets/Time_Location_Header_Widget.Time_Location_Header_Widget_C:ExecuteUbergraph_Time_Location_Header_Widget");
    constexpr auto tick_path =
        STR("/Game/Classes/GUI/SubWidgets/Time_Location_Header_Widget.Time_Location_Header_Widget_C:Tick");
    constexpr auto time_path = STR("/Game/Classes/Global/GameInstance_FP.GameInstance_FP_C:GetCanonicalTime");
    constexpr auto owner_path = STR("/Script/UMG.Widget:GetOwningPlayer");
    constexpr auto timespan_path = STR("/Script/CoreUObject.Timespan");
    constexpr auto lease = std::chrono::seconds(2);
    constexpr std::int64_t ticks_per_ms = 10'000;
    constexpr std::int64_t max_ms = (std::numeric_limits<std::int64_t>::max)() / ticks_per_ms;
    constexpr std::int64_t max_sequence = (std::int64_t{1} << 53) - 1;
    constexpr int max_samples = 100'000;

    bool env(const char* name)
    {
        std::array<char, 2> value{};
        std::size_t size{};
        return getenv_s(&size, value.data(), value.size(), name) == 0 && size == value.size() && value[0] == '1';
    }

    bool enabled()
    {
        return env("SILVERFISH_COOP_NATIVE_ZONE") &&
            (env("SILVERFISH_COOP_NATIVE_GUEST_CLOCK") || env("SILVERFISH_COOP_NATIVE_SELECTABLE_ROLE"));
    }

    bool fixtures()
    {
        return env("SILVERFISH_COOP_HEADLESS") &&
            (env("SILVERFISH_COOP_NATIVE_GUEST_CLOCK_FIXTURES") || env("SILVERFISH_COOP_NATIVE_STOCK_GUEST_CLOCK_PROOF"));
    }

    template <typename T>
    T* find(const U::TCHAR* path)
    {
        return U::UObjectGlobals::StaticFindObject<T*>(nullptr, nullptr, path);
    }

    template <typename T>
    T* field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = object ? U::CastField<T>(object->GetPropertyByNameInChain(name)) : nullptr;
        return property && property->GetArrayDim() == 1 ? property : nullptr;
    }

    U::UObject* object_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FObjectProperty>(object, name);
        return property ? property->GetObjectPropertyValue(property->ContainerPtrToValuePtr<void>(object)) : nullptr;
    }

    bool false_field(U::UObject* object, const U::TCHAR* name)
    {
        auto* property = field<U::FBoolProperty>(object, name);
        return property && !property->GetPropertyValueInContainer(object);
    }

    bool live(U::UObject* object)
    {
        constexpr auto excluded = static_cast<U::EObjectFlags>(
            U::RF_ClassDefaultObject | U::RF_ArchetypeObject | U::RF_BeginDestroyed | U::RF_FinishDestroyed);
        return object && !object->HasAnyFlags(excluded) && !object->IsUnreachable();
    }

    bool exact(U::UObject* object, const U::TCHAR* path)
    {
        return live(object) && object->GetClassPrivate() == find<U::UClass>(path);
    }

    Address address(U::UObject* object) { return reinterpret_cast<Address>(object); }

    std::int64_t ticks(const void* source)
    {
        std::int64_t result{};
        std::memcpy(&result, source, sizeof(result));
        return result;
    }

    struct Seat
    {
        U::FWeakObjectPtr pawn, controller, world, driver, connection, local, instance, save;

        bool current() const
        {
            auto* p = pawn.Get();
            auto* c = controller.Get();
            auto* w = world.Get();
            auto* d = driver.Get();
            auto* net = connection.Get();
            auto* l = local.Get();
            auto* game = instance.Get();
            auto* slot = save.Get();
            auto* role = field<U::FByteProperty>(p, STR("Role"));
            auto* player_slots = field<U::FArrayProperty>(game, STR("LocalPlayers"));
            auto* entry = player_slots ? U::CastField<U::FObjectProperty>(player_slots->GetInner()) : nullptr;
            if (!live(p) || !live(c) || !live(w) || !live(d) || !live(net) || !live(l) || !live(game) || !live(slot) ||
                !role || role->GetPropertyValueInContainer(p) != 2 || !entry ||
                !false_field(c, STR("Loading")) || !false_field(p, STR("bActorIsBeingDestroyed")) ||
                !false_field(c, STR("bActorIsBeingDestroyed")) ||
                static_cast<U::AActor*>(p)->GetWorld() != w || static_cast<U::AActor*>(c)->GetWorld() != w ||
                object_field(p, STR("Controller")) != c || object_field(c, STR("Pawn")) != p ||
                object_field(c, STR("Player")) != l || object_field(l, STR("PlayerController")) != c ||
                object_field(w, STR("NetDriver")) != d || object_field(d, STR("World")) != w ||
                object_field(d, STR("ServerConnection")) != net || object_field(net, STR("Driver")) != d ||
                object_field(w, STR("OwningGameInstance")) != game ||
                object_field(game, STR("SaveSlot_Ref")) != slot || object_field(p, STR("Save")) != slot) return false;
            U::FScriptArrayHelper locals(player_slots, player_slots->ContainerPtrToValuePtr<void>(game));
            return locals.Num() == 1 && entry->GetObjectPropertyValue(locals.GetRawPtr()) == l;
        }

        bool visible_world() const
        {
            auto* view = object_field(local.Get(), STR("ViewportClient"));
            return live(view) && object_field(view, STR("World")) == world.Get() &&
                object_field(view, STR("GameInstance")) == instance.Get();
        }

        bool bind(U::UObject* p, U::UObject* c, U::UWorld* w)
        {
            if (!exact(p, pawn_path) || !exact(c, controller_path) || !live(w) ||
                !silverfish::world_path::object(std::wstring_view{w->GetPathName()})) return false;
            auto* d = object_field(w, STR("NetDriver"));
            auto* net = object_field(d, STR("ServerConnection"));
            auto* l = object_field(c, STR("Player"));
            auto* game = object_field(w, STR("OwningGameInstance"));
            auto* slot = object_field(game, STR("SaveSlot_Ref"));
            auto* local_class = find<U::UClass>(STR("/Script/Engine.LocalPlayer"));
            auto* conn_class = find<U::UClass>(STR("/Script/Engine.NetConnection"));
            if (!exact(game, instance_path) ||
                !exact(slot, save_path) || !live(l) || !local_class || !l->IsA(local_class) ||
                !live(net) || !conn_class || !net->IsA(conn_class)) return false;
            pawn = p;
            controller = c;
            world = w;
            driver = d;
            connection = net;
            local = l;
            instance = game;
            save = slot;
            return current();
        }

        bool bind(Address pawn_address, Address controller_address, Address world_address)
        {
            U::UObject* p{};
            U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
                if (address(candidate) != pawn_address) return RC::LoopAction::Continue;
                if (exact(candidate, pawn_path)) p = candidate;
                return RC::LoopAction::Break;
            });
            if (!p) return false;
            auto* w = static_cast<U::AActor*>(p)->GetWorld();
            auto* c = object_field(p, STR("Controller"));
            return address(w) == world_address && address(c) == controller_address && bind(p, c, w);
        }
    };

    struct Schema
    {
        U::UClass* widget{};
        U::UFunction* canonical{};
        U::UFunction* graph{};
        U::UFunction* tick{};
        U::UFunction* owning_player{};
        U::FStructProperty* output{};
        U::FStructProperty* display{};
        U::FStructProperty* saved_time{};
        U::FIntProperty* entry{};

        bool bind(const Seat& seat)
        {
            auto* timespan = find<U::UScriptStruct>(timespan_path);
            widget = find<U::UClass>(widget_path);
            canonical = find<U::UFunction>(time_path);
            graph = find<U::UFunction>(graph_path);
            tick = find<U::UFunction>(tick_path);
            owning_player = find<U::UFunction>(owner_path);
            auto* controller = owning_player ? U::CastField<U::FObjectProperty>(owning_player->GetReturnProperty()) : nullptr;
            output = field<U::FStructProperty>(canonical, STR("Timespan"));
            display = field<U::FStructProperty>(graph, STR("CallFunc_GetCanonicalTime_TimeSpan"));
            saved_time = field<U::FStructProperty>(seat.save.Get(), STR("GameTime"));
            entry = field<U::FIntProperty>(graph, STR("EntryPoint"));
            if (!widget || !timespan || !canonical || !graph || !tick || !owning_player || !controller ||
                !entry || entry->GetOffset_Internal() != 0 || !entry->HasAnyPropertyFlags(U::CPF_Parm) ||
                entry->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm) || graph->GetNumParms() != 1 ||
                graph->GetOuterPrivate() != widget || tick->GetOuterPrivate() != widget ||
                graph->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
                tick->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
                canonical->GetOuterPrivate() != seat.instance.Get()->GetClassPrivate() || canonical->GetReturnProperty() ||
                canonical->HasAnyFunctionFlags(U::FUNC_Native | U::FUNC_Net) ||
                canonical->GetNumParms() != 1 || canonical->GetParmsSize() != sizeof(std::int64_t) ||
                !output || output->GetOffset_Internal() != 0 ||
                !output->HasAllPropertyFlags(U::CPF_Parm | U::CPF_OutParm) ||
                !display || display->HasAnyPropertyFlags(U::CPF_Parm) ||
                !owning_player->HasAnyFunctionFlags(U::FUNC_Native) || owning_player->GetNumParms() != 1 ||
                owning_player->GetParmsSize() != sizeof(U::UObject*) || controller->GetOffset_Internal() != 0)
                return false;
            for (auto* property : {output, display, saved_time})
                if (!property || property->GetStruct().Get() != timespan || property->GetSize() != sizeof(std::int64_t))
                    return false;
            return true;
        }

        bool widget_matches(const Seat& seat, U::UObject* object) const
        {
            if (!live(object) || object->GetClassPrivate() != widget || object->GetWorld() != seat.world.Get() ||
                object_field(object, STR("GameInstance")) != seat.instance.Get()) return false;
            U::UObject* controller{};
            object->ProcessEvent(owning_player, &controller);
            return controller && controller == seat.controller.Get();
        }
    };

    struct Scope
    {
        Seat seat{};
        Schema schema{};
        Clock::time_point expires{};
        std::uint64_t generation{};
        std::int64_t sequence{}, milliseconds{}, original{};
        int hits{};
        U::FWeakObjectPtr last_widget{};
        std::string epoch, map, pawn;
        bool ordinary{};
        Clock::time_point banner_until{}, next_banner{};
        std::int64_t banner_minute{-1};
    } scope;

    std::atomic<std::uint64_t> generation{1};
    std::atomic<bool> installed{};
    Hook::GlobalCallbackId callback = Hook::ERROR_ID;

    bool available() { return U::IsInGameThreadRaw() && installed.load(std::memory_order_acquire); }

    int saved_game_seconds(const Lua& lua)
    {
        if (!U::IsInGameThreadRaw() || !U::UnrealInitializer::ShouldUseHashTables()) return 0;
        auto* stack = lua.get_lua_state();
        if (lua_gettop(stack) != 1 || !luaL_testudata(stack, 1, "UObject")) return 0;
        lua_getfield(stack, 1, "IsValid");
        if (!lua_iscfunction(stack, -1)) return 0;
        lua_pushvalue(stack, 1);
        if (lua_pcall(stack, 1, 1, 0) != LUA_OK || !lua_toboolean(stack, -1)) return 0;
        lua_pop(stack, 1);
        auto* save = lua.get_userdata<RC::LuaType::UObject>(1, true).get_remote_cpp_object();
        if (!live(save)) return 0;

        static U::FWeakObjectPtr cached_class;
        static U::FStructProperty* saved_time{};
        auto* save_class = cached_class.Get();
        if (!save_class)
        {
            save_class = U::Cast<U::UClass>(U::FUObjectHashTables::StaticFindObjectByPath(nullptr, save_path, false, true));
            auto* timespan = U::Cast<U::UScriptStruct>(
                U::FUObjectHashTables::StaticFindObjectByPath(nullptr, timespan_path, false, true));
            auto* property = field<U::FStructProperty>(save_class, STR("GameTime"));
            if (!save_class || !timespan || !property || property->GetStruct().Get() != timespan ||
                property->GetSize() != sizeof(std::int64_t)) return 0;
            cached_class = save_class;
            saved_time = property;
        }
        if (save->GetClassPrivate() != save_class) return 0;
        const auto raw = ticks(saved_time->ContainerPtrToValuePtr<void>(save));
        if (raw < 0) return 0;
        const auto milliseconds = raw / ticks_per_ms;
        const auto seconds = static_cast<double>(milliseconds / 1000) + static_cast<double>(milliseconds % 1000) / 1000;
        if (seconds > 922337203685.0) return 0;
        lua.set_number(seconds);
        return 1;
    }

    int verify_clock_seat(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() != 6 || !scope.sequence ||
            scope.generation != generation.load(std::memory_order_acquire)) return 0;
        const auto& seat = scope.seat;
        for (auto* object : {seat.world.Get(), seat.pawn.Get(), seat.controller.Get(), seat.instance.Get(), seat.connection.Get()})
            if (!object || !lua.is_integer() || static_cast<Address>(lua.get_integer()) != address(object)) return 0;
        if (lua.is_integer())
        {
            if (lua.get_integer() != scope.sequence) return 0;
        }
        else if (scope.epoch.empty() || !lua.is_string() || lua.get_string() != scope.epoch) return 0;
        if (!seat.current()) return 0;
        lua.set_bool(true);
        return 1;
    }

    bool active()
    {
        return scope.sequence && scope.generation == generation.load(std::memory_order_acquire) &&
            Clock::now() < scope.expires && scope.seat.current();
    }

    bool load_widget()
    {
        if (find<U::UClass>(widget_path)) return true;
        try
        {
            // UE4SS uses the stock asset registry for this synchronous class load.
            U::FSoftObjectPath{U::FString{widget_path}}.TryLoad();
            if (!find<U::UClass>(widget_path)) U::FSoftObjectPath{U::FString{widget_asset}}.TryLoad();
        }
        catch (const std::exception&) { return false; }
        return find<U::UClass>(widget_path) != nullptr;
    }

    void project(Iteration& call, U::UObject* receiver, U::FFrame& frame, void*)
    {
        if (!available() || !scope.sequence || frame.Node() != scope.schema.canonical ||
            call.OriginalFunctionCallPrevented() || receiver != scope.seat.instance.Get() || receiver != frame.Object())
            return;
        auto* parent = frame.PreviousFrame();
        auto* tick = parent ? parent->PreviousFrame() : nullptr;
        auto* widget = parent ? parent->Object() : nullptr;
        if (!parent || parent->Node() != scope.schema.graph || !tick || tick->Node() != scope.schema.tick ||
            tick->Object() != widget || !parent->Locals() ||
            scope.schema.entry->GetPropertyValueInContainer(parent->Locals()) != 10 ||
            !active() || !scope.schema.widget_matches(scope.seat, widget)) return;

        auto* parameter = frame.OutParms();
        if (!parameter || parameter->Property != scope.schema.output || !parameter->PropAddr || parameter->NextOutParm)
            return;
        auto* destination = scope.schema.display->ContainerPtrToValuePtr<void>(parent->Locals());
        auto* saved = scope.schema.saved_time->ContainerPtrToValuePtr<void>(scope.seat.save.Get());
        if (parameter->PropAddr != destination || destination == saved) return;
        const auto original = ticks(saved);
        if (ticks(destination) != original) return;
        const auto replacement = scope.milliseconds * ticks_per_ms;
        std::memcpy(destination, &replacement, sizeof(replacement));
        if (ticks(saved) != original || ticks(destination) != replacement) return;
        scope.original = original / ticks_per_ms;
        scope.last_widget = widget;
        if (scope.hits < max_samples) ++scope.hits;
    }

    int result(const Lua& lua, bool accepted, std::string_view status)
    {
        lua.set_bool(accepted);
        lua.set_string(status);
        return 2;
    }

    bool valid_epoch(std::string_view epoch)
    {
        if (epoch.empty() || epoch.size() > 128) return false;
        for (const auto byte : epoch)
            if (!((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                (byte >= '0' && byte <= '9') || byte == '_' || byte == '-')) return false;
        return true;
    }

    bool matches_identity(const Seat& seat, std::string_view map, std::string_view name)
    {
        auto* world = seat.world.Get();
        auto* pawn = seat.pawn.Get();
        if (!world || !pawn || name.empty() || name.size() > 512 ||
            !silverfish::world_path::package(map)) return false;
        for (const unsigned char byte : name)
            if (std::iscntrl(byte)) return false;
        const auto path = RC::to_string(world->GetPathName());
        return std::string_view(path).substr(0, path.find('.')) == map && RC::to_string(pawn->GetFullName()) == name;
    }

    void arm(std::int64_t sequence, std::int64_t milliseconds)
    {
        scope.sequence = sequence;
        scope.milliseconds = milliseconds;
        scope.expires = Clock::now() + lease;
        scope.hits = 0;
        scope.last_widget.Reset();
    }

    int set_scope(const Lua& lua)
    {
        const auto count = lua.get_stack_size();
        const bool qualified = count == 8;
        if (!available() || (count != 5 && !qualified) || !lua.is_integer(1) || !lua.is_integer(2) ||
            !lua.is_integer(3) || !lua.is_integer(4) || !lua.is_integer(5) ||
            (qualified && (!lua.is_string(6) || !lua.is_string(7) || !lua.is_string(8))))
            return result(lua, false, "guest_clock_scope_unavailable");
        auto* stack = lua.get_lua_state();
        const auto pawn = lua_tointeger(stack, 1);
        const auto controller = lua_tointeger(stack, 2);
        const auto world = lua_tointeger(stack, 3);
        const auto sequence = lua_tointeger(stack, 4);
        const auto milliseconds = lua_tointeger(stack, 5);
        if (pawn <= 0 || controller <= 0 || world <= 0 || sequence <= 0 || sequence > max_sequence ||
            milliseconds < 0 || milliseconds > max_ms) return result(lua, false, "guest_clock_frame_out_of_range");
        const auto text = [stack](int index) -> std::string_view {
            std::size_t size{};
            const auto* bytes = lua_tolstring(stack, index, &size);
            return {bytes, size};
        };
        const auto epoch = qualified ? text(6) : std::string_view{};
        const auto map = qualified ? text(7) : std::string_view{};
        const auto name = qualified ? text(8) : std::string_view{};
        if (qualified && !valid_epoch(epoch)) return result(lua, false, "guest_clock_exact_frame_required");
        const auto current_generation = generation.load(std::memory_order_acquire);
        if (scope.generation == current_generation && address(scope.seat.pawn.Get()) == static_cast<Address>(pawn) &&
            address(scope.seat.controller.Get()) == static_cast<Address>(controller) &&
            address(scope.seat.world.Get()) == static_cast<Address>(world) && scope.seat.current())
        {
            if (qualified && !matches_identity(scope.seat, map, name))
                return result(lua, false, "guest_clock_exact_frame_required");
            if (!qualified && !scope.epoch.empty()) return result(lua, false, "guest_clock_exact_frame_required");
            if (sequence <= scope.sequence || (qualified && !scope.epoch.empty() && scope.epoch != epoch))
                return result(lua, false, qualified ? "guest_clock_frame_stale_or_wrong_epoch" : "guest_clock_frame_stale");
        }
        else
        {
            Scope next;
            if (!next.seat.bind(pawn, controller, world) || !next.schema.bind(next.seat))
                return result(lua, false, "guest_clock_exact_seat_or_widget_schema_unavailable");
            if (qualified && !matches_identity(next.seat, map, name))
                return result(lua, false, "guest_clock_exact_frame_required");
            next.generation = current_generation;
            scope = std::move(next);
        }
        if (qualified)
        {
            scope.epoch = epoch;
            scope.map = map;
            scope.pawn = name;
        }
        arm(sequence, milliseconds);
        result(lua, true, "armed");
        if (!qualified) return 2;
        lua.set_bool(true);
        return 3;
    }

    int read(const Lua& lua)
    {
        if (!available() || lua.get_stack_size() != 1 || !lua.is_integer(1) ||
            static_cast<Address>(lua.get_integer()) != address(scope.seat.pawn.Get()) || !active()) return 0;
        lua.set_integer(scope.sequence);
        lua.set_integer(scope.milliseconds);
        lua.set_integer(scope.hits);
        if (!scope.epoch.empty())
        {
            if (scope.hits) lua.set_integer(scope.original);
            else lua_pushnil(lua.get_lua_state());
            lua.set_string(scope.epoch);
            return 5;
        }
        if (scope.hits) lua.set_integer(scope.original);
        return scope.hits ? 4 : 3;
    }

    int clear(const Lua&)
    {
        silverfish::native_guest_clock::clear_scope();
        return 0;
    }

    std::string_view tick_fixture(U::UObject* widget)
    {
        if (!active() || !scope.schema.widget_matches(scope.seat, widget))
            return "guest_clock_fixture_widget_unqualified";
        auto* function = scope.schema.tick;
        auto* geometry = field<U::FStructProperty>(function, STR("MyGeometry"));
        auto* delta = field<U::FFloatProperty>(function, STR("InDeltaTime"));
        alignas(16) std::array<std::byte, 64> params{};
        if (function->GetNumParms() != 2 || function->GetReturnProperty() ||
            function->GetParmsSize() < 60 || function->GetParmsSize() > params.size() ||
            !geometry || geometry->GetStruct().Get() != find<U::UScriptStruct>(STR("/Script/SlateCore.Geometry")) ||
            geometry->GetOffset_Internal() != 0 || geometry->GetSize() != 56 || !geometry->HasAnyPropertyFlags(U::CPF_Parm) ||
            !delta || delta->GetOffset_Internal() != 56 || !delta->HasAnyPropertyFlags(U::CPF_Parm))
            return "guest_clock_fixture_tick_schema_unavailable";
        const auto before = scope.hits;
        const auto admitted_generation = scope.generation;
        const auto sequence = scope.sequence;
        const auto owner = scope.seat.save;
        auto* saved = scope.schema.saved_time->ContainerPtrToValuePtr<void>(owner.Get());
        const auto original = ticks(saved);
        geometry->InitializeValue_InContainer(params.data());
        delta->SetPropertyValueInContainer(params.data(), 0.0f);
        widget->ProcessEvent(function, params.data());
        geometry->DestroyValue_InContainer(params.data());
        const bool verified = scope.generation == admitted_generation && scope.sequence == sequence && active() &&
            owner.Get() && owner.Get() == scope.seat.save.Get() && scope.hits == before + 1 &&
            scope.last_widget.Get() == widget && ticks(saved) == original;
        return verified ? std::string_view{} : "guest_clock_fixture_tick_unverified";
    }

    int probe(const Lua& lua)
    {
        if (!available() || !fixtures() || lua.get_stack_size() != 1 || !lua.is_integer(1) || !active())
            return result(lua, false, "guest_clock_fixture_scope_unavailable");
        const auto wanted = lua.get_integer();
        U::UObject* widget{};
        U::UObjectGlobals::ForEachUObject([&](U::UObject* candidate, int, int) {
            if (address(candidate) != static_cast<Address>(wanted)) return RC::LoopAction::Continue;
            if (live(candidate) && candidate->GetClassPrivate() == scope.schema.widget) widget = candidate;
            return RC::LoopAction::Break;
        });
        const auto refusal = tick_fixture(widget);
        return result(lua, refusal.empty(), refusal.empty() ? "stock_widget_tick_verified" : refusal);
    }

    bool native_call(U::UFunction* function, std::size_t parameters, std::size_t size)
    {
        return live(function) && function->GetNumParms() == parameters && function->GetParmsSize() == size &&
            function->HasAnyFunctionFlags(U::FUNC_Native) && !function->HasAnyFunctionFlags(U::FUNC_Net);
    }

    bool pointer_parameter(U::FProperty* property, std::size_t offset, bool output = false)
    {
        return property && property->GetSize() == sizeof(void*) &&
            property->GetOffset_Internal() == offset && property->HasAnyPropertyFlags(U::CPF_Parm) &&
            (output ? property->HasAnyPropertyFlags(U::CPF_ReturnParm)
                    : !property->HasAnyPropertyFlags(U::CPF_OutParm | U::CPF_ReturnParm));
    }

    bool object_parameter(U::FObjectProperty* property, U::UClass* type, std::size_t offset, bool output = false)
    {
        return type && pointer_parameter(property, offset, output) && property->GetPropertyClass().Get() == type;
    }

    U::UObject* scratch_clock_widget()
    {
        struct CreateArgs { U::UObject* context; U::UClass* type; U::UObject* controller; U::UObject* result{}; };
        auto* library = find<U::UObject>(STR("/Script/UMG.Default__WidgetBlueprintLibrary"));
        auto* create = find<U::UFunction>(STR("/Script/UMG.WidgetBlueprintLibrary:Create"));
        auto* base = find<U::UClass>(STR("/Script/UMG.UserWidget"));
        auto* kind = field<U::FClassProperty>(create, STR("WidgetType"));
        auto* output = field<U::FObjectProperty>(create, STR("ReturnValue"));
        if (!library || !library->HasAnyFlags(U::RF_ClassDefaultObject) || !base || !scope.schema.widget->IsChildOf(base) ||
            !native_call(create, 4, sizeof(CreateArgs)) || create->GetOuterPrivate() != library->GetClassPrivate() ||
            !create->HasAnyFunctionFlags(U::FUNC_Static) ||
            !object_parameter(field<U::FObjectProperty>(create, STR("WorldContextObject")),
                find<U::UClass>(STR("/Script/CoreUObject.Object")), offsetof(CreateArgs, context)) ||
            !pointer_parameter(kind, offsetof(CreateArgs, type)) || kind->GetMetaClass().Get() != base ||
            !object_parameter(field<U::FObjectProperty>(create, STR("OwningPlayer")),
                find<U::UClass>(STR("/Script/Engine.PlayerController")), offsetof(CreateArgs, controller)) ||
            !object_parameter(output, base, offsetof(CreateArgs, result), true) || output != create->GetReturnProperty())
            return nullptr;
        CreateArgs args{scope.seat.pawn.Get(), scope.schema.widget, scope.seat.controller.Get()};
        library->ProcessEvent(create, &args);
        return live(args.result) && args.result->GetClassPrivate() == args.type ? args.result : nullptr;
    }

    bool offscreen(U::UObject* widget)
    {
        auto* function = find<U::UFunction>(STR("/Script/UMG.Widget:IsInViewport"));
        auto* output = function ? U::CastField<U::FBoolProperty>(function->GetReturnProperty()) : nullptr;
        const auto* type = function ? U::Cast<U::UClass>(function->GetOuterPrivate()) : nullptr;
        if (!live(widget) || !type || !widget->IsA(type) || !native_call(function, 1, 1) ||
            !output || output->GetArrayDim() != 1 || output->GetOffset_Internal() != 0 ||
            !output->IsNativeBool() || output->GetByteOffset() != 0) return false;
        std::uint8_t result{};
        widget->ProcessEvent(function, &result);
        return !output->GetPropertyValueInContainer(&result);
    }

    std::string stock_clock_text(U::UObject* label)
    {
        auto* function = find<U::UFunction>(STR("/Script/UMG.TextBlock:GetText"));
        auto* output = function ? U::CastField<U::FTextProperty>(function->GetReturnProperty()) : nullptr;
        const auto size = U::FText::StaticSize();
        if (!exact(label, STR("/Script/UMG.TextBlock")) || !function || function->GetOuterPrivate() != label->GetClassPrivate() ||
            size <= 0 || size > U::FText::MaxStorageSize || !native_call(function, 1, size) || !output ||
            output->GetArrayDim() != 1 || output->GetOffset_Internal() != 0 || output->GetSize() != size ||
            !output->HasAllPropertyFlags(U::CPF_Parm | U::CPF_ReturnParm)) return {};
        alignas(8) std::array<std::byte, U::FText::MaxStorageSize> data{};
        output->InitializeValue_InContainer(data.data());
        label->ProcessEvent(function, data.data());
        const auto value = U::FText::StealFromBuffer(data.data());
        auto text = RC::to_string(value.ToString());
        if (text.size() > 512) return {};
        for (auto& byte : text)
            if (std::iscntrl(static_cast<unsigned char>(byte))) byte = ' ';
        return text;
    }

    // Unlike the journal, the stock arrival banner formats its date before
    // the first host clock arrives. Refresh only that transient guest label.
    void show_arrival_time()
    {
        const auto now = Clock::now();
        if (!scope.ordinary || now >= scope.banner_until || now < scope.next_banner ||
            scope.banner_minute == scope.milliseconds / 60000) return;
        scope.next_banner = now + std::chrono::milliseconds(350);
        auto* type = find<U::UClass>(STR("/Game/Classes/GUI/LevelTitle_Widget.LevelTitle_Widget_C"));
        if (!type) return;
        U::UObject* banner{};
        U::FUObjectHashTables::Get().ForEachObjectOfClass(type, [&](U::UObjectBase* base) {
            auto* candidate = static_cast<U::UObject*>(base);
            if (live(candidate) && candidate->GetWorld() == scope.seat.world.Get()) banner = candidate;
        });
        if (!banner || !active()) return;
        U::UObject* owner{};
        banner->ProcessEvent(scope.schema.owning_player, &owner);
        if (!owner || owner != scope.seat.controller.Get()) return;
        auto* label = object_field(banner, STR("TextBlock_Date"));
        if (!exact(label, STR("/Script/UMG.TextBlock")) || label->GetWorld() != scope.seat.world.Get()) return;
        auto original = stock_clock_text(label);
        if (!original.starts_with("DAY ") || original.find(':') == std::string::npos) return;
        const auto minutes = scope.milliseconds / 60000;
        const auto text = std::format(L"DAY {}  {}:{:02}", minutes / 1440, minutes / 60 % 24, minutes % 60);
        auto* fn = find<U::UFunction>(STR("/Script/UMG.TextBlock:SetText"));
        auto* input = field<U::FTextProperty>(fn, STR("InText"));
        const auto size = U::FText::StaticSize();
        if (!input || size <= 0 || size > U::FText::MaxStorageSize || !native_call(fn,1,size) ||
            fn->GetOuterPrivate() != label->GetClassPrivate() || fn->GetReturnProperty() ||
            input->GetOffset_Internal() != 0 || input->GetSize() != size ||
            !input->HasAnyPropertyFlags(U::CPF_Parm) || input->HasAnyPropertyFlags(U::CPF_OutParm)) return;
        const U::FText value{text.c_str()};
        alignas(8) std::array<std::byte,U::FText::MaxStorageSize> args{};
        value.CopyBorrowedTo(args.data());
        label->ProcessEvent(fn,args.data());
        scope.banner_minute = minutes;
    }

}

std::optional<silverfish::native_guest_clock::PreparedRefresh> silverfish::native_guest_clock::prepare_refresh(
    std::string_view epoch, std::string_view map, std::int64_t sequence, std::int64_t milliseconds)
{
    // Only an unexpired lease negotiated by the fully qualified Lua path can
    // be renewed here. A handoff or cold seat keeps the ordinary command path.
    if (!available() || scope.epoch.empty() || !active() || !scope.seat.visible_world()) return {};
    std::string_view refusal;
    if (map != scope.map || !valid_epoch(epoch) || sequence < 1 || sequence > max_sequence ||
        milliseconds < 0 || milliseconds > max_ms)
        refusal = "guest_clock_exact_frame_required";
    else if (epoch != scope.epoch || sequence <= scope.sequence)
        refusal = "guest_clock_frame_stale_or_wrong_epoch";
    return PreparedRefresh{scope.epoch, scope.map, scope.pawn, refusal, sequence, milliseconds,
        scope.sequence, scope.generation};
}

bool silverfish::native_guest_clock::apply_refresh(const PreparedRefresh& refresh)
{
    // The bridge claims the ticket between prepare and apply, without
    // executing Lua or Unreal callbacks between the two calls.
    if (!refresh.refusal.empty() || !available() || refresh.generation != generation.load(std::memory_order_acquire) ||
        refresh.generation != scope.generation || scope.sequence != refresh.previous_sequence ||
        Clock::now() >= scope.expires) return false;
    arm(refresh.sequence, refresh.milliseconds);
    return refresh.generation == generation.load(std::memory_order_acquire);
}

std::string_view silverfish::native_guest_clock::apply_ordinary(U::UWorld* world, std::string_view epoch,
    std::string_view map, std::int64_t sequence, std::int64_t milliseconds)
{
    namespace join = silverfish::native_guest_join;
    if (!available() || !valid_epoch(epoch) || sequence < 1 || sequence > max_sequence || milliseconds < 0 || milliseconds > max_ms)
        return "guest_clock_exact_frame_required";
    if (!join::clock_visit_matches(world, epoch, map)) return "guest_clock_exact_client_unavailable";
    const auto current_generation = generation.load(std::memory_order_acquire);
    const bool same_visit = scope.ordinary && scope.generation == current_generation && scope.epoch == epoch && scope.map == map;
    if (same_visit && sequence <= scope.sequence) return "guest_clock_frame_stale_or_wrong_epoch";
    if (same_visit && scope.seat.world.Get() == world && scope.seat.visible_world() && scope.seat.current())
    {
        silverfish::native_guest_consumable::project_timed_effect_clock(scope.seat.save.Get(), epoch, milliseconds * ticks_per_ms);
        arm(sequence, milliseconds);
        show_arrival_time();
        return {};
    }

    const auto owner = join::clock_seat(world, epoch, map);
    Scope next;
    if (!owner || !next.seat.bind(owner->pawn, owner->controller, world) || next.seat.driver.Get() != owner->driver ||
        next.seat.connection.Get() != owner->connection || next.seat.save.Get() != owner->save || !next.seat.visible_world())
        return "guest_clock_exact_client_unavailable";
    if (!load_widget() || !next.schema.bind(next.seat)) return "guest_clock_exact_seat_or_widget_schema_unavailable";
    if (current_generation != generation.load(std::memory_order_acquire) || !join::clock_visit_matches(world, epoch, map) ||
        !next.seat.visible_world() || !next.seat.current()) return "guest_clock_exact_client_unavailable";
    next.pawn = RC::to_string(owner->pawn->GetFullName());
    if (!matches_identity(next.seat, map, next.pawn)) return "guest_clock_exact_frame_required";
    next.generation = current_generation;
    next.epoch = epoch;
    next.map = map;
    next.ordinary = true;
    next.banner_until = Clock::now() + std::chrono::seconds(12);
    scope = std::move(next);
    silverfish::native_guest_consumable::project_timed_effect_clock(scope.seat.save.Get(), epoch, milliseconds * ticks_per_ms);
    arm(sequence, milliseconds);
    show_arrival_time();
    return {};
}

std::optional<silverfish::native_guest_clock::Report> silverfish::native_guest_clock::ordinary_report()
{
    if (!available() || !scope.ordinary || !scope.seat.visible_world() || !active() ||
        !silverfish::native_guest_join::clock_visit_matches(static_cast<U::UWorld*>(scope.seat.world.Get()), scope.epoch, scope.map)) return {};
    return Report{scope.epoch, scope.map, scope.pawn, scope.sequence, scope.milliseconds, scope.original, scope.hits};
}

bool silverfish::native_guest_clock::ordinary_fixture_enabled()
{
    return installed.load(std::memory_order_acquire) && fixtures();
}

silverfish::native_guest_clock::FixtureProof silverfish::native_guest_clock::run_ordinary_fixture(
    U::UWorld* world, std::string_view epoch, std::string_view map, std::int64_t sequence)
{
    if (!ordinary_fixture_enabled()) return {"guest_clock_fixture_scope_unavailable"};
    const auto report = ordinary_report();
    if (!report || scope.seat.world.Get() != world || report->epoch != epoch || report->map != map ||
        report->sequence != sequence) return {"guest_clock_fixture_scope_unavailable"};
    const auto saved = scope.seat.save;
    auto* saved_time = scope.schema.saved_time;
    const auto admitted_generation = scope.generation;
    const auto minutes = report->milliseconds / 60'000;
    const auto before = ticks(saved_time->ContainerPtrToValuePtr<void>(saved.Get()));
    const auto widget = U::FWeakObjectPtr{scratch_clock_widget()};
    if (!offscreen(widget.Get())) return {"guest_clock_fixture_widget_unavailable"};
    if (!widget.Get() || scope.generation != admitted_generation || scope.sequence != sequence || !active())
        return {"guest_clock_fixture_scope_unavailable"};

    // WidgetBlueprintLibrary.Create does not run the offscreen Construct event.
    // Initialize only this new widget's stock reference before its real Tick.
    auto* instance = scope.seat.instance.Get();
    auto* instance_field = field<U::FObjectProperty>(widget.Get(), STR("GameInstance"));
    auto* type = instance_field ? instance_field->GetPropertyClass().Get() : nullptr;
    if (!instance || !type || !instance->IsA(type)) return {"guest_clock_fixture_instance_unavailable"};
    instance_field->SetObjectPropertyValue(instance_field->ContainerPtrToValuePtr<void>(widget.Get()), instance);
    const auto text_block = U::FWeakObjectPtr{object_field(widget.Get(), STR("TextBlock_Name"))};
    if (!exact(text_block.Get(), STR("/Script/UMG.TextBlock"))) return {"guest_clock_fixture_widget_unavailable"};
    if (const auto refusal = tick_fixture(widget.Get()); !refusal.empty()) return {refusal};
    auto text = stock_clock_text(text_block.Get());
    const auto current = ordinary_report();
    if (!current || scope.generation != admitted_generation || current->sequence != sequence ||
        !saved.Get() || scope.seat.save.Get() != saved.Get() || scope.schema.saved_time != saved_time)
        return {"guest_clock_fixture_scope_unavailable"};
    const auto after = ticks(saved_time->ContainerPtrToValuePtr<void>(saved.Get()));
    if (after != before || current->original != before / ticks_per_ms)
        return {"guest_clock_fixture_saved_time_changed"};
    const auto expected = std::format("{:02}:{:02}", (minutes / 60) % 24, minutes % 60);
    if (text.find(expected) == std::string::npos) return {"guest_clock_fixture_stock_text_unverified"};
    return {{}, std::move(text), before, after};
}

void silverfish::native_guest_clock::install_hooks()
{
    if (!enabled() || installed.load(std::memory_order_acquire)) return;
    callback = Hook::RegisterProcessLocalScriptFunctionPostCallback(
        project, {false, false, STR("SilverfishCoopNative"), STR("Project host clock into exact guest time widget")});
    installed.store(callback != Hook::ERROR_ID, std::memory_order_release);
}

void silverfish::native_guest_clock::uninstall_hooks()
{
    installed.store(false, std::memory_order_release);
    clear_scope();
    if (callback != Hook::ERROR_ID) Hook::UnregisterCallback(callback);
    callback = Hook::ERROR_ID;
}

void silverfish::native_guest_clock::clear_scope()
{
    generation.fetch_add(1, std::memory_order_acq_rel);
    if (U::IsInGameThreadRaw()) scope = {};
}

void silverfish::native_guest_clock::retire_ordinary()
{
    if (U::IsInGameThreadRaw() && scope.ordinary) clear_scope();
}

void silverfish::native_guest_clock::register_lua(RC::LuaMadeSimple::Lua& lua)
{
    lua.register_function("SilverfishReadNativeSavedGameSeconds", saved_game_seconds);
    if (!enabled()) return;
    clear_scope();
    lua.register_function("SilverfishSetNativeGuestClock", set_scope);
    lua.register_function("SilverfishVerifyNativeGuestClockSeat", verify_clock_seat);
    lua.register_function("SilverfishReadNativeGuestClock", read);
    lua.register_function("SilverfishClearNativeGuestClock", clear);
    if (fixtures()) lua.register_function("SilverfishProbeNativeGuestClock", probe);
}
